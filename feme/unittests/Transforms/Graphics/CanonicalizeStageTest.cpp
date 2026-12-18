//===- CanonicalizeStageTest.cpp - Tests for CanonicalizeStagePass -------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Transforms/Graphics/CanonicalizeStage.h"

#include "feme/Core/ShaderStage.h"
#include "feme/Core/Signature.h"
#include "feme/Core/StageOps.h"
#include "feme/Graphics/StageStorage.h"
#include "feme/Transforms/DXIL/SignatureImport.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/AsmParser/Parser.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DIBuilder.h"
#include "llvm/IR/DiagnosticInfo.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/IntrinsicsSPIRV.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Testing/Support/Error.h"
#include "gtest/gtest.h"

#include <set>
#include <utility>

using namespace feme;
using namespace feme::graphics;
using namespace llvm;

namespace {

std::unique_ptr<Module> parseIR(LLVMContext &Ctx, StringRef Assembly) {
  SMDiagnostic Err;
  std::unique_ptr<Module> M = parseAssemblyString(Assembly, Err, Ctx);
  if (!M)
    Err.print("CanonicalizeStageTest", errs());
  return M;
}

bool run(Module &M) {
  ModuleAnalysisManager MAM;
  PreservedAnalyses PA = CanonicalizeStagePass().run(M, MAM);
  return !PA.areAllPreserved();
}

/// A DXIL-shaped `dx.op.loadInput` call in a compute entry point is left
/// untouched: `canonicalizeDXILStage` (which alone understands that
/// intrinsic family) only ever runs for the vertex/fragment stages, and
/// (roadmap L69) compute's own participation in `canonicalizeSPIRVStage`
/// below only rewrites SPIR-V-raised stage-IO/discard/derivative/quad-read
/// constructs, none of which this DXIL-shaped input uses -- see
/// spirv-canonicalize-stage-raised-compute.ll for a compute entry point
/// whose SPIR-V-raised derivative calls *do* get rewritten.
TEST(CanonicalizeStageTest, LeavesNonGraphicsStagesAlone) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %v = call float @dx.op.loadInput.f32(i32 4, i32 0, i32 0, i8 2, i32 0)
      ret void
    }
    declare float @dx.op.loadInput.f32(i32, i32, i32, i8, i32)
    attributes #0 = { "feme.shader.stage"="compute" }
  )");
  ASSERT_TRUE(M);
  EXPECT_FALSE(run(*M));
  Function *F = M->getFunction("main");
  for (Instruction &I : instructions(F))
    if (auto *CI = dyn_cast<CallInst>(&I))
      EXPECT_FALSE(isStageOpCall(*CI));
}

/// `loadInput`/`storeOutput` whose signature-ID operand cannot be resolved
/// (e.g. a fragment entry point with no `!feme.signature` at all) is left
/// unmodified, rather than crashing or guessing an ElementID.
///
/// (Roadmap L131) This test's module is a hand-constructed edge case that
/// does not arise in real production use: a genuine DXIL-origin fragment
/// entry always already has a (possibly empty) signature attached by
/// `feme::dxil::MetadataRaisingPass` well before `CanonicalizeStagePass`
/// ever runs (see `MetadataRaising.cpp`'s own unconditional
/// `setEntrySignature` call), so this module's "fragment stage, raw
/// `dx.op.loadInput`, but no signature at all" combination only exists
/// here to probe the graceful-no-op path directly. This is also, by
/// construction, indistinguishable from the shape `CanonicalizeStage.cpp`'s
/// own `L131` fix now recognizes and attaches an empty signature to (a
/// Vertex/Fragment entry with no SPIR-V stage-IO globals and no signature
/// yet) -- so `run(*M)` now legitimately returns `true` here (an empty
/// signature gets attached as a side effect), where it previously returned
/// `false` (this test's original assertion, now stale). The real invariant
/// this test exists to protect -- that an unresolvable `loadInput` is left
/// unrewritten rather than crashing or guessing an `ElementID` -- is
/// unaffected either way, so only the now-incidental `EXPECT_FALSE(run(*M))`
/// return-value check is dropped; `SawLoadInput` still confirms the load
/// itself was untouched.
TEST(CanonicalizeStageTest, UnresolvableLoadInputIsLeftAlone) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %v = call float @dx.op.loadInput.f32(i32 4, i32 0, i32 0, i8 2, i32 0)
      ret void
    }
    declare float @dx.op.loadInput.f32(i32, i32, i32, i8, i32)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )");
  ASSERT_TRUE(M);
  run(*M);
  Function *F = M->getFunction("main");
  bool SawLoadInput = false;
  for (Instruction &I : instructions(F))
    if (auto *CI = dyn_cast<CallInst>(&I))
      if (CI->getCalledFunction() &&
          CI->getCalledFunction()->getName().starts_with("dx.op.loadInput"))
        SawLoadInput = true;
  EXPECT_TRUE(SawLoadInput);
}

/// `llvm.dx.discard` (already raised by `feme::dxil::OpRaisingPass`) becomes
/// `feme.stage.discard` in a fragment entry point, needing no signature at
/// all.
TEST(CanonicalizeStageTest, RaisesAlreadyRaisedDiscard) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      call void @llvm.dx.discard(i1 true)
      ret void
    }
    declare void @llvm.dx.discard(i1)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  bool SawDiscard = false;
  for (Instruction &I : instructions(F))
    if (auto *CI = dyn_cast<CallInst>(&I)) {
      StageOpKind Kind;
      if (isStageOpCall(*CI, &Kind)) {
        EXPECT_EQ(Kind, StageOpKind::Discard);
        SawDiscard = true;
      }
    }
  EXPECT_TRUE(SawDiscard);
}

/// (roadmap L69) A compute entry point's own `llvm.spv.ddx`/`.ddy` calls
/// (the raised form of `OpDPdx`/`OpDPdy`, which `VK_KHR_compute_shader_
/// derivatives` lets a compute shader use) now get the same
/// `feme.stage.derivative.*` rewrite a fragment entry's already did --
/// mirroring spirv-canonicalize-stage-raised-compute.ll's lit-level
/// coverage of the same fix, at the `CanonicalizeStagePass::run` dispatch
/// level this file's other tests exercise directly.
TEST(CanonicalizeStageTest, RewritesSPIRVDerivativesInComputeStage) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      %v = fadd float 1.0, 2.0
      %ddx = call float @llvm.spv.ddx.f32(float %v)
      ret void
    }
    declare float @llvm.spv.ddx.f32(float)
    attributes #0 = { "feme.shader.stage"="compute" }
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  bool SawDerivative = false;
  for (Instruction &I : instructions(F))
    if (auto *CI = dyn_cast<CallInst>(&I)) {
      StageOpKind Kind;
      if (isStageOpCall(*CI, &Kind)) {
        EXPECT_EQ(Kind, StageOpKind::DerivativeXFine);
        SawDerivative = true;
      }
    }
  EXPECT_TRUE(SawDerivative);
}

/// (roadmap H101a) A GLSL/glslang-sourced helper function -- i.e. one with
/// no recognized `feme.shader.stage` attribute of its own, reached from a
/// fragment entry point via an ordinary `call`, not inlined -- still has
/// its own `llvm.spv.discard` rewritten to `feme.stage.discard`. Before
/// this fix, `CanonicalizeStagePass::run`'s dispatch loop skipped any
/// function without a recognized stage attribute entirely, so `@helper`'s
/// raw `llvm.spv.discard` survived unrewritten through
/// `feme::cpu::InlineHelperFunctionsPass`'s later inlining into `@main`
/// and reached instruction selection unconverted, crashing with `LLVM
/// ERROR: Cannot select: intrinsic %llvm.spv.discard` -- exactly the
/// `dEQP-VK.graphicsfuzz.call-function-with-discard` failure this
/// milestone fixes.
TEST(CanonicalizeStageTest, RewritesSPIRVDiscardInNonEntryHelperFunction) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @helper() {
      call void @llvm.spv.discard()
      ret void
    }
    define void @main() #0 {
      call void @helper()
      ret void
    }
    declare void @llvm.spv.discard()
    attributes #0 = { "feme.shader.stage"="fragment" }
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *Helper = M->getFunction("helper");
  ASSERT_TRUE(Helper);
  bool SawDiscard = false;
  for (Instruction &I : instructions(Helper))
    if (auto *CI = dyn_cast<CallInst>(&I)) {
      EXPECT_FALSE(CI->getCalledFunction() &&
                   CI->getCalledFunction()->getIntrinsicID() ==
                       Intrinsic::spv_discard);
      StageOpKind Kind;
      if (isStageOpCall(*CI, &Kind)) {
        EXPECT_EQ(Kind, StageOpKind::Discard);
        SawDiscard = true;
      }
    }
  EXPECT_TRUE(SawDiscard);
}

/// (roadmap H170) A GLSL/glslang-sourced helper function -- reached from a
/// fragment entry point via an ordinary, not-yet-inlined `call`, the same
/// shape `RewritesSPIRVDiscardInNonEntryHelperFunction` above exercises for
/// `llvm.spv.discard` -- can itself directly load a module-scope `Input`
/// global (GLSL has no notion of passing such a variable "by value" the
/// way `dxc` always lowers an HLSL derivative helper's own parameter, so a
/// glslang-compiled helper simply names the global directly). Before this
/// fix, `canonicalizeSPIRVStage`'s discovery/rewrite walk only ever
/// covered its own `F` argument (the entry point), never a reachable
/// helper's instructions, so `@helper`'s own raw `load ptr addrspace(7)
/// @in_var` survived unconverted straight through
/// `feme::cpu::InlineHelperFunctionsPass`'s later inlining into `@main`,
/// reaching the CPU JIT as a genuinely external, never-defined symbol --
/// `JIT session error: Symbols not found: [ spirv_varN ]` at
/// `vkCreateGraphicsPipelines` time. This is exactly the shape every
/// `dEQP-VK.glsl.derivate.*.in_function.*` case's own helper-function-
/// wrapped `dFdx`/`dFdy`/`fwidth` call takes.
TEST(CanonicalizeStageTest, RewritesSPIRVStageIOInNonEntryHelperFunction) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @in_var = external addrspace(7) constant float, !spirv.Decorations !0
    @out_var = external addrspace(8) global float, !spirv.Decorations !1
    define float @helper() {
      %v = load float, ptr addrspace(7) @in_var
      ret float %v
    }
    define void @main() #0 {
      %r = call float @helper()
      store float %r, ptr addrspace(8) @out_var
      ret void
    }
    attributes #0 = { "feme.shader.stage"="fragment" }
    !0 = !{!2}
    !1 = !{!3}
    !2 = !{i32 30, i32 2}
    !3 = !{i32 30, i32 5}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *Helper = M->getFunction("helper");
  ASSERT_TRUE(Helper);
  bool SawLoad = false;
  for (Instruction &I : instructions(Helper)) {
    EXPECT_FALSE(isa<LoadInst>(&I) &&
                 cast<LoadInst>(&I)->getPointerOperand() ==
                     M->getNamedValue("in_var"));
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (CI && isStageOpCall(*CI, &Kind) && Kind == StageOpKind::InputLoad)
      SawLoad = true;
  }
  EXPECT_TRUE(SawLoad);
  // The entry's own `feme.signature` metadata (built from the helper's
  // discovered stage-IO global, since `main` itself never directly loads
  // or stores one) is still attached, matching the ordinary same-function
  // case's own behavior.
  Function *Main = M->getFunction("main");
  EXPECT_TRUE(Main->getMetadata("feme.signature"));
}

/// A non-builtin SPIR-V `Input`/`Output` global's load/store rewrites to
/// `feme.stage.input.load`/`output.store`, and an `EntrySignature` is
/// attached recording its `Location`.
TEST(CanonicalizeStageTest, RewritesSPIRVStageIOAndBuildsSignature) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @in_var = external addrspace(7) constant float, !spirv.Decorations !0
    @out_var = external addrspace(8) global float, !spirv.Decorations !1
    define void @main() #0 {
      %v = load float, ptr addrspace(7) @in_var
      store float %v, ptr addrspace(8) @out_var
      ret void
    }
    attributes #0 = { "feme.shader.stage"="fragment" }
    !0 = !{!2}
    !1 = !{!3}
    !2 = !{i32 30, i32 2}
    !3 = !{i32 30, i32 5}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  ASSERT_TRUE(F->getMetadata("feme.signature"));
  unsigned SawLoad = 0, SawStore = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind))
      continue;
    if (Kind == StageOpKind::InputLoad)
      ++SawLoad;
    if (Kind == StageOpKind::OutputStore)
      ++SawStore;
  }
  EXPECT_EQ(SawLoad, 1u);
  EXPECT_EQ(SawStore, 1u);
}

/// A SPIR-V *graphics* builtin interface variable (a `BuiltIn` decoration,
/// code 11, rather than a `Location` one) becomes a system-value signature
/// element -- the identity the software rasterizer needs to find a vertex
/// stage's `SV_Position` output and a fragment stage's `SV_Depth` one
/// (roadmap V6's graphics stage compilation).
TEST(CanonicalizeStageTest, MapsSPIRVBuiltInsToSystemValues) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_VertexIndex = external addrspace(7) constant i32, !spirv.Decorations !0
    @gl_Position = external addrspace(8) global <4 x float>, !spirv.Decorations !1
    @out_var = external addrspace(8) global <4 x float>, !spirv.Decorations !2
    define void @main() #0 {
      %vid = load i32, ptr addrspace(7) @gl_VertexIndex
      %f = sitofp i32 %vid to float
      %v = insertelement <4 x float> poison, float %f, i32 0
      store <4 x float> %v, ptr addrspace(8) @gl_Position
      store <4 x float> %v, ptr addrspace(8) @out_var
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !0 = !{!3}
    !1 = !{!4}
    !2 = !{!5}
    !3 = !{i32 11, i32 42}
    !4 = !{i32 11, i32 0}
    !5 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 3u);

  const SignatureElement &VertexIndex = Sig->Elements[0];
  EXPECT_EQ(VertexIndex.Direction, SignatureDirection::Input);
  EXPECT_EQ(VertexIndex.SystemValue, SignatureSystemValue::VertexID);
  EXPECT_FALSE(VertexIndex.Location.has_value());

  const SignatureElement &Position = Sig->Elements[1];
  EXPECT_EQ(Position.Direction, SignatureDirection::Output);
  EXPECT_EQ(Position.SystemValue, SignatureSystemValue::Position);
  EXPECT_EQ(Position.ComponentCount, 4u);

  const SignatureElement &Varying = Sig->Elements[2];
  EXPECT_EQ(Varying.Direction, SignatureDirection::Output);
  EXPECT_EQ(Varying.SystemValue, SignatureSystemValue::None);
  ASSERT_TRUE(Varying.Location.has_value());
  EXPECT_EQ(*Varying.Location, 0u);
}

/// (Roadmap L134(d)) Per the Vulkan spec (`primsrast.adoc`'s "Sample
/// Shading" section), a fragment shader entry point that *statically
/// uses* an input variable decorated `BuiltIn SampleId`/`SamplePosition`
/// must force per-sample shading, even if the loaded value is never
/// actually consumed by anything (e.g. a bare `gl_SampleID;` expression
/// statement -- exactly the shape `dEQP-VK.draw.*.implicit_sample_
/// shading.sample_{id,position}_static_use` compiles to: glslang still
/// emits the `BuiltIn`-decorated global and lists it in `OpEntryPoint`'s
/// own interface operand, but generates no `OpLoad` for it at all, since
/// the loaded value has no further use). `canonicalizeSPIRVStage`'s
/// primary discovery walk (over the entry's own load/store instructions)
/// can never find such a global, since no load instruction referencing it
/// exists to walk -- this must still produce a `SignatureElement` so
/// `Executor.cpp`'s `PerSampleShading` check (which looks for exactly
/// this system value) can see it. `@gl_FragDepth` here is an ordinary,
/// genuinely-used `BuiltIn` output included only so this fragment entry
/// has a valid signature at all (matching every other fragment-stage
/// test in this file); it is not itself under test.
TEST(CanonicalizeStageTest,
    RecordsUnusedSampleIdAndSamplePositionBuiltInsAsInputSignatureElements) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_SampleID = external addrspace(7) constant i32, !spirv.Decorations !0
    @gl_SamplePosition = external addrspace(7) constant <2 x float>, !spirv.Decorations !1
    @gl_FragDepth = external addrspace(8) global float, !spirv.Decorations !2
    define void @main() #0 {
      %sid = load i32, ptr addrspace(7) @gl_SampleID
      store float 0.0, ptr addrspace(8) @gl_FragDepth
      ret void
    }
    attributes #0 = { "feme.shader.stage"="fragment" }
    !0 = !{!3}
    !1 = !{!4}
    !2 = !{!5}
    !3 = !{i32 11, i32 18}
    !4 = !{i32 11, i32 19}
    !5 = !{i32 11, i32 22}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());

  // `gl_SampleID` is genuinely loaded above (so this element's own
  // discovery does not depend on this fix), used only to make the test's
  // own IR plausible/well-formed. `gl_SamplePosition` has no load at all
  // anywhere in the module -- its own `SignatureElement` can only come
  // from this fix's own additional module-globals walk.
  const SignatureElement *SampleID = findElement(
      *Sig, SignatureDirection::Input, SignatureSystemValue::SampleIndex);
  ASSERT_NE(SampleID, nullptr);

  const SignatureElement *SamplePosition =
      findElement(*Sig, SignatureDirection::Input,
                  SignatureSystemValue::SamplePosition);
  ASSERT_NE(SamplePosition, nullptr);
}

/// (Roadmap H21a) `VK_EXT_transform_feedback`'s own `XfbBuffer` (36),
/// `Offset` (35, reused for its transform-feedback meaning) and
/// `XfbStride` (37) decorations map onto `SignatureElement::XfbBuffer`/
/// `XfbOffset`/`XfbStride` for an `Output` variable that carries them, and
/// leave `XfbBuffer` unset (`std::nullopt`) for one that does not (e.g.
/// `gl_Position`, decorated only with `BuiltIn` here, never captured by a
/// real shader). This test only exercises the reflection plumbing itself
/// -- no feature bit is flipped and no buffer is actually written yet
/// (that is a later roadmap H21 row).
TEST(CanonicalizeStageTest, MapsXfbDecorationsToTransformFeedbackCapture) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_Position = external addrspace(8) global <4 x float>, !spirv.Decorations !0
    @out_var = external addrspace(8) global <4 x float>, !spirv.Decorations !1
    define void @main() #0 {
      %v = load <4 x float>, ptr addrspace(8) @gl_Position
      store <4 x float> %v, ptr addrspace(8) @gl_Position
      store <4 x float> %v, ptr addrspace(8) @out_var
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !0 = !{!2}
    !1 = !{!3, !4, !5, !6}
    !2 = !{i32 11, i32 0}
    !3 = !{i32 30, i32 0}
    !4 = !{i32 36, i32 1}
    !5 = !{i32 35, i32 16}
    !6 = !{i32 37, i32 32}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 2u);

  const SignatureElement &Position = Sig->Elements[0];
  EXPECT_EQ(Position.SystemValue, SignatureSystemValue::Position);
  EXPECT_FALSE(Position.XfbBuffer.has_value());
  EXPECT_FALSE(Position.XfbOffset.has_value());
  EXPECT_EQ(Position.XfbStride, 0u);

  const SignatureElement &Varying = Sig->Elements[1];
  ASSERT_TRUE(Varying.Location.has_value());
  EXPECT_EQ(*Varying.Location, 0u);
  ASSERT_TRUE(Varying.XfbBuffer.has_value());
  EXPECT_EQ(*Varying.XfbBuffer, 1u);
  EXPECT_EQ(Varying.XfbOffset, 16u);
  EXPECT_EQ(Varying.XfbStride, 32u);
}

/// (Roadmap H173) A geometry entry point's own `Stream` (29) decoration
/// -- paired with `spirv.EmitStreamVertex`/`spirv.EndStreamPrimitive`
/// (roadmap H39)'s own real stream operand -- maps onto
/// `SignatureElement::Stream`, defaulting to 0 for an element that
/// carries none (e.g. a plain single-stream geometry output, or any
/// non-geometry stage's element): this is the plumbing
/// `Executor.cpp`'s own `RasterizationStream`-selected-stream rasterization
/// and transform-feedback capture (`GSOutputElementsByStream`) needs to
/// see a real, non-zero stream from an actually-imported SPIR-V module,
/// rather than only from a hand-constructed `EntrySignature` (as the
/// existing `ExecutorTest.cpp` unit tests for multi-stream geometry did
/// before this row).
TEST(CanonicalizeStageTest, MapsStreamDecorationToGeometryOutputStream) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @stream0_var = external addrspace(8) global <4 x float>, !spirv.Decorations !0
    @stream1_var = external addrspace(8) global <4 x float>, !spirv.Decorations !1
    define void @main() #0 {
      %v = load <4 x float>, ptr addrspace(8) @stream0_var
      store <4 x float> %v, ptr addrspace(8) @stream0_var
      store <4 x float> %v, ptr addrspace(8) @stream1_var
      ret void
    }
    attributes #0 = { "feme.shader.stage"="geometry" }
    !0 = !{!2}
    !1 = !{!3, !4}
    !2 = !{i32 30, i32 0}
    !3 = !{i32 30, i32 1}
    !4 = !{i32 29, i32 1}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 2u);

  const SignatureElement &StreamZero = Sig->Elements[0];
  ASSERT_TRUE(StreamZero.Location.has_value());
  EXPECT_EQ(*StreamZero.Location, 0u);
  EXPECT_EQ(StreamZero.Stream, 0u);

  const SignatureElement &StreamOne = Sig->Elements[1];
  ASSERT_TRUE(StreamOne.Location.has_value());
  EXPECT_EQ(*StreamOne.Location, 1u);
  EXPECT_EQ(StreamOne.Stream, 1u);
}

/// (Roadmap H101c) GLSL's own "array of block instances" syntax
/// (`layout(xfb_buffer=0, ...) out Block { uvec4 a; } block[3];`) is
/// GLSL/SPIR-V's own model for 3 *independently*-captured transform-
/// feedback streams sharing one interface-block type -- each `block[k]`
/// targets its own buffer `XfbBuffer + k` (the Vulkan spec's own model
/// for this shape), never `RowCount`-many rows packed back-to-back
/// within one buffer the way a real matrix or a block member's own
/// array member already is. `SignatureElement::XfbBufferArrayStride`
/// records the block's one member's own row count (1 here, for a plain
/// `uvec4` member) so `Executor.cpp`'s `captureTransformFeedback` can
/// recover each instance's own row and route it to its own buffer. This
/// case's `RowCount` (3, the instance count) already equals
/// `XfbBufferArrayStride` (1) times the instance count, so this is the
/// simplest sub-case: no matrix-row splitting is needed within one
/// instance.
TEST(CanonicalizeStageTest,
    MapsArrayOfBlockInstancesWithSimpleMemberToXfbBufferArrayStride) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @block = external addrspace(8) global [3 x { <4 x i32> }], !spirv.Decorations !4, !feme.spirv.MemberDecorations !8
    define void @main() #0 {
      store <4 x i32> <i32 1, i32 2, i32 3, i32 4>, ptr addrspace(8) @block
      store <4 x i32> <i32 5, i32 6, i32 7, i32 8>, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 16)
      store <4 x i32> <i32 9, i32 10, i32 11, i32 12>, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 32)
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !1 = !{i32 30, i32 0}
    !2 = !{i32 36, i32 0}
    !3 = !{i32 37, i32 16}
    !4 = !{!1, !2, !3}
    !5 = !{i32 35, i32 0}
    !6 = !{!5}
    !7 = !{i32 0, !6}
    !8 = !{!7}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);

  const SignatureElement &Elt = Sig->Elements[0];
  EXPECT_EQ(Elt.RowCount, 3u);
  EXPECT_EQ(Elt.XfbBufferArrayStride, 1u);
  ASSERT_TRUE(Elt.XfbBuffer.has_value());
  EXPECT_EQ(*Elt.XfbBuffer, 0u);

  // Each instance's own store resolves to its own `Row` (0, 1, 2) --
  // `Executor.cpp` recovers the buffer index directly from `Row` here
  // (`XfbBufferArrayStride == 1` means `Row` already *is* the instance
  // index).
  std::set<uint64_t> SeenRows;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    std::optional<uint64_t> Row = getStageOpConstantOperand(*CI, 1);
    ASSERT_TRUE(Row.has_value());
    SeenRows.insert(*Row);
  }
  EXPECT_EQ(SeenRows, (std::set<uint64_t>{0, 1, 2}));
}

/// (Roadmap H101c) The harder sub-case of the same "array of block
/// instances" shape: the block's one member is itself a matrix
/// (`layout(xfb_buffer=0, ...) out Block { mat4 var; } block[3];`, the
/// exact shape `dEQP-VK.transform_feedback.fuzz.
/// instance_array_basic_type.mat4.{geometry,vertex}` take). Now
/// `getStageIORowShape` flattens `RowCount` to 12 (3 instances * 4
/// matrix rows/columns), conflating the instance index and the matrix's
/// own column index into one `Row` -- `XfbBufferArrayStride` (4, the
/// matrix's own column count) is what lets `Executor.cpp` split `Row`
/// back into `(Instance, InnerRow) = (Row / 4, Row % 4)`.
///
/// Before this milestone's own `resolveRowComponent`/`storeStageIOValue`
/// fix, a whole-matrix store's own base `Row` (the instance index,
/// resolved by `resolveRowComponent`) was double-counted against the
/// matrix's own column index a second time by `storeStageIOValue`'s
/// array-decomposition recursion (which unconditionally overwrote,
/// rather than combined with, its own incoming `Row`), producing rows
/// far out of `RowCount`'s own range (e.g. 16-19 instead of 4-7 for
/// instance 1) -- `dEQP-VK.transform_feedback.fuzz.
/// instance_array_basic_type.mat4.vertex`'s own `feme-graphics-
/// validate-stage` failure ("row 19 is out of range for element 0")
/// exposed this.
TEST(CanonicalizeStageTest,
    MapsArrayOfBlockInstancesWithMatrixMemberToXfbBufferArrayStride) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @block = external addrspace(8) global [3 x { [4 x <4 x float>] }], !spirv.Decorations !4, !feme.spirv.MemberDecorations !8
    define void @main() #0 {
      store [4 x <4 x float>] [<4 x float> <float 1.0, float 2.0, float 3.0, float 4.0>, <4 x float> <float 5.0, float 6.0, float 7.0, float 8.0>, <4 x float> <float 9.0, float 10.0, float 11.0, float 12.0>, <4 x float> <float 13.0, float 14.0, float 15.0, float 16.0>], ptr addrspace(8) @block
      store [4 x <4 x float>] [<4 x float> <float 17.0, float 18.0, float 19.0, float 20.0>, <4 x float> <float 21.0, float 22.0, float 23.0, float 24.0>, <4 x float> <float 25.0, float 26.0, float 27.0, float 28.0>, <4 x float> <float 29.0, float 30.0, float 31.0, float 32.0>], ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 64)
      store [4 x <4 x float>] [<4 x float> <float 33.0, float 34.0, float 35.0, float 36.0>, <4 x float> <float 37.0, float 38.0, float 39.0, float 40.0>, <4 x float> <float 41.0, float 42.0, float 43.0, float 44.0>, <4 x float> <float 45.0, float 46.0, float 47.0, float 48.0>], ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 128)
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !1 = !{i32 30, i32 0}
    !2 = !{i32 36, i32 0}
    !3 = !{i32 37, i32 64}
    !4 = !{!1, !2, !3}
    !5 = !{i32 35, i32 0}
    !6 = !{!5}
    !7 = !{i32 0, !6}
    !8 = !{!7}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);

  const SignatureElement &Elt = Sig->Elements[0];
  EXPECT_EQ(Elt.RowCount, 12u);
  EXPECT_EQ(Elt.XfbBufferArrayStride, 4u);
  ASSERT_TRUE(Elt.XfbBuffer.has_value());
  EXPECT_EQ(*Elt.XfbBuffer, 0u);

  // Instance 0's own 4 columns resolve to rows 0-3, instance 1's to
  // rows 4-7, instance 2's to rows 8-11 -- never double-counted (e.g.
  // instance 1 at rows 16-19) and never collapsed onto instance 0's own
  // rows.
  std::set<uint64_t> SeenRows;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    std::optional<uint64_t> Row = getStageOpConstantOperand(*CI, 1);
    ASSERT_TRUE(Row.has_value());
    SeenRows.insert(*Row);
  }
  EXPECT_EQ(SeenRows,
           (std::set<uint64_t>{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11}));
}

/// (Roadmap H101j) The same "array of block instances with a matrix
/// member" shape as
/// `MapsArrayOfBlockInstancesWithMatrixMemberToXfbBufferArrayStride`
/// above, but with the block's matrix member declared using the *tight*
/// `[4 x [4 x float]]` array-of-scalar-array shape
/// `SPIRVToLLVMPatterns.cpp`'s "tight vector" retry (roadmap H101i)
/// substitutes for the ordinary `[4 x <4 x float>]` array-of-real-vector
/// shape whenever the real vector's own ABI-aligned placement can't
/// reproduce a struct member's actual, tightly-packed declared offset --
/// exactly the shape `dEQP-VK.transform_feedback.fuzz.*instance_array*`
/// hits at pipeline creation (`feme-graphics-validate-stage`'s own
/// "component N is out of range for element M" diagnostic). Each whole-
/// matrix store's own *value* type remains the ordinary, real
/// `[4 x <4 x float>]` -- SPIRVToLLVM's independent, unmodified
/// `spirv::MatrixType` conversion registration produces this for any
/// standalone matrix value, regardless of what a struct member
/// substitutes its own declared type to -- so this deliberately exercises
/// the exact type-identity split (declared member type vs. real value
/// type) `getStageIORowShape`/`resolveRowComponent`'s own H101j fix
/// reconciles. The declared member type wraps its tight `[4 x [4 x
/// float]]` array in the named `%feme.tight_vector` struct
/// `SPIRVToLLVMPatterns.cpp`'s own `getTightVectorArrayType` marker uses,
/// mirroring the real shape that fix produces; without recognizing this
/// marker, this signature computed a bogus `RowCount` of 48 (12 real rows
/// * 4 more, the tight array's own inner scalar level folded into
/// `RowCount` a second time instead of treated as `ComponentCount`), and
/// `resolveRowComponent`'s own then-`PerRowTy == ValueTy` exact-type check
/// never matched the real, value-side `[4 x <4 x float>]`, producing
/// wildly wrong `(Row, Component)` pairs -- and, before the marker itself,
/// a plain (unmarked) `[4 x [4 x float]]` was indistinguishable from a
/// genuinely-declared 2-level scalar array, regressing
/// `dEQP-VK.transform_feedback.fuzz.2_level_array.*`.
TEST(CanonicalizeStageTest,
    MapsArrayOfBlockInstancesWithTightMatrixMemberToXfbBufferArrayStride) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    %feme.tight_vector = type { [4 x float] }
    @block = external addrspace(8) global [3 x { [4 x %feme.tight_vector] }], !spirv.Decorations !4, !feme.spirv.MemberDecorations !8
    define void @main() #0 {
      store [4 x <4 x float>] [<4 x float> <float 1.0, float 2.0, float 3.0, float 4.0>, <4 x float> <float 5.0, float 6.0, float 7.0, float 8.0>, <4 x float> <float 9.0, float 10.0, float 11.0, float 12.0>, <4 x float> <float 13.0, float 14.0, float 15.0, float 16.0>], ptr addrspace(8) @block
      store [4 x <4 x float>] [<4 x float> <float 17.0, float 18.0, float 19.0, float 20.0>, <4 x float> <float 21.0, float 22.0, float 23.0, float 24.0>, <4 x float> <float 25.0, float 26.0, float 27.0, float 28.0>, <4 x float> <float 29.0, float 30.0, float 31.0, float 32.0>], ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 64)
      store [4 x <4 x float>] [<4 x float> <float 33.0, float 34.0, float 35.0, float 36.0>, <4 x float> <float 37.0, float 38.0, float 39.0, float 40.0>, <4 x float> <float 41.0, float 42.0, float 43.0, float 44.0>, <4 x float> <float 45.0, float 46.0, float 47.0, float 48.0>], ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 128)
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !1 = !{i32 30, i32 0}
    !2 = !{i32 36, i32 0}
    !3 = !{i32 37, i32 64}
    !4 = !{!1, !2, !3}
    !5 = !{i32 35, i32 0}
    !6 = !{!5}
    !7 = !{i32 0, !6}
    !8 = !{!7}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);

  const SignatureElement &Elt = Sig->Elements[0];
  // Exactly like the real-vector-column shape above: 3 instances * 4
  // matrix rows/columns = 12, not 48 (the bogus row-count a "fold every
  // array level into RowCount" reading of the tight shape would produce).
  EXPECT_EQ(Elt.RowCount, 12u);
  EXPECT_EQ(Elt.ComponentCount, 4u);
  EXPECT_EQ(Elt.XfbBufferArrayStride, 4u);
  ASSERT_TRUE(Elt.XfbBuffer.has_value());
  EXPECT_EQ(*Elt.XfbBuffer, 0u);

  // Instance 0's own 4 columns resolve to rows 0-3, instance 1's to
  // rows 4-7, instance 2's to rows 8-11 -- the same result as the
  // real-vector-column shape, despite the member's own declared type
  // differing.
  std::set<uint64_t> SeenRows;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    std::optional<uint64_t> Row = getStageOpConstantOperand(*CI, 1);
    ASSERT_TRUE(Row.has_value());
    SeenRows.insert(*Row);
  }
  EXPECT_EQ(SeenRows,
           (std::set<uint64_t>{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11}));
}

/// (Roadmap L371) The genuine *multi*-member sub-case of "array of block
/// instances" (`layout(xfb_buffer=0, ...) out Block { uint a; vec2 b; }
/// block[2];`) -- unlike the single-member cases above, this decomposes
/// into one `SignatureElement` per real member (`TakeBlockPath`'s own
/// per-member loop), each of which must *independently* carry its own
/// `XfbBufferArrayStride` (that member's own per-instance row count: 1
/// for both `uint` and `vec2` here, since a plain vector is one row
/// regardless of its own component count) so `Executor.cpp` can route
/// each instance to its own `XfbBuffer + k`, exactly as the single-member
/// mechanism already does -- this is the exact shape `dEQP-VK.
/// transform_feedback.fuzz.random_geometry.
/// nested_structs_instance_arrays.{2,31}` hit (a 3-member version of this
/// same shape): before this fix, every leaf of this decomposition was
/// hardcoded to `XfbBufferArrayStride=0`, so `Executor.cpp`'s capture loop
/// packed every instance's own row into the *same* buffer at the wrong
/// offset, silently dropping every instance but the first (the "received
/// 0" symptom for every byte past the first instance's own span).
TEST(CanonicalizeStageTest,
    MapsArrayOfBlockInstancesWithMultipleMembersToXfbBufferArrayStride) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @block = external addrspace(8) global [2 x { i32, <2 x float> }], !spirv.Decorations !4, !feme.spirv.MemberDecorations !20
    define void @main() #0 {
      ; Instance 0 (bytes [0, 16)).
      store i32 89, ptr addrspace(8) @block
      store <2 x float> <float 1.000000e+00, float 2.000000e+00>, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 8)
      ; Instance 1 (bytes [16, 32)).
      store i32 75, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 16)
      store <2 x float> <float 3.000000e+00, float 4.000000e+00>, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 24)
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !1 = !{i32 30, i32 0}
    !2 = !{i32 36, i32 0}
    !3 = !{i32 37, i32 16}
    !4 = !{!1, !2, !3}
    !10 = !{i32 0, !11}
    !11 = !{!12}
    !12 = !{i32 35, i32 0}
    !13 = !{i32 1, !14}
    !14 = !{!15}
    !15 = !{i32 35, i32 8}
    !20 = !{!10, !13}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 2u);

  const SignatureElement &EltA = Sig->Elements[0];
  EXPECT_EQ(EltA.RowCount, 2u);
  EXPECT_EQ(EltA.XfbBufferArrayStride, 1u);
  ASSERT_TRUE(EltA.XfbBuffer.has_value());
  EXPECT_EQ(*EltA.XfbBuffer, 0u);
  EXPECT_EQ(EltA.XfbOffset, 0u);

  const SignatureElement &EltB = Sig->Elements[1];
  EXPECT_EQ(EltB.RowCount, 2u);
  EXPECT_EQ(EltB.XfbBufferArrayStride, 1u);
  ASSERT_TRUE(EltB.XfbBuffer.has_value());
  EXPECT_EQ(*EltB.XfbBuffer, 0u);
  EXPECT_EQ(EltB.XfbOffset, 8u);

  // Each member's own instance 0/1 stores resolve to `Row` 0/1
  // respectively (`XfbBufferArrayStride == 1` means `Row` already *is*
  // the instance index, exactly like the single-member simple-member
  // case above).
  struct Store {
    uint64_t ElementID, Row;
  };
  SmallVector<Store> Stores;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    Stores.push_back(
        {cast<ConstantInt>(CI->getArgOperand(0))->getZExtValue(),
         cast<ConstantInt>(CI->getArgOperand(1))->getZExtValue()});
  }
  // A vector-valued member (`<2 x float>`) decomposes into one store per
  // component, so collect the distinct `(ElementID, Row)` pairs actually
  // seen rather than asserting an exact store count.
  std::set<std::pair<uint64_t, uint64_t>> SeenElementRows;
  for (const Store &S : Stores)
    SeenElementRows.insert({S.ElementID, S.Row});
  EXPECT_EQ(SeenElementRows,
           (std::set<std::pair<uint64_t, uint64_t>>{
               {0, 0}, {0, 1}, {1, 0}, {1, 1}}));
}

/// An xfb block member that is an array of structs records, on each
/// leaf, how many rows one struct instance holds and the struct's byte
/// stride, so the executor's capture steps between instances by the stride
/// instead of packing every instance's rows contiguously.
TEST(CanonicalizeStageTest, RecordsXfbInstanceLayoutForArrayOfStructMember) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @block = external addrspace(8) global { [2 x { i32, [2 x <2 x float>] }] }, !spirv.Decorations !4, !feme.spirv.MemberDecorations !8
    define void @main() #0 {
      store <2 x float> <float 1.000000e+00, float 2.000000e+00>, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 8)
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !1 = !{i32 30, i32 0}
    !2 = !{i32 36, i32 0}
    !3 = !{i32 37, i32 48}
    !4 = !{!1, !2, !3}
    !5 = !{i32 35, i32 0}
    !6 = !{!5}
    !7 = !{i32 0, !6}
    !8 = !{!7}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  const SignatureElement *Leaf = nullptr;
  for (const SignatureElement &E : Sig->Elements)
    if (E.XfbInstanceRows != 0)
      Leaf = &E;
  ASSERT_NE(Leaf, nullptr);
  EXPECT_EQ(Leaf->XfbInstanceStride, 24u);
  EXPECT_EQ(Leaf->RowCount % Leaf->XfbInstanceRows, 0u);
  EXPECT_TRUE(verifySignature(*Sig));
}

/// (Roadmap L363) `isShapeCompatible`'s own marker-unwrapping, before
/// this, only ever ran on \p Declared (a struct member's own declared
/// type) -- documented as safe because a *value*'s own type (\p Actual)
/// was assumed to always be the real, unmarked `array<N x vector<M x
/// Scalar>>` shape, never itself marker-wrapped. A genuinely-declared,
/// *directly authored* 2-level array of a narrow (`mat2`) matrix (e.g.
/// `layout(xfb_buffer=0, xfb_offset=0) out Block { mat2 var[2][2]; }
/// block;`, `dEQP-VK.transform_feedback.fuzz.2_level_array.mat2.
/// geometry`'s own exact shape) breaks that assumption: a `mat2`'s own
/// narrow (8-byte) column needs the same tight-vector ABI substitution a
/// struct member's declared type gets, applied by
/// `SPIRVToLLVMPatterns.cpp`'s *matrix*-value conversion itself, so a
/// whole-matrix store's own value type here is `[2 x %feme.tight_vector.
/// f32x2]` (an array of marker-wrapped columns), not the plain `[2 x <2 x
/// float>]` every prior matrix-value test above used. Before this fix,
/// `resolveRowComponent`'s peeling loop never recognized this as a match
/// at the matrix-column-array level (`isShapeCompatible` only unwrapped
/// \p Declared's own marker, and \p Declared never had one here), over-
/// peeling one further level and computing a `Row` double
/// `buildStageStorage`'s own matching `RowCount` -- an out-of-bounds
/// `StageStorage` write past this element's own 64-byte allocation
/// (`double free or corruption`, root-caused via `valgrind`). Unwrapping
/// a marker on \p Actual symmetrically fixes this.
TEST(CanonicalizeStageTest,
    MapsTwoLevelArrayOfTightMatrixValueToRowAndComponentCount) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    %feme.tight_vector.f32x2 = type { [2 x float] }
    @block = external addrspace(8) global [2 x [2 x [2 x <2 x float>]]], !spirv.Decorations !4, !feme.spirv.MemberDecorations !8
    define void @main() #0 {
      store [2 x %feme.tight_vector.f32x2] [%feme.tight_vector.f32x2 { [2 x float] [float 1.0, float 2.0] }, %feme.tight_vector.f32x2 { [2 x float] [float 3.0, float 4.0] }], ptr addrspace(8) @block
      store [2 x %feme.tight_vector.f32x2] [%feme.tight_vector.f32x2 { [2 x float] [float 5.0, float 6.0] }, %feme.tight_vector.f32x2 { [2 x float] [float 7.0, float 8.0] }], ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 16)
      store [2 x %feme.tight_vector.f32x2] [%feme.tight_vector.f32x2 { [2 x float] [float 9.0, float 10.0] }, %feme.tight_vector.f32x2 { [2 x float] [float 11.0, float 12.0] }], ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 32)
      store [2 x %feme.tight_vector.f32x2] [%feme.tight_vector.f32x2 { [2 x float] [float 13.0, float 14.0] }, %feme.tight_vector.f32x2 { [2 x float] [float 15.0, float 16.0] }], ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 48)
      ret void
    }
    attributes #0 = { "feme.shader.stage"="geometry" }
    !1 = !{i32 30, i32 0}
    !2 = !{i32 36, i32 0}
    !3 = !{i32 37, i32 64}
    !4 = !{!1, !2, !3}
    !5 = !{i32 35, i32 0}
    !6 = !{!5}
    !7 = !{i32 0, !6}
    !8 = !{!7}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);

  const SignatureElement &Elt = Sig->Elements[0];
  // 2 (outer) * 2 (inner) * 2 (matrix columns) = 8 rows, each a
  // 2-component (vec2) column -- not 16 (over-peeled one level further)
  // or any other bogus count.
  EXPECT_EQ(Elt.RowCount, 8u);
  EXPECT_EQ(Elt.ComponentCount, 2u);

  // Every one of the 4 whole-matrix stores above decomposes into its own
  // 2 column rows, covering 0-7 exactly once each -- never doubled (e.g.
  // 0, 2, 4, 6 only, silently skipping every odd row and writing past
  // row 7) the way the pre-fix over-peeling produced.
  std::set<uint64_t> SeenRows;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    std::optional<uint64_t> Row = getStageOpConstantOperand(*CI, 1);
    ASSERT_TRUE(Row.has_value());
    SeenRows.insert(*Row);
  }
  EXPECT_EQ(SeenRows, (std::set<uint64_t>{0, 1, 2, 3, 4, 5, 6, 7}));
}

/// (Roadmap H101j) The tight-array shape as it arises for a *non-matrix*
/// array-of-vectors member (e.g. `layout(xfb_buffer=0, ...) out Block {
/// ivec2 var[2]; } block;`, a single block instance -- no array-of-
/// instances wrapper -- with one member that is itself an array of
/// 2-component vectors): `SPIRVToLLVMPatterns.cpp`'s tight-vector retry
/// can substitute the member's own declared type with a marker-wrapped
/// `[2 x %feme.tight_vector]` in place of the ordinary `[2 x <2 x i32>]`,
/// exactly like the matrix case above but without any surrounding
/// array-of-block-instances dimension. A single whole-array store's own
/// value type remains the real `[2 x <2 x i32>]`.
TEST(CanonicalizeStageTest,
    MapsTightArrayOfVectorsMemberToRowAndComponentCount) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    %feme.tight_vector = type { [2 x i32] }
    @block = external addrspace(8) global { [2 x %feme.tight_vector] }, !spirv.Decorations !4, !feme.spirv.MemberDecorations !8
    define void @main() #0 {
      store [2 x <2 x i32>] [<2 x i32> <i32 1, i32 2>, <2 x i32> <i32 3, i32 4>], ptr addrspace(8) @block
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !1 = !{i32 30, i32 0}
    !2 = !{i32 36, i32 0}
    !3 = !{i32 37, i32 8}
    !4 = !{!1, !2, !3}
    !5 = !{i32 35, i32 0}
    !6 = !{!5}
    !7 = !{i32 0, !6}
    !8 = !{!7}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);

  const SignatureElement &Elt = Sig->Elements[0];
  EXPECT_EQ(Elt.RowCount, 2u);
  EXPECT_EQ(Elt.ComponentCount, 2u);

  std::set<uint64_t> SeenRows;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    std::optional<uint64_t> Row = getStageOpConstantOperand(*CI, 1);
    ASSERT_TRUE(Row.has_value());
    SeenRows.insert(*Row);
  }
  EXPECT_EQ(SeenRows, (std::set<uint64_t>{0, 1}));
}

/// (Roadmap H101j) The critical negative case the marker struct exists
/// to distinguish from the tight-vector cases above: a genuinely
/// directly-declared 2-level scalar array (e.g. `float xs[2][2]`,
/// `dEQP-VK.transform_feedback.fuzz.2_level_array.float`'s own shape --
/// discovered, during this milestone's own closing regression sweep, to
/// be an actual real-world shape this codebase's own CTS suite exercises,
/// not merely a hypothetical). Bit-for-bit, `[2 x [2 x float]]` here is
/// identical to the tight-matrix-column case above's own inner shape --
/// only the *absence* of the `%feme.tight_vector` marker tells them
/// apart. Before the marker fix (an earlier, purely positional "first
/// array is a row, any later array-of-scalar is a component" heuristic),
/// this shape was misclassified as `RowCount=2, ComponentCount=2` instead
/// of the correct `RowCount=4, ComponentCount=1` -- a regression this
/// test guards against.
TEST(CanonicalizeStageTest,
    DoesNotMisclassifyGenuineTwoLevelScalarArrayAsTightVector) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @xs = external addrspace(8) global [2 x [2 x float]], !spirv.Decorations !0
    define void @main() #0 {
      store [2 x [2 x float]] [[2 x float] [float 1.0, float 2.0], [2 x float] [float 3.0, float 4.0]], ptr addrspace(8) @xs
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);

  const SignatureElement &Elt = Sig->Elements[0];
  EXPECT_EQ(Elt.RowCount, 4u);
  EXPECT_EQ(Elt.ComponentCount, 1u);

  std::set<uint64_t> SeenRows;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    std::optional<uint64_t> Row = getStageOpConstantOperand(*CI, 1);
    ASSERT_TRUE(Row.has_value());
    SeenRows.insert(*Row);
  }
  EXPECT_EQ(SeenRows, (std::set<uint64_t>{0, 1, 2, 3}));
}

/// (Roadmap H101h) The same "array of block instances" shape as
/// `MapsArrayOfBlockInstancesWithSimpleMemberToXfbBufferArrayStride`
/// above, but with the block's one member a *narrow* (3-wide,
/// non-power-of-two) vector (`layout(xfb_buffer=0, ...) out Block {
/// ivec3 var; } block[3];`, the exact shape `dEQP-VK.transform_feedback.
/// fuzz.instance_array_basic_type.ivec3.{geometry,vertex}` take) rather
/// than a 4-wide one. `{<3 x i32>}`'s own `DataLayout::
/// getTypeAllocSize` is 16 (LLVM pads a 3-wide vector up to a 4-wide
/// SIMD register's worth), but the real SPIR-V-imported array addresses
/// each instance only 12 bytes apart -- `ivec3`'s own tightly packed
/// 3-`i32` size, with no trailing padding between instances. Before this
/// row's own fix, `resolveRowComponent`'s array-peeling loop divided
/// each instance's own real byte offset (0, 12, 24) by the padded 16
/// instead of the packed 12, resolving instances 1 and 2 to `Row`s 0 and
/// 1 respectively instead of 1 and 2 -- instance 2's own store silently
/// overwrote instance 0's own row instead of landing in its own, exactly
/// this milestone's own "received a different row's own value" symptom.
/// Fixed by reusing `getPackedElementSize` (originally added for
/// `FoldsConstantVertexIndexIntoMultiMemberInterfaceBlockOutputStore`'s
/// mesh-specific gap, roadmap H6l) for this array-peeling loop's own
/// `RowSize`, since the same ABI-padding-vs-tight-packing gap turns out
/// not to be mesh-specific after all.
TEST(CanonicalizeStageTest,
    MapsArrayOfBlockInstancesWithNarrowVectorMemberToDistinctRows) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @block = external addrspace(8) global [3 x { <3 x i32> }], !spirv.Decorations !4, !feme.spirv.MemberDecorations !8
    define void @main() #0 {
      store <3 x i32> <i32 1, i32 2, i32 3>, ptr addrspace(8) @block
      store <3 x i32> <i32 4, i32 5, i32 6>, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 12)
      store <3 x i32> <i32 7, i32 8, i32 9>, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 24)
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !1 = !{i32 30, i32 0}
    !2 = !{i32 36, i32 0}
    !3 = !{i32 37, i32 12}
    !4 = !{!1, !2, !3}
    !5 = !{i32 35, i32 0}
    !6 = !{!5}
    !7 = !{i32 0, !6}
    !8 = !{!7}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);

  const SignatureElement &Elt = Sig->Elements[0];
  EXPECT_EQ(Elt.RowCount, 3u);
  EXPECT_EQ(Elt.XfbBufferArrayStride, 1u);
  ASSERT_TRUE(Elt.XfbBuffer.has_value());
  EXPECT_EQ(*Elt.XfbBuffer, 0u);

  // Each instance's own store must resolve to its own distinct `Row`
  // (0, 1, 2) -- not 0, 0, 1, the wrong result `getTypeAllocSize`'s
  // 16-byte padded stride produced before this fix.
  std::set<uint64_t> SeenRows;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    std::optional<uint64_t> Row = getStageOpConstantOperand(*CI, 1);
    ASSERT_TRUE(Row.has_value());
    SeenRows.insert(*Row);
  }
  EXPECT_EQ(SeenRows, (std::set<uint64_t>{0, 1, 2}));
}

/// (Roadmap L259) The same narrow-(3-wide)-vector array-peeling gap
/// `MapsArrayOfBlockInstancesWithNarrowVectorMemberToDistinctRows` above
/// exercises for an `XfbBuffer`-decorated "array of block instances", but
/// for the far more common *ordinary* (non-XFB) case instead: a plain
/// `layout(location=0) in mat4x3 m;` vertex/fragment input, whose four
/// columns (`<3 x float>` each) `SPIRVToLLVMPatterns.cpp`'s own SPIR-V-
/// to-LLVM conversion addresses via constant-offset GEPs 16 bytes apart
/// (0, 16, 32, 48) -- the real, ABI-padded stride every actual target
/// bakes in for a 3-wide vector array element, *not* the 12-byte tightly-
/// packed stride `XfbStride`-captured arrays use. H101h's own fix (before
/// this row's `UseTightArrayStride` parameter existed) unconditionally
/// divided every such residual by the 12-byte tightly-packed stride,
/// resolving this shape's 4th column (byte offset 48) to `Row 4`
/// (`48 / 12`) -- one past `RowCount == 4`'s own last valid row,
/// `feme-graphics-validate-stage`'s own "row 4 is out of range for
/// element" `vkCreateGraphicsPipelines`-time rejection
/// (`dEQP-VK.glsl.matrix.*`/`indexing.varying_array.*_vec3_*` cases
/// whose shape includes a narrow-vector row). Fixed by only using the
/// tightly-packed stride when the underlying global itself is genuinely
/// `XfbBuffer`-decorated (`hasXfbBufferDecoration`), falling back to the
/// real padded stride (`getPaddedElementSize`) otherwise -- this global
/// has no `XfbBuffer` decoration at all, so every column below must
/// resolve to its own distinct row (0, 1, 2, 3), not (0, 1, 2, 4).
TEST(CanonicalizeStageTest,
    ResolvesOrdinaryNarrowVectorMatrixColumnsAtPaddedStrideNotTightStride) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @in_mat = external addrspace(7) constant [4 x <3 x float>], !spirv.Decorations !0
    define void @main() #0 {
      %c0 = load <3 x float>, ptr addrspace(7) @in_mat
      %c1 = load <3 x float>, ptr addrspace(7) getelementptr inbounds nuw (i8, ptr addrspace(7) @in_mat, i64 16)
      %c2 = load <3 x float>, ptr addrspace(7) getelementptr inbounds nuw (i8, ptr addrspace(7) @in_mat, i64 32)
      %c3 = load <3 x float>, ptr addrspace(7) getelementptr inbounds nuw (i8, ptr addrspace(7) @in_mat, i64 48)
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);

  const SignatureElement &Elt = Sig->Elements[0];
  EXPECT_EQ(Elt.RowCount, 4u);
  EXPECT_FALSE(Elt.XfbBuffer.has_value());

  // Each column's own load must resolve to its own distinct `Row` (0, 1,
  // 2, 3) -- not (0, 1, 2, 4), the wrong result dividing by the 12-byte
  // tightly-packed stride instead of the real 16-byte padded one
  // produced before this fix.
  std::set<uint64_t> SeenRows;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::InputLoad)
      continue;
    std::optional<uint64_t> Row = getStageOpConstantOperand(*CI, 1);
    ASSERT_TRUE(Row.has_value());
    SeenRows.insert(*Row);
  }
  EXPECT_EQ(SeenRows, (std::set<uint64_t>{0, 1, 2, 3}));
}

/// (Roadmap L404) `ResolvesOrdinaryNarrowVectorMatrixColumnsAtPaddedStrideNotTightStride`
/// above only exercises a *whole-column* load (`ValueTy` is the entire
/// `<3 x float>` column, so `resolveRowComponent`'s own array-peeling
/// loop stops the moment it lands on any in-range row, regardless of
/// which candidate stride -- tight or padded -- produced it, since the
/// loop's `isShapeCompatible` check fires immediately either way and no
/// `Component` is ever computed). A genuine *per-component* scalar load
/// of one lane of a `mat3`'s column -- `dEQP-VK.pipeline.
/// pipeline_library.vertex_input.single_attribute.mat3.
/// as_r32g32b32_sfloat_rate_vertex`'s own real shape, and every other
/// matrix/narrow-vector-column `Input` attribute whose per-row width is
/// not a power of two -- has nowhere to hide a wrong stride choice this
/// way: `SPIRVToLLVMPatterns.cpp`'s own SPIR-V `Input`-storage-class
/// `spirv.MatrixType` conversion (see that file's own "MLIR upstream has
/// no spirv.MatrixType conversion" comment) always folds a bare,
/// undecorated `Input` global's GEPs at the *tight*, ABI-padding-free
/// stride (12 bytes for a `<3 x float>` column, never the 16-byte
/// `getTypeAllocSize`-rounded one `ResolvesOrdinaryNarrowVectorMatrix
/// ColumnsAtPaddedStrideNotTightStride`'s own padded-stride global uses
/// instead -- no `Input`/`Output` interface variable may ever carry an
/// `ArrayStride`/`MatrixStride` decoration at all, so there is no
/// genuine SPIR-V-spec-sanctioned ambiguity left for this shape the way
/// a `Buffer`-backed member still has). Before this fix,
/// `resolveRowComponent`'s stride-discovery heuristic still defaulted to
/// the padded stride for any access whose byte offset did not divide
/// *exactly* by either candidate (true for almost every nonzero in-row
/// component, since the per-row width here, 3, divides neither 12 nor 16
/// cleanly against an arbitrary residual) -- column 1's 2nd component
/// (byte offset 20) resolved to `Row 1, Component 1` instead of `Row 1,
/// Component 2`, and column 2's 2nd component (byte offset 28) resolved
/// to the flatly wrong `Row 1, Component 3` -- one past `ComponentCount
/// == 3`'s own last valid lane, `feme-graphics-validate-stage`'s own
/// "component 3 is out of range for element 0"
/// `vkCreateGraphicsPipelines`-time rejection every `mat3`/similarly
/// narrow matrix vertex-input attribute hit (217 `dEQP-VK.pipeline.
/// pipeline_library.vertex_input.*` cases, a fresh full-sweep cluster).
/// Fixed by (1) generalizing `resolveRowComponent`'s stride-validity
/// check so a `UseTightArrayStride`-signalled candidate need only land
/// an in-range row, not divide the whole byte offset exactly, and (2)
/// forcing that signal on for every ordinary (`IDs.size() == 1`)
/// `Input`-direction global in `resolveOffsetWithinElement`.
///
/// (Roadmap L419(j)) (2) above was later narrowed: forcing the tight
/// stride for *every* `Input`-direction global, not just a genuine
/// matrix, mis-resolved an ordinary `vec3 var[N]` array-of-narrow-
/// vectors `Input` varying the same way (both erase to the identical
/// `[N x <3 x float>]` LLVM shape, with the array case's own GEPs
/// empirically folding against *either* stride depending on
/// `DataLayout` timing -- see this function's own L272 comment,
/// predating this fix). `resolveOffsetWithinElement` now only forces
/// the tight stride when the global's `!feme.spirv.NarrowMatrix`
/// metadata (attached by `feme::spirv::attachStageIONarrowMatrix` at
/// `spirv` -> `llvm` dialect conversion time, before SPIR-V's own
/// matrix-vs-array distinction is erased) says it is a genuine SPIR-V
/// matrix -- which is why this test's own IR below now carries that
/// metadata explicitly, matching what the real conversion attaches for
/// an actual `spirv.matrix`-typed `Input` variable.
TEST(CanonicalizeStageTest,
    ResolvesScalarComponentsOfOrdinaryNarrowVectorMatrixColumnsAtTightStride) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @in_mat3 = external addrspace(7) constant [3 x <3 x float>], !spirv.Decorations !0, !feme.spirv.NarrowMatrix !2
    define void @main() #0 {
      %c0r0 = load float, ptr addrspace(7) @in_mat3
      %c0r1 = load float, ptr addrspace(7) getelementptr inbounds nuw (i8, ptr addrspace(7) @in_mat3, i64 4)
      %c0r2 = load float, ptr addrspace(7) getelementptr inbounds nuw (i8, ptr addrspace(7) @in_mat3, i64 8)
      %c1r0 = load float, ptr addrspace(7) getelementptr inbounds nuw (i8, ptr addrspace(7) @in_mat3, i64 12)
      %c1r1 = load float, ptr addrspace(7) getelementptr inbounds nuw (i8, ptr addrspace(7) @in_mat3, i64 16)
      %c1r2 = load float, ptr addrspace(7) getelementptr inbounds nuw (i8, ptr addrspace(7) @in_mat3, i64 20)
      %c2r0 = load float, ptr addrspace(7) getelementptr inbounds nuw (i8, ptr addrspace(7) @in_mat3, i64 24)
      %c2r1 = load float, ptr addrspace(7) getelementptr inbounds nuw (i8, ptr addrspace(7) @in_mat3, i64 28)
      %c2r2 = load float, ptr addrspace(7) getelementptr inbounds nuw (i8, ptr addrspace(7) @in_mat3, i64 32)
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
    !2 = !{}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);

  const SignatureElement &Elt = Sig->Elements[0];
  EXPECT_EQ(Elt.RowCount, 3u);
  EXPECT_EQ(Elt.ComponentCount, 3u);
  EXPECT_FALSE(Elt.XfbBuffer.has_value());

  // Every one of the 9 scalar loads must resolve to its own distinct
  // (Row, Component) pair, matching exactly which column/lane its own
  // byte offset addresses -- (0,0) (0,1) (0,2) (1,0) (1,1) (1,2) (2,0)
  // (2,1) (2,2) -- not the wrong, collision-prone pairs (including a
  // flatly out-of-range `Component == 3`) the padded-stride-defaulting
  // heuristic produced before this fix.
  std::set<std::pair<uint64_t, uint64_t>> SeenPairs;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::InputLoad)
      continue;
    std::optional<uint64_t> Row = getStageOpConstantOperand(*CI, 1);
    std::optional<uint64_t> Component = getStageOpConstantOperand(*CI, 2);
    ASSERT_TRUE(Row.has_value());
    ASSERT_TRUE(Component.has_value());
    SeenPairs.insert({*Row, *Component});
  }
  EXPECT_EQ(SeenPairs,
           (std::set<std::pair<uint64_t, uint64_t>>{
               {0, 0}, {0, 1}, {0, 2}, {1, 0}, {1, 1}, {1, 2}, {2, 0}, {2, 1},
               {2, 2}}));
}

/// (Roadmap L419(j)) The companion, previously-regressed case the comment
/// above's own narrowing fixes: an *ordinary* `vec3 var[3]` array-of-
/// narrow-vectors `Input` varying (not a genuine SPIR-V matrix -- no
/// `!feme.spirv.NarrowMatrix` metadata here, unlike
/// `ResolvesScalarComponentsOfOrdinaryNarrowVectorMatrixColumnsAtTightStride`'s
/// own global above), whose GEPs happen to fold against the *padded*
/// (16-byte) stride, reading only each row's own component 0 (e.g. a
/// fragment shader's `in vec3 color_in[3]`, each row's `.x` lane read
/// into a separate scalar `Output`). Before this fix,
/// `resolveOffsetWithinElement`'s blanket `!IsOutput`-keyed
/// `UseTightArrayStride` override (forcing the tight, 12-byte stride for
/// *every* `Input`-direction global, genuine matrix or not) misread row
/// 1's byte offset 16 as `(Row=1, Component=1)` and row 2's byte offset
/// 32 as `(Row=2, Component=2)` -- a 36-case `dEQP-VK.pipeline.
/// monolithic.output_location.array.*` CTS regression (the complementary
/// "wrong lane" symptom CTS's own test-vertex-color data is specifically
/// shaped to catch) that went unnoticed because the original (`L404`)
/// fix's own verification scope only covered genuine-matrix `vertex_input.
/// *` cases, never this array-of-vectors shape. With `IsNarrowMatrix`
/// correctly absent here, `resolveRowComponent`'s own self-discovery
/// (its exact-division test, not `UseTightArrayStride`'s aggressive
/// fallback) now picks the 16-byte stride match unambiguously for every
/// row, each landing at that row's own component 0.
TEST(CanonicalizeStageTest,
    ResolvesComponentZeroOfOrdinaryNarrowVectorArrayRowsAtPaddedStride) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @in_colors = external addrspace(7) constant [3 x <3 x float>], !spirv.Decorations !0
    define void @main() #0 {
      %r0 = load float, ptr addrspace(7) @in_colors
      %r1 = load float, ptr addrspace(7) getelementptr inbounds nuw (i8, ptr addrspace(7) @in_colors, i64 16)
      %r2 = load float, ptr addrspace(7) getelementptr inbounds nuw (i8, ptr addrspace(7) @in_colors, i64 32)
      ret void
    }
    attributes #0 = { "feme.shader.stage"="fragment" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);

  const SignatureElement &Elt = Sig->Elements[0];
  EXPECT_EQ(Elt.RowCount, 3u);
  EXPECT_EQ(Elt.ComponentCount, 3u);

  std::set<std::pair<uint64_t, uint64_t>> SeenPairs;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::InputLoad)
      continue;
    std::optional<uint64_t> Row = getStageOpConstantOperand(*CI, 1);
    std::optional<uint64_t> Component = getStageOpConstantOperand(*CI, 2);
    ASSERT_TRUE(Row.has_value());
    ASSERT_TRUE(Component.has_value());
    SeenPairs.insert({*Row, *Component});
  }
  EXPECT_EQ(SeenPairs, (std::set<std::pair<uint64_t, uint64_t>>{
                           {0, 0}, {1, 0}, {2, 0}}));
}

/// H101k/H101l's own "leading `[N x i8]` pad" shape
/// (`layOutStructIfOffsetsMatch`, SPIRVToLLVMPatterns.cpp) with this
/// milestone's own array-of-instances one: each instance is a 36-byte
/// `{ [32 x i8], i32 }`, only the last 4 of which are the real member.
/// `OffsetStructLeadingPadAccessChainPattern`'s own H101n extension
/// correctly addresses each instance's real member at byte offsets 32,
/// 68, 104 (`k * 36 + 32`) within the whole array -- but
/// `resolveOffsetWithinElement` is only ever handed
/// `getEffectiveStageIOValueType`'s own pad-*stripped* `[3 x i32]` type,
/// whose own per-row size is 4, not 36: before this row's own fix, its
/// `resolveRowComponent` divided the real (still-padded) byte offset
/// directly by that packed 4-byte `RowSize`, resolving instances 1 and 2
/// to `Row`s 17 and 26 respectively -- far outside `RowCount == 3`,
/// corrupting host memory beyond `StageStorage.cpp`'s own allocated
/// bounds for this element (the out-of-bounds `buildStageStorage` write
/// this milestone's own valgrind triage found, and the resulting
/// `nested_structs_instance_arrays.45` heap-corruption crash on the very
/// next test case's own allocation). Fixed by remapping the real,
/// still-padded byte offset past the pad (`remapByteOffsetPastLeadingPad`)
/// before resolving it against the pad-stripped type.
TEST(CanonicalizeStageTest,
    MapsArrayOfBlockInstancesWithLeadingPadScalarMemberToDistinctRows) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @blockC = external addrspace(8) global [3 x { [32 x i8], i32 }], !spirv.Decorations !4, !feme.spirv.MemberDecorations !8
    define void @main() #0 {
      store i32 1, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @blockC, i64 32)
      store i32 2, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @blockC, i64 68)
      store i32 3, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @blockC, i64 104)
      ret void
    }
    attributes #0 = { "feme.shader.stage"="geometry" }
    !1 = !{i32 30, i32 0}
    !2 = !{i32 36, i32 0}
    !3 = !{i32 37, i32 36}
    !4 = !{!1, !2, !3}
    !5 = !{i32 35, i32 32}
    !6 = !{!5}
    !7 = !{i32 0, !6}
    !8 = !{!7}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);

  const SignatureElement &Elt = Sig->Elements[0];
  EXPECT_EQ(Elt.RowCount, 3u);

  // Each instance's own store must resolve to its own distinct, in-range
  // `Row` (0, 1, 2) -- not 0, 17, 26, the wildly out-of-range rows the
  // still-padded byte offset produced before this fix.
  std::set<uint64_t> SeenRows;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    std::optional<uint64_t> Row = getStageOpConstantOperand(*CI, 1);
    ASSERT_TRUE(Row.has_value());
    SeenRows.insert(*Row);
  }
  EXPECT_EQ(SeenRows, (std::set<uint64_t>{0, 1, 2}));
}

/// (Roadmap H101m) A *genuinely multi-real-member*, non-`BuiltIn`
/// interface block (`TakeBlockPath`'s own shape) whose first declared
/// member's own offset is nonzero -- e.g. `layout(location = 4, xfb_buffer
/// = 0, xfb_offset = 28) out BlockC { uvec3 c; uint d; } blockC;`, found
/// in a real `dEQP-VK.transform_feedback.fuzz.random_vertex.
/// basic_instance_arrays.11` vertex shader -- needs the very same leading
/// `[N x i8]` pad (`layOutStructIfOffsetsMatch`, SPIRVToLLVMPatterns.cpp)
/// as the single-real-member case, but `TakeBlockPath`'s own per-member
/// loop (`addElements`) previously walked every *LLVM* struct field
/// (padding included) as if it were its own same-numbered real,
/// SPIR-V-declared member: the pad itself became a spurious element (an
/// 8-bit-scalar byte array `StageStorage.cpp` rejects outright,
/// `"stage element N has a 8-bit scalar; only 32-bit elements are
/// implemented yet"`), while every real member's own decorations were
/// read one index off from its own real LLVM type.
/// `resolveOffsetWithinElement`'s own struct-member walk had the mirror-
/// image bug: `IDs` (built without a pad entry, once the loop above is
/// fixed) no longer lines up 1:1 with `SL->getElementContainingOffset`'s
/// own LLVM-field-indexed `Member` either. Both are fixed by detecting
/// `ST->getNumElements() == <real member count> + 1` and shifting the
/// pad's own `+1` back out wherever a real member index is used to
/// index something keyed by the *real*, pad-free member count.
TEST(CanonicalizeStageTest,
    MapsMultiMemberInterfaceBlockWithLeadingPadToDistinctMembers) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    %feme.tight_vector = type { [3 x i32] }
    @blockC = external addrspace(8) global { [28 x i8], %feme.tight_vector, i32 }, !spirv.Decorations !4, !feme.spirv.MemberDecorations !11
    define void @main() #0 {
      store <3 x i32> <i32 1, i32 2, i32 3>, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @blockC, i64 28)
      store i32 4, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @blockC, i64 40)
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !1 = !{i32 30, i32 4}
    !2 = !{i32 36, i32 0}
    !3 = !{i32 37, i32 44}
    !4 = !{!1, !2, !3}
    !5 = !{i32 35, i32 28}
    !6 = !{!5}
    !7 = !{i32 0, !6}
    !8 = !{i32 35, i32 40}
    !9 = !{!8}
    !10 = !{i32 1, !9}
    !11 = !{!7, !10}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 2u);

  // Member 0 (`uvec3 c`) must map to its own real 3-component vector
  // element, not the leading pad's own 8-bit-scalar byte array.
  const SignatureElement &C = Sig->Elements[0];
  EXPECT_EQ(C.ComponentCount, 3u);
  EXPECT_EQ(C.XfbOffset, 28u);

  // Member 1 (`uint d`) must map to its own real scalar element at its
  // own real offset, not the pad-shifted-by-one-index wrong member.
  const SignatureElement &D = Sig->Elements[1];
  EXPECT_EQ(D.ComponentCount, 1u);
  EXPECT_EQ(D.XfbOffset, 40u);

  // No raw store on `@blockC` (bare or via `getelementptr`) survives --
  // every store is rewritten to one of the two real elements' own
  // `feme.stage.output.store` (member 0's own `<3 x i32>` store
  // decomposes into 3 per-row scalar stores against its own
  // `%feme.tight_vector` member type, mirroring H101i/j's own
  // established "tight vector" per-row store shape; member 1's own
  // `i32` store stays whole). Every resolved `ElementID` must be 0 or
  // 1 -- never the leading pad's own would-be index 0 shifted in front
  // of the real members, and never an out-of-range index past 1.
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<StoreInst>(&I));

  SmallVector<uint64_t> ElementIDs;
  for (Instruction &I : instructions(F))
    if (auto *CI = dyn_cast<CallInst>(&I)) {
      StageOpKind Kind;
      if (!isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
        continue;
      ElementIDs.push_back(
          cast<ConstantInt>(CI->getArgOperand(0))->getZExtValue());
    }
  // 3 rows for member 0's own vector store, plus 1 whole-value store for
  // member 1.
  ASSERT_EQ(ElementIDs.size(), 4u);
  for (uint64_t ID : ElementIDs)
    EXPECT_LE(ID, 1u);
  EXPECT_EQ(llvm::count(ElementIDs, 0u), 3u);
  EXPECT_EQ(llvm::count(ElementIDs, 1u), 1u);
}

/// (Roadmap L105) A *genuinely multi-real-member*, non-`BuiltIn` interface
/// block whose members have no non-zero `Offset`/`xfb_offset` decoration
/// at all (plain `layout(location = ...) out Block { float dummy; vec4 v;
/// } blk;`), but whose own natural-alignment gap still needs a synthetic
/// `[N x i8]` pad -- here an *interior* one, between `dummy` (a 4-byte
/// `float`) and `v` (a 16-byte-aligned `vec4`), rather than the leading
/// pad `MapsMultiMemberInterfaceBlockWithLeadingPadToDistinctMembers`
/// above already covers. Found via `dEQP-VK.pipeline.pipeline_library.
/// interface_matching.decoration_mismatch.*member_of_block*` (the entire
/// 72-case subgroup failed before this fix): `addElements`' own
/// `TakeBlockPath` loop and `resolveOffsetWithinElement`'s own struct-
/// member walk both previously only recognized a pad at LLVM field 0
/// (`HasLeadingPad`), silently treating this pad (LLVM field 1) as if it
/// were `v` itself -- corrupting `ElementIDs[GV]`'s own construction
/// order and, depending on the exact shape, either an
/// `ArrayRef::slice`-out-of-bounds assertion crash or a
/// "component ... out of range" validation error. Fixed by detecting a
/// pad by shape (`isStageIOPadField`, any `[N x i8]` field) at *every*
/// physical position, not just field 0.
TEST(CanonicalizeStageTest,
    MapsMultiMemberInterfaceBlockWithInteriorPadToDistinctMembers) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @blockD = external addrspace(8) global { float, [12 x i8], <4 x float> }, !spirv.Decorations !4, !feme.spirv.MemberDecorations !11
    define void @main() #0 {
      store float 1.0, ptr addrspace(8) @blockD
      store <4 x float> <float 2.0, float 3.0, float 4.0, float 5.0>, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @blockD, i64 16)
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !1 = !{i32 30, i32 4}
    !2 = !{i32 36, i32 0}
    !3 = !{i32 37, i32 44}
    !4 = !{!1, !2, !3}
    !5 = !{i32 35, i32 0}
    !6 = !{!5}
    !7 = !{i32 0, !6}
    !8 = !{i32 35, i32 16}
    !9 = !{!8}
    !10 = !{i32 1, !9}
    !11 = !{!7, !10}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 2u);

  // Member 0 (`float dummy`) must map to its own real scalar element,
  // never the interior pad that physically follows it.
  const SignatureElement &Dummy = Sig->Elements[0];
  EXPECT_EQ(Dummy.ComponentCount, 1u);
  EXPECT_EQ(Dummy.XfbOffset, 0u);

  // Member 1 (`vec4 v`) must map to its own real 4-component vector
  // element at its own real offset, never the pad itself (which
  // `StageStorage.cpp` would otherwise reject as an unsupported 8-bit
  // scalar element).
  const SignatureElement &V = Sig->Elements[1];
  EXPECT_EQ(V.ComponentCount, 4u);
  EXPECT_EQ(V.XfbOffset, 16u);

  // No raw store on `@blockD` (bare or via `getelementptr`) survives --
  // every store is rewritten to one of the two real elements' own
  // `feme.stage.output.store` (member 0's own scalar store stays whole;
  // member 1's own `<4 x float>` store decomposes into 4 per-row scalar
  // stores), and every resolved `ElementID` is 0 or 1 -- never a third,
  // spurious element for the pad itself.
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<StoreInst>(&I));

  SmallVector<uint64_t> ElementIDs;
  for (Instruction &I : instructions(F))
    if (auto *CI = dyn_cast<CallInst>(&I)) {
      StageOpKind Kind;
      if (!isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
        continue;
      ElementIDs.push_back(
          cast<ConstantInt>(CI->getArgOperand(0))->getZExtValue());
    }
  ASSERT_EQ(ElementIDs.size(), 5u);
  for (uint64_t ID : ElementIDs)
    EXPECT_LE(ID, 1u);
  EXPECT_EQ(llvm::count(ElementIDs, 0u), 1u);
  EXPECT_EQ(llvm::count(ElementIDs, 1u), 4u);
}

/// (Roadmap H2) `BuiltIn ViewIndex` (SPIR-V code 4440, `gl_ViewIndex`) maps
/// to `SignatureSystemValue::ViewIndex` -- the multiview render-pass
/// instance view a vertex/fragment invocation runs for, readable from
/// either stage (unlike `RenderTargetArrayIndex`/`gl_Layer`, a
/// vertex/geometry *output*).
TEST(CanonicalizeStageTest, MapsSPIRVViewIndexBuiltInToSystemValue) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_ViewIndex = external addrspace(7) constant i32, !spirv.Decorations !0
    @gl_Position = external addrspace(8) global <4 x float>, !spirv.Decorations !1
    define void @main() #0 {
      %vi = load i32, ptr addrspace(7) @gl_ViewIndex
      %f = sitofp i32 %vi to float
      %v = insertelement <4 x float> poison, float %f, i32 0
      store <4 x float> %v, ptr addrspace(8) @gl_Position
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !0 = !{!2}
    !1 = !{!3}
    !2 = !{i32 11, i32 4440}
    !3 = !{i32 11, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 2u);

  const SignatureElement &ViewIndex = Sig->Elements[0];
  EXPECT_EQ(ViewIndex.Direction, SignatureDirection::Input);
  EXPECT_EQ(ViewIndex.SystemValue, SignatureSystemValue::ViewIndex);
  EXPECT_FALSE(ViewIndex.Location.has_value());
}

/// (Roadmap H7e) `BuiltIn PointSize` (SPIR-V code 1, `gl_PointSize`) maps
/// to `SignatureSystemValue::PointSize` -- the last pre-rasterization
/// stage's own vertex output the executor's point-topology quad expansion
/// reads to derive a point primitive's screen-space size (`largePoints`).
TEST(CanonicalizeStageTest, MapsSPIRVPointSizeBuiltInToSystemValue) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_PointSize = external addrspace(8) global float, !spirv.Decorations !0
    @gl_Position = external addrspace(8) global <4 x float>, !spirv.Decorations !1
    define void @main() #0 {
      store float 4.0, ptr addrspace(8) @gl_PointSize
      store <4 x float> zeroinitializer, ptr addrspace(8) @gl_Position
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !0 = !{!2}
    !1 = !{!3}
    !2 = !{i32 11, i32 1}
    !3 = !{i32 11, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 2u);

  const SignatureElement &PointSize = Sig->Elements[0];
  EXPECT_EQ(PointSize.Direction, SignatureDirection::Output);
  EXPECT_EQ(PointSize.SystemValue, SignatureSystemValue::PointSize);
  EXPECT_FALSE(PointSize.Location.has_value());
}

/// (Roadmap L372) A `BuiltIn`-decorated interface-block member can still
/// be genuinely transform-feedback-captured: `layout(xfb_buffer=0,
/// xfb_offset=0) out gl_PerVertex { float gl_PointSize; };` (`dEQP-VK.
/// transform_feedback.*.xfb_pointsize_*`) decorates the whole block
/// variable with `XfbBuffer`/`XfbStride` and its sole member with
/// `BuiltIn PointSize` plus its own (zero) `Offset` -- the exact shape
/// `FEME_DEBUG_DUMP_SPIRV_MLIR` shows glslang emits for this test family.
/// `addElements`'s per-member decomposition loop must still thread
/// `XfbBuffer`/`XfbOffset`/`XfbStride` down to this member even though it
/// is `BuiltIn`-decorated (unlike `Location`, which must stay unsynthesized
/// for a `BuiltIn` member to avoid colliding with a real user-defined
/// variable's own `Location` 0) -- before this fix, every one of
/// `SignatureElement::XfbBuffer`/`XfbOffset`/`XfbStride` was silently left
/// unset for a captured `BuiltIn` member, so `Executor.cpp`'s capture loop
/// (keyed on `XfbBuffer.has_value()`) skipped it outright and the capture
/// buffer kept its original, uninitialized contents.
TEST(CanonicalizeStageTest, ThreadsXfbCaptureDecorationsThroughBuiltInBlockMember) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_PerVertex = external addrspace(8) global { float }, !spirv.Decorations !0, !feme.spirv.MemberDecorations !10
    define void @main() #0 {
      store float 4.0, ptr addrspace(8) @gl_PerVertex
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !0 = !{!1, !2}
    !1 = !{i32 36, i32 0}
    !2 = !{i32 37, i32 4}
    !10 = !{!11}
    !11 = !{i32 0, !12}
    !12 = !{!13, !14}
    !13 = !{i32 11, i32 1}
    !14 = !{i32 35, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);

  const SignatureElement &PointSize = Sig->Elements[0];
  EXPECT_EQ(PointSize.Direction, SignatureDirection::Output);
  EXPECT_EQ(PointSize.SystemValue, SignatureSystemValue::PointSize);
  // No real `Location` should be fabricated for a `BuiltIn` member.
  EXPECT_FALSE(PointSize.Location.has_value());
  ASSERT_TRUE(PointSize.XfbBuffer.has_value());
  EXPECT_EQ(*PointSize.XfbBuffer, 0u);
  EXPECT_EQ(PointSize.XfbOffset, 0u);
  EXPECT_EQ(PointSize.XfbStride, 4u);
}

/// (Roadmap L419(b)) The mirror image of
/// `ThreadsXfbCaptureDecorationsThroughBuiltInBlockMember` above: glslang
/// also stamps a `gl_PerVertex` variable with whole-variable `XfbBuffer`/
/// `XfbStride` decorations whenever *any* other output in the same entry
/// point is genuinely XFB-captured, even when `gl_PerVertex`'s own members
/// (`gl_Position`/`gl_PointSize`/`gl_ClipDistance`/`gl_CullDistance`) are
/// never themselves captured and carry no per-member `Offset`/`XfbOffset`
/// decoration at all -- the exact shape `dEQP-VK.transform_feedback.
/// simple.basic_*`'s own vertex-shader-only shader takes (confirmed by
/// `--deqp-log-decompiled-spirv=enable`: `OpDecorate %gl_PerVertex
/// XfbBuffer 0` / `OpDecorate %gl_PerVertex XfbStride 4`, but no
/// `OpMemberDecorate %gl_PerVertex_t <i> Offset <n>` for any of its four
/// members). Before this fix, `addElements`'s per-member decomposition
/// loop inherited the whole variable's `XfbBuffer`/`XfbStride` onto every
/// member regardless of whether that member had its own `Offset`,
/// synthesizing `XfbOffset=0` for all four via `.value_or(0)` -- so every
/// one of `gl_Position`/`gl_PointSize`/`gl_ClipDistance`/`gl_CullDistance`
/// was (wrongly) captured at `(XfbBuffer=0, XfbOffset=0)`, the exact same
/// slot as the real captured `idx_out` output, and `Executor.cpp`'s
/// `captureTransformFeedback` -- processing elements in `ElementID`
/// order -- let these later, spurious all-zero writes clobber `idx_out`'s
/// own already-correct per-vertex capture.
TEST(CanonicalizeStageTest,
    DoesNotCaptureBuiltInBlockMembersWithNoOwnXfbOffset) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_PerVertex = external addrspace(8) global { <4 x float>, float, [1 x float], [1 x float] }, !spirv.Decorations !0, !feme.spirv.MemberDecorations !10
    define void @main() #0 {
      store <4 x float> zeroinitializer, ptr addrspace(8) @gl_PerVertex
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !0 = !{!1, !2}
    !1 = !{i32 36, i32 0}
    !2 = !{i32 37, i32 4}
    !10 = !{!11, !12, !13, !14}
    !11 = !{i32 0, !15}
    !12 = !{i32 1, !16}
    !13 = !{i32 2, !17}
    !14 = !{i32 3, !18}
    !15 = !{!19}
    !19 = !{i32 11, i32 0}
    !16 = !{!20}
    !20 = !{i32 11, i32 1}
    !17 = !{!21}
    !21 = !{i32 11, i32 3}
    !18 = !{!22}
    !22 = !{i32 11, i32 4}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 4u);

  // None of `gl_PerVertex`'s own four members has its own `Offset`
  // decoration, so none of them is actually XFB-captured -- every one of
  // `SignatureElement::XfbBuffer` must stay unset (`std::nullopt`),
  // matching `verifySignature`'s own "absent `XfbBuffer` means nothing is
  // captured" convention, regardless of the whole variable's own
  // `XfbBuffer`/`XfbStride` decorations.
  for (const SignatureElement &Elt : Sig->Elements) {
    EXPECT_FALSE(Elt.XfbBuffer.has_value())
        << "SystemValue=" << static_cast<int>(Elt.SystemValue);
    EXPECT_FALSE(Elt.XfbOffset.has_value());
    EXPECT_EQ(Elt.XfbStride, 0u);
  }
}

/// (Roadmap L419(r)) SPIR-V's `Stream` decoration (24 of
/// `SPV_KHR_geometry_shader_passthrough`'s own geometry-streams family,
/// numeric code 29) is, like `XfbBuffer`/`XfbStride` above, a
/// *whole-variable* decoration -- `layout(stream=s) out gl_PerVertex
/// {...};` decorates the block-instance variable itself, never any one
/// of its individual members. glslang's real output for `dEQP-VK.
/// transform_feedback.*.streams_*` stamps `%gl_PerVertex` with `OpDecorate
/// %gl_PerVertex Stream 1` (confirmed via
/// `--deqp-log-decompiled-spirv=enable`) but never emits a matching
/// `OpMemberDecorate ... Stream <n>` for `gl_Position` itself. Before this
/// fix, the per-member decomposition loop had no `Stream` inheritance at
/// all (unlike the already-established `XfbBuffer`/`XfbStride` inheritance
/// immediately above), so every `BuiltIn` member silently defaulted to
/// `Elt.Stream = 0` via `addElement`'s own `D.Stream.value_or(0)`
/// regardless of the block's real declared stream -- `gl_Position` landed
/// in `Executor.cpp`'s `GSOutputElementsByStream[0]` bucket instead of the
/// real non-zero stream, so rasterization (selecting that same non-zero
/// stream) read a position-less bucket, producing CTS's whole-image
/// `(255, 0, 255, 0)` magenta/black mismatch.
TEST(CanonicalizeStageTest, InheritsStreamOntoBuiltInBlockMembersWithNoOwnStream) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_PerVertex = external addrspace(8) global { <4 x float>, float, [1 x float], [1 x float] }, !spirv.Decorations !0, !feme.spirv.MemberDecorations !10
    define void @main() #0 {
      store <4 x float> zeroinitializer, ptr addrspace(8) @gl_PerVertex
      ret void
    }
    attributes #0 = { "feme.shader.stage"="geometry" }
    !0 = !{!1}
    !1 = !{i32 29, i32 1}
    !10 = !{!11, !12, !13, !14}
    !11 = !{i32 0, !15}
    !12 = !{i32 1, !16}
    !13 = !{i32 2, !17}
    !14 = !{i32 3, !18}
    !15 = !{!19}
    !19 = !{i32 11, i32 0}
    !16 = !{!20}
    !20 = !{i32 11, i32 1}
    !17 = !{!21}
    !21 = !{i32 11, i32 3}
    !18 = !{!22}
    !22 = !{i32 11, i32 4}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 4u);

  // None of `gl_PerVertex`'s own four members has its own `Stream`
  // decoration, so each must inherit the whole variable's `Stream = 1`
  // rather than silently defaulting to stream 0.
  for (const SignatureElement &Elt : Sig->Elements) {
    EXPECT_EQ(Elt.Stream, 1u)
        << "SystemValue=" << static_cast<int>(Elt.SystemValue);
  }
}

/// (Roadmap L373) `addElements`'s per-member decomposition loop also
/// remaps a member's `PhysicalIndex` to whichever LLVM struct field its
/// own `Offset`/`XfbOffset` decoration says it actually occupies --
/// needed whenever a block's members are declared out of ascending-
/// physical-offset order, which glslang does for `dEQP-VK.
/// transform_feedback.*.xfb_clipdistance_*`'s own
/// `layout(xfb_buffer=0) out gl_PerVertex { float gl_PointSize;
/// float gl_ClipDistance[7]; };`: `gl_PointSize` is declared *first*
/// (SPIR-V member index 0, `Offset=28`) but is laid out *after* the
/// 7-row `gl_ClipDistance` array declared second (member index 1,
/// `Offset=0`), so the physical LLVM struct is `<{ [7 x float], float
/// }>` -- `ClipDistance` is physical field 0, `PointSize` is physical
/// field 1, the reverse of their declared order. Before this fix, this
/// remap was gated on `!MemberD.BuiltIn`, so neither member (both
/// `BuiltIn`-decorated) had its `PhysicalIndex` remapped at all and each
/// silently fell back to its (wrong) declared-order default --
/// resolving `PointSize`'s `SignatureElement` to the physical
/// `ClipDistance` field's value and vice versa, exactly the "received a
/// real but wrong captured value" symptom the CTS run actually showed
/// (unlike `L372`'s "received 0/garbage" symptom).
TEST(CanonicalizeStageTest,
     RemapsPhysicalIndexForOutOfOrderBuiltInBlockMembers) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_PerVertex = external addrspace(8) global <{ [7 x float], float }>, !spirv.Decorations !0, !feme.spirv.MemberDecorations !20
    define void @main() #0 {
      %p0 = getelementptr inbounds <{ [7 x float], float }>, ptr addrspace(8) @gl_PerVertex, i32 0, i32 1
      store float 1.0, ptr addrspace(8) %p0
      %p1 = getelementptr inbounds <{ [7 x float], float }>, ptr addrspace(8) @gl_PerVertex, i32 0, i32 0, i32 0
      store float 2.0, ptr addrspace(8) %p1
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !0 = !{!1, !2}
    !1 = !{i32 36, i32 0}
    !2 = !{i32 37, i32 32}
    !20 = !{!21, !23}
    !21 = !{i32 0, !22}
    !22 = !{!24, !25}
    !24 = !{i32 11, i32 1}
    !25 = !{i32 35, i32 28}
    !23 = !{i32 1, !26}
    !26 = !{!27, !28}
    !27 = !{i32 11, i32 3}
    !28 = !{i32 35, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 2u);

  const SignatureElement *PointSize = nullptr;
  const SignatureElement *ClipDistance = nullptr;
  for (const SignatureElement &E : Sig->Elements) {
    if (E.SystemValue == SignatureSystemValue::PointSize)
      PointSize = &E;
    else if (E.SystemValue == SignatureSystemValue::ClipDistance)
      ClipDistance = &E;
  }
  ASSERT_NE(PointSize, nullptr);
  ASSERT_NE(ClipDistance, nullptr);

  ASSERT_TRUE(PointSize->XfbBuffer.has_value());
  EXPECT_EQ(*PointSize->XfbBuffer, 0u);
  EXPECT_EQ(PointSize->XfbOffset, 28u);

  ASSERT_TRUE(ClipDistance->XfbBuffer.has_value());
  EXPECT_EQ(*ClipDistance->XfbBuffer, 0u);
  EXPECT_EQ(ClipDistance->XfbOffset, 0u);
  EXPECT_EQ(ClipDistance->RowCount, 7u);
}

/// (Roadmap H7h) `BuiltIn ClipDistance`/`CullDistance` (SPIR-V codes 3/4,
/// `gl_ClipDistance`/`gl_CullDistance`) map to
/// `SignatureSystemValue::ClipDistance`/`CullDistance` -- each a real,
/// array-shaped (`RowCount` many planes) vertex-stage output
/// `Executor.cpp`'s clip/cull consumers read.
TEST(CanonicalizeStageTest, MapsSPIRVClipCullDistanceBuiltInsToSystemValues) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_ClipDistance = external addrspace(8) global [3 x float], !spirv.Decorations !0
    @gl_CullDistance = external addrspace(8) global [2 x float], !spirv.Decorations !1
    define void @main() #0 {
      store [3 x float] zeroinitializer, ptr addrspace(8) @gl_ClipDistance
      store [2 x float] zeroinitializer, ptr addrspace(8) @gl_CullDistance
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !0 = !{!2}
    !1 = !{!3}
    !2 = !{i32 11, i32 3}
    !3 = !{i32 11, i32 4}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 2u);

  const SignatureElement &ClipDistance = Sig->Elements[0];
  EXPECT_EQ(ClipDistance.Direction, SignatureDirection::Output);
  EXPECT_EQ(ClipDistance.SystemValue, SignatureSystemValue::ClipDistance);
  EXPECT_EQ(ClipDistance.RowCount, 3u);
  EXPECT_EQ(ClipDistance.ComponentType, SignatureComponentType::Float);

  const SignatureElement &CullDistance = Sig->Elements[1];
  EXPECT_EQ(CullDistance.Direction, SignatureDirection::Output);
  EXPECT_EQ(CullDistance.SystemValue, SignatureSystemValue::CullDistance);
  EXPECT_EQ(CullDistance.RowCount, 2u);
  EXPECT_EQ(CullDistance.ComponentType, SignatureComponentType::Float);
}

/// (Roadmap H2a) glslang emits `gl_Position`/`gl_PointSize`/
/// `gl_ClipDistance`/`gl_CullDistance` as members of an implicit
/// `gl_PerVertex` interface *block* (a struct-typed `Output` variable)
/// rather than as their own standalone globals -- unlike
/// `MapsSPIRVBuiltInsToSystemValues`'s idealized `@gl_Position` above, which
/// (incorrectly, per this finding) modeled it as one. A struct-typed
/// stage-IO global carrying *no* decoration metadata at all -- neither a
/// whole-variable `!spirv.Decorations` nor (roadmap H2c) a per-member
/// `feme.spirv.MemberDecorations` -- is still not a recognized stage-IO
/// global (`isSPIRVStageIOGlobal` requires one or the other), so its store
/// is left untouched; see `RecognizesMemberDecoratedInterfaceBlockAsStageIO`
/// below for the real `gl_PerVertex` shape H2c's own SPIR-V import
/// actually produces (per-member decorations present), which H2d now does
/// decompose.
TEST(CanonicalizeStageTest,
     DoesNotRecognizeUndecoratedInterfaceBlockAsStageIO) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_PerVertex = external addrspace(8) global { <4 x float>, float, [1 x float], [1 x float] }
    define void @main() #0 {
      %pos = load <4 x float>, ptr addrspace(7) @in_pos
      store <4 x float> %pos, ptr addrspace(8) @gl_PerVertex
      ret void
    }
    @in_pos = external addrspace(7) constant <4 x float>, !spirv.Decorations !0
    attributes #0 = { "feme.shader.stage"="vertex" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  // `in_pos` is still legalized (a plain, whole-variable-decorated `Input`),
  // so *something* changes -- but the `gl_PerVertex` store itself must not.
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  bool SawRawGlPerVertexStore = false;
  for (Instruction &I : instructions(F))
    if (auto *SI = dyn_cast<StoreInst>(&I))
      if (auto *GV = dyn_cast<GlobalVariable>(SI->getPointerOperand()))
        if (GV->getName() == "gl_PerVertex")
          SawRawGlPerVertexStore = true;
  EXPECT_TRUE(SawRawGlPerVertexStore);
}

/// (Roadmap H2d) The real shape H2c's own SPIR-V import produces for
/// `gl_PerVertex`: a struct-typed `Output` global carrying no
/// whole-variable `!spirv.Decorations` but a per-member
/// `feme.spirv.MemberDecorations` one (see StageIODecorations.cpp),
/// decoding member 0 as `BuiltIn Position` (11, 0), member 1 as `BuiltIn
/// PointSize` (11, 1), member 2 as `BuiltIn ClipDistance` (11, 3) and
/// member 3 as `BuiltIn CullDistance` (11, 4) -- the same four `OpMember
/// Decorate`s glslang always emits. `isSPIRVStageIOGlobal` now recognizes
/// this shape, and `canonicalizeSPIRVStage` decomposes it into one
/// `SignatureElement` per member (closing the gap
/// `DoesNotRecognizeUndecoratedInterfaceBlockAsStageIO` used to document
/// as `DoesNotRecognizeMemberDecoratedInterfaceBlockAsStageIO`, before this
/// fixture was corrected to carry the metadata H2c's own writer actually
/// attaches).
TEST(CanonicalizeStageTest, RecognizesMemberDecoratedInterfaceBlockAsStageIO) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_PerVertex = external addrspace(8) global { <4 x float>, float, [1 x float], [1 x float] }, !feme.spirv.MemberDecorations !10
    @in_pos = external addrspace(7) constant <4 x float>, !spirv.Decorations !0
    define void @main() #0 {
      %pos = load <4 x float>, ptr addrspace(7) @in_pos
      %agg0 = insertvalue { <4 x float>, float, [1 x float], [1 x float] } poison, <4 x float> %pos, 0
      %agg1 = insertvalue { <4 x float>, float, [1 x float], [1 x float] } %agg0, float 1.000000e+00, 1
      store { <4 x float>, float, [1 x float], [1 x float] } %agg1, ptr addrspace(8) @gl_PerVertex
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
    !10 = !{!11, !12, !13, !14}
    !11 = !{i32 0, !15}
    !12 = !{i32 1, !16}
    !13 = !{i32 2, !17}
    !14 = !{i32 3, !18}
    !15 = !{!19}
    !19 = !{i32 11, i32 0}
    !16 = !{!20}
    !20 = !{i32 11, i32 1}
    !17 = !{!21}
    !21 = !{i32 11, i32 3}
    !18 = !{!22}
    !22 = !{i32 11, i32 4}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  // The raw struct store on `gl_PerVertex` must be gone.
  for (Instruction &I : instructions(F))
    if (auto *SI = dyn_cast<StoreInst>(&I))
      if (auto *GV = dyn_cast<GlobalVariable>(SI->getPointerOperand()))
        EXPECT_NE(GV->getName(), "gl_PerVertex");

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  // `in_pos` (1) + one element per `gl_PerVertex` member (4).
  ASSERT_EQ(Sig->Elements.size(), 5u);

  const SignatureElement &Position = Sig->Elements[1];
  EXPECT_EQ(Position.Direction, SignatureDirection::Output);
  EXPECT_EQ(Position.SystemValue, SignatureSystemValue::Position);
  EXPECT_EQ(Position.ComponentCount, 4u);

  // (Roadmap H7e) `PointSize` (member 1) maps to
  // `SignatureSystemValue::PointSize`. (Roadmap H7h) `ClipDistance`/
  // `CullDistance` (members 2/3) now map to their own system values too,
  // each a real `Executor.cpp` clip-plane/cull-plane consumer
  // (`shaderClipDistance`/`shaderCullDistance`, `PhysicalDeviceInfo.cpp`,
  // are now `VK_TRUE`).
  EXPECT_EQ(Sig->Elements[2].SystemValue, SignatureSystemValue::PointSize);
  EXPECT_EQ(Sig->Elements[3].SystemValue, SignatureSystemValue::ClipDistance);
  EXPECT_EQ(Sig->Elements[4].SystemValue, SignatureSystemValue::CullDistance);

  unsigned StoreCount = 0;
  for (Instruction &I : instructions(F))
    if (auto *CI = dyn_cast<CallInst>(&I)) {
      StageOpKind Kind;
      if (isStageOpCall(*CI, &Kind) && Kind == StageOpKind::OutputStore)
        ++StoreCount;
    }
  // Position (a 4-component vector) decomposes into 4 stores; PointSize
  // (a scalar) and ClipDistance/CullDistance (each a 1-element array) into
  // 1 each -- see `loadStageIOValue`/`storeStageIOValue`'s own row/
  // component recursion.
  EXPECT_EQ(StoreCount, 7u);
}

/// (Roadmap H2d) The shape a real `dEQP-VK.multiview` vertex shader's
/// `gl_PerVertex` access actually takes, confirmed by inspecting the IR
/// `canonicalizeSPIRVStage` receives for a real `deqp-vk` shader (not the
/// whole-struct aggregate `RecognizesMemberDecoratedInterfaceBlockAsStageIO`
/// above exercises, which never occurs in practice): each member -- and
/// even each individual component of `gl_Position` -- is addressed by its
/// own scalar load/store, either a bare `@gl_PerVertex` global (member 0,
/// component 0 -- SPIR-V's own offset-0 access, which LLVM's constant-
/// `getelementptr` folding erases entirely) or a `getelementptr (i8, ptr
/// @gl_PerVertex, i64 ByteOffset)` `ConstantExpr` (every other member/
/// component -- LLVM's own canonical byte-offset form, not the struct-
/// member-indexed shape `getelementptr StructTy, ptr @block, i32 0, i32 M`
/// might suggest). `resolveStageIOAccess`/`getStageIOBaseAndOffset` resolve
/// each of these back to its own `ElementID` and `(Row, Component)` pair
/// via the block's own `StructLayout` (`{<4 x float>, float, [1 x float],
/// [1 x float]}`: `Position` at byte 0, `PointSize` at 16, `ClipDistance`
/// at 20, `CullDistance` at 24).
TEST(CanonicalizeStageTest, RecognizesInterfaceBlockPerMemberByteOffsetAccess) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_PerVertex = external addrspace(8) global { <4 x float>, float, [1 x float], [1 x float] }, !feme.spirv.MemberDecorations !10
    define void @main() #0 {
      ; gl_Position.x = 1.0 (member 0, component 0 -- the offset-0 access
      ; that folds down to a bare global).
      store float 1.000000e+00, ptr addrspace(8) @gl_PerVertex
      ; gl_Position.y = 2.0 (member 0, component 1 -- byte offset 4).
      store float 2.000000e+00, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @gl_PerVertex, i64 4)
      ; gl_PointSize = 3.0 (member 1, whole value -- byte offset 16).
      store float 3.000000e+00, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @gl_PerVertex, i64 16)
      ; gl_ClipDistance[0] = 4.0 (member 2, row 0 -- byte offset 20).
      store float 4.000000e+00, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @gl_PerVertex, i64 20)
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !10 = !{!11, !12, !13, !14}
    !11 = !{i32 0, !15}
    !12 = !{i32 1, !16}
    !13 = !{i32 2, !17}
    !14 = !{i32 3, !18}
    !15 = !{!19}
    !19 = !{i32 11, i32 0}
    !16 = !{!20}
    !20 = !{i32 11, i32 1}
    !17 = !{!21}
    !21 = !{i32 11, i32 3}
    !18 = !{!22}
    !22 = !{i32 11, i32 4}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  // No raw store on `gl_PerVertex` (bare or via `getelementptr`) survives.
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<StoreInst>(&I));

  struct Store {
    uint64_t ElementID, Row, Component;
  };
  SmallVector<Store> Stores;
  for (Instruction &I : instructions(F))
    if (auto *CI = dyn_cast<CallInst>(&I)) {
      StageOpKind Kind;
      if (!isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
        continue;
      Stores.push_back(
          {cast<ConstantInt>(CI->getArgOperand(0))->getZExtValue(),
           cast<ConstantInt>(CI->getArgOperand(1))->getZExtValue(),
           cast<ConstantInt>(CI->getArgOperand(2))->getZExtValue()});
    }
  ASSERT_EQ(Stores.size(), 4u);
  // `gl_Position` (element 0), `PointSize` (1), `ClipDistance` (2).
  EXPECT_EQ(Stores[0].ElementID, 0u);
  EXPECT_EQ(Stores[0].Component, 0u);
  EXPECT_EQ(Stores[1].ElementID, 0u);
  EXPECT_EQ(Stores[1].Component, 1u);
  EXPECT_EQ(Stores[2].ElementID, 1u);
  EXPECT_EQ(Stores[3].ElementID, 2u);
  EXPECT_EQ(Stores[3].Row, 0u);
}

/// (Roadmap H4d) A bare (non-block, single-`ElementID`) array-typed
/// stage-IO global -- exactly `gl_TessLevelInner`/`gl_TessLevelOuter`'s own
/// shape, a real GLSL-compiled tessellation-control shader's `[2 x float]`/
/// `[4 x float]` `BuiltIn`+`Patch`-decorated `Output` globals, confirmed
/// against `dEQP-VK.tessellation.winding.*`'s own compiled SPIR-V -- gets
/// one scalar store per array element, each at its own constant byte
/// offset into the global (mirroring the interface-block member case
/// `RecognizesInterfaceBlockPerMemberByteOffsetAccess` above, but with a
/// single `ElementID` shared by every row instead of one `ElementID` per
/// struct member). Before this milestone's fix, `resolveStageIOAccess`
/// treated any single-`ElementID` global as whole-value-only and rejected
/// every nonzero-byte-offset access outright, leaving every row but the
/// first (byte offset 0) an unrewritten raw store on the still-`external`
/// global -- an unresolvable symbol at JIT time (`LLJIT`'s own "Symbols not
/// found: [ ... ]").
TEST(CanonicalizeStageTest, RewritesSPIRVArrayOutputStorePerElementByteOffset) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @out_arr = external addrspace(8) global [4 x float], !spirv.Decorations !0
    define void @main() #0 {
      ; out_arr[0] = 1.0 (row 0 -- the offset-0 access that folds to a bare
      ; global, exactly like member 0 above).
      store float 1.000000e+00, ptr addrspace(8) @out_arr
      ; out_arr[1] = 2.0 (row 1 -- byte offset 4).
      store float 2.000000e+00, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @out_arr, i64 4)
      ; out_arr[2] = 3.0 (row 2 -- byte offset 8).
      store float 3.000000e+00, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @out_arr, i64 8)
      ; out_arr[3] = 4.0 (row 3 -- byte offset 12).
      store float 4.000000e+00, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @out_arr, i64 12)
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  // No raw store on `out_arr` (bare or via `getelementptr`) survives: this
  // is the exact defect roadmap H4d fixes -- every row must be rewritten,
  // not just row 0.
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<StoreInst>(&I));

  std::set<uint64_t> SeenRows;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    EXPECT_EQ(cast<ConstantInt>(CI->getArgOperand(0))->getZExtValue(), 0u);
    SeenRows.insert(cast<ConstantInt>(CI->getArgOperand(1))->getZExtValue());
  }
  EXPECT_EQ(SeenRows.size(), 4u);
  for (uint64_t Row = 0; Row != 4; ++Row)
    EXPECT_TRUE(SeenRows.count(Row)) << "row " << Row;
}

/// (Roadmap L208) A `half`-typed `Output` global whose own store
/// instruction's *value* operand is instead typed `i16` -- exactly the
/// shape InstCombine's own "push a bitcast into its one store" fold
/// produces from `bitcast i16 %x to half` immediately feeding a store
/// (`FConvertRoundingModePattern`'s own bit-manipulation-based `f16`
/// result, once optimized, being the motivating real-world case; see
/// `SPIRVToLLVMPatterns.cpp`'s own `buildRTZNarrowingConversion` comment) --
/// still resolves to a signature element whose `ComponentType` reflects the
/// *global's own* declared type (`Float`/16, from `ValueTy` at signature-
/// build time, independent of the store's own, possibly-folded value
/// type), and the mismatched-type store value is reconciled back to `half`
/// before `storeStageIOValue`'s own scalar-leaf widening ever inspects it --
/// which otherwise cannot distinguish this from a genuine 16-bit *integer*
/// leaf and would mis-route it through `feme.stage.output.store.i32`
/// instead of `.f16`, leaving two different-typed stores to one shadow
/// alloca that `PromoteMemToReg` then refuses to promote (the crash this
/// regression test guards against).
TEST(CanonicalizeStageTest,
     ReconcilesFoldedBitcastIntegerStoreToDeclaredFloatOutputType) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @out_f16 = external addrspace(8) global half, !spirv.Decorations !0
    define void @main(i16 %v) #0 {
      store i16 %v, ptr addrspace(8) @out_f16
      ret void
    }
    attributes #0 = { "feme.shader.stage"="fragment" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);
  EXPECT_EQ(Sig->Elements[0].ComponentType, SignatureComponentType::Float);
  EXPECT_EQ(Sig->Elements[0].BitWidth, 16u);

  unsigned SeenStores = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    ++SeenStores;
    // The reconciled store calls the `f16` overload directly with the
    // original `half`-typed value (bitcast back from the folded `i16`),
    // not `.i32` with a zero-extended widened value the way a genuine
    // 16-bit *integer* leaf would.
    EXPECT_TRUE(CI->getCalledFunction()->getName().ends_with(".f16"));
    EXPECT_TRUE(CI->getArgOperand(3)->getType()->isHalfTy());
  }
  EXPECT_EQ(SeenStores, 1u);

  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<StoreInst>(&I));
}

TEST(CanonicalizeStageTest,
     ReconcilesPackedHalfVectorAccessesToScalarIntegerInterface) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @in_bits = external addrspace(7) constant i32, !spirv.Decorations !0
    @out_bits = external addrspace(8) global i32, !spirv.Decorations !0
    define void @main() #0 {
      %v = load <2 x half>, ptr addrspace(7) @in_bits
      store <2 x half> %v, ptr addrspace(8) @out_bits
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  unsigned Loads = 0, Stores = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind))
      continue;
    if (Kind == StageOpKind::InputLoad) {
      ++Loads;
      EXPECT_TRUE(CI->getType()->isIntegerTy(32));
    } else if (Kind == StageOpKind::OutputStore) {
      ++Stores;
      EXPECT_TRUE(CI->getArgOperand(3)->getType()->isIntegerTy(32));
    }
  }
  EXPECT_EQ(Loads, 1u);
  EXPECT_EQ(Stores, 1u);
}

/// VectorType>` shape SPIRVToLLVM's `spirv.MatrixType` conversion produces
/// (see SPIRVToLLVMPatterns.cpp) -- gets a signature element with
/// `RowCount` set to its column count, and its store decomposes into one
/// `feme.stage.output.store` per (row, component) pair, each carrying the
/// matching constant `Row`/`Component` operand.
TEST(CanonicalizeStageTest, RewritesSPIRVMatrixOutputStoreOneRowAtATime) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @out_mat = external addrspace(8) global [3 x <3 x float>], !spirv.Decorations !0
    define void @main([3 x <3 x float>] %m) #0 {
      store [3 x <3 x float>] %m, ptr addrspace(8) @out_mat
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);
  const SignatureElement &Mat = Sig->Elements[0];
  EXPECT_EQ(Mat.Direction, SignatureDirection::Output);
  EXPECT_EQ(Mat.ComponentCount, 3u);
  EXPECT_EQ(Mat.RowCount, 3u);
  EXPECT_EQ(Mat.ComponentType, SignatureComponentType::Float);
  EXPECT_EQ(Mat.BitWidth, 32u);

  std::set<std::pair<uint64_t, uint64_t>> SeenRowComponent;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    std::optional<uint64_t> Row = getStageOpConstantOperand(*CI, 1);
    std::optional<uint64_t> Component = getStageOpConstantOperand(*CI, 2);
    ASSERT_TRUE(Row.has_value());
    ASSERT_TRUE(Component.has_value());
    SeenRowComponent.insert({*Row, *Component});
  }
  // Every one of the 3 rows' 3 components is stored exactly once.
  EXPECT_EQ(SeenRowComponent.size(), 9u);
  for (uint64_t Row = 0; Row != 3; ++Row)
    for (uint64_t Component = 0; Component != 3; ++Component)
      EXPECT_TRUE(SeenRowComponent.count({Row, Component}))
          << "row " << Row << " component " << Component;
}

/// (Roadmap C8) The load side of the same matrix shape: a matrix-typed
/// `Input` global's load decomposes into one `feme.stage.input.load` per
/// (row, component) pair, reassembled into the original `[Rows x VecTy]`
/// value with `insertvalue`/`insertelement`.
TEST(CanonicalizeStageTest, RewritesSPIRVMatrixInputLoadOneRowAtATime) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @in_mat = external addrspace(7) constant [2 x <4 x float>], !spirv.Decorations !0
    define [2 x <4 x float>] @main() #0 {
      %m = load [2 x <4 x float>], ptr addrspace(7) @in_mat
      ret [2 x <4 x float>] %m
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);
  const SignatureElement &Mat = Sig->Elements[0];
  EXPECT_EQ(Mat.Direction, SignatureDirection::Input);
  EXPECT_EQ(Mat.ComponentCount, 4u);
  EXPECT_EQ(Mat.RowCount, 2u);

  std::set<std::pair<uint64_t, uint64_t>> SeenRowComponent;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::InputLoad)
      continue;
    std::optional<uint64_t> Row = getStageOpConstantOperand(*CI, 1);
    std::optional<uint64_t> Component = getStageOpConstantOperand(*CI, 2);
    ASSERT_TRUE(Row.has_value());
    ASSERT_TRUE(Component.has_value());
    SeenRowComponent.insert({*Row, *Component});
  }
  EXPECT_EQ(SeenRowComponent.size(), 8u);
  for (uint64_t Row = 0; Row != 2; ++Row)
    for (uint64_t Component = 0; Component != 4; ++Component)
      EXPECT_TRUE(SeenRowComponent.count({Row, Component}))
          << "row " << Row << " component " << Component;

  // No raw array-typed load/store instruction should remain (it must have
  // been fully replaced by the per-row/component `feme.stage.input.load`
  // calls above, reassembled with insertvalue/insertelement).
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<LoadInst>(&I));
}

/// (Roadmap L94(h)) SPIR-V's `Component` decoration (`i32 31`) packs a
/// sub-`Location` offset onto an interface variable that shares its
/// `Location` with other, otherwise-unrelated variables. A plain,
/// whole-variable access -- `resolveOffsetWithinElement`'s `ValueTy ==
/// ElemTy` case, which never peels into a sub-range and so never computes
/// its own `Access->Component` -- must still seed the emitted
/// `feme.stage.input.load`'s `Component` operand from the element's own
/// `FirstComponent` rather than always 0: before this fix, every such
/// access silently addressed component 0 of `StageStorage` regardless of
/// its own declared `Component`, corrupting any variable not itself
/// declared at component 0 (this test's own `Component=2` scalar).
TEST(CanonicalizeStageTest, SeedsWholeVariableComponentFromFirstComponent) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @in_var = external addrspace(7) constant float, !spirv.Decorations !0
    define float @main() #0 {
      %v = load float, ptr addrspace(7) @in_var
      ret float %v
    }
    attributes #0 = { "feme.shader.stage"="fragment" }
    !0 = !{!1, !2}
    !1 = !{i32 30, i32 1}
    !2 = !{i32 31, i32 2}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);
  EXPECT_EQ(Sig->Elements[0].FirstComponent, 2u);

  unsigned SeenLoads = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::InputLoad)
      continue;
    ++SeenLoads;
    std::optional<uint64_t> Component = getStageOpConstantOperand(*CI, 2);
    ASSERT_TRUE(Component.has_value());
    EXPECT_EQ(*Component, 2u);
  }
  EXPECT_EQ(SeenLoads, 1u);
}

/// (Roadmap H5b) A geometry entry point's own per-vertex inputs
/// (`gl_in[]`-shaped) are read via `gl_in[i]` for a loop-carried, genuinely
/// non-constant `i` -- unlike a matrix's `Row` dimension
/// (`RewritesSPIRVMatrixInputLoadOneRowAtATime` above), which is always
/// indexed by a constant that folds down to a plain byte offset.
/// `getStageIOBaseAndOffset`'s `stripAndAccumulateConstantOffsets` walk
/// cannot fold a non-constant GEP index at all, so before this it left
/// `gl_in[i]`-shaped loads entirely unresolved (an unrewritten raw load on
/// a still-`external` global, undefined at JIT time). This exercises the
/// new `getDynamicVertexIndexedAccess` path on a plain (non-block)
/// per-vertex-arrayed varying -- one `feme.stage.input.load` per vector
/// component, each carrying `%i` itself (not a constant) as its own
/// `Vertex` operand (argument 3), `Row` left at the default constant 0
/// (the dynamic-index path resolves the remaining access starting one
/// array dimension in, so there is no further row within that one
/// vertex's own `<4 x float>` value). `Sig->Elements[0].RowCount` itself
/// still reports 3 -- `getStageIORowShape`'s own whole-global type
/// recursion is untouched by this milestone, so it still sees the same
/// outer `[3 x <4 x float>]` a genuine 3-row matrix would -- but nothing
/// in the rewritten IR ever actually addresses a nonzero `Row` on this
/// global; only the dynamic `Vertex` operand does. Reconciling that
/// signature-level mislabeling (a per-vertex-array `RowCount` that a
/// consumer must not confuse with a real matrix row count) is left to a
/// later roadmap row, once H5c starts routing real geometry entries
/// through this pass and a real consumer needs to tell the two apart.
/// (Roadmap L24(a)) Uses a real `geometry`-stage function attribute
/// (rather than the placeholder `vertex` this test originally used, back
/// when no real per-vertex-arrayed-`Input` stage existed to test against
/// yet): `isPerVertexArrayInputGlobal`'s constant-index counterpart is now
/// scoped to `Hull`/`Domain`/`Geometry` only (see that function's own
/// comment), and `Sig->Elements[0].RowCountIsVertexArray`'s own
/// computation reuses it regardless of whether a given load's own index
/// happened to be constant or dynamic.
TEST(CanonicalizeStageTest, ThreadsDynamicVertexIndexIntoInputLoad) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @in_texcoord = external addrspace(7) constant [3 x <4 x float>], !spirv.Decorations !0
    define <4 x float> @main(i32 %i) #0 {
      %p = getelementptr inbounds [3 x <4 x float>], ptr addrspace(7) @in_texcoord, i32 0, i32 %i
      %v = load <4 x float>, ptr addrspace(7) %p
      ret <4 x float> %v
    }
    attributes #0 = { "feme.shader.stage"="geometry" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  Argument *IArg = F->getArg(0);

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);
  // (Roadmap L94(h)) Before this milestone, the per-vertex array
  // dimension itself became `RowCount` (`getStageIORowShape`'s own
  // type-driven shape computation) even though H5b already threaded a
  // dynamically-indexed access's own index through `feme.stage.input.
  // load`'s `Vertex` operand, not `Row` -- conflating this element's real
  // (per-vertex) shape, a plain `<4 x float>` with no genuine inner array
  // of its own, with the outer per-vertex dimension `Vertex` already
  // addresses separately. L94(h) peels that outer dimension off before
  // computing `RowCount`, so this element's `RowCount` now correctly
  // reflects only its own real, unarrayed shape.
  EXPECT_EQ(Sig->Elements[0].RowCount, 1u);
  EXPECT_EQ(Sig->Elements[0].ComponentCount, 4u);
  // (Roadmap H5f) The signature marks that this element is a per-vertex
  // array's own real (per-vertex) value, not a real matrix's row count.
  EXPECT_TRUE(Sig->Elements[0].RowCountIsVertexArray);

  unsigned SeenLoads = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::InputLoad)
      continue;
    ++SeenLoads;
    EXPECT_EQ(getStageOpConstantOperand(*CI, /*Row=*/1), 0u);
    EXPECT_EQ(CI->getArgOperand(3), IArg);
    EXPECT_FALSE(isa<Constant>(CI->getArgOperand(3)));
  }
  EXPECT_EQ(SeenLoads, 4u);

  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<LoadInst>(&I));
}

/// (Roadmap H5b) The builtin-interface-block-array shape a geometry
/// entry's own `gl_in[]` genuinely takes (mirroring
/// `RecognizesInterfaceBlockPerMemberByteOffsetAccess`'s non-arrayed
/// `gl_PerVertex`, but with the per-member metadata one array dimension
/// further out): `gl_in[i].gl_Position` decomposes into member 0's own
/// `ElementID`, `Row`/`Component` both left at their default constant 0
/// (a whole-vector access), and `%i` itself threaded through as `Vertex`.
/// (Roadmap L128) Tagged the real stage this shape occurs in
/// (`geometry`), not `vertex` as before `isDynamicIndexedArrayGlobal`
/// started checking `Stage` (see that function's own comment) --
/// `gl_in[]` never occurs in a real Vertex-stage entry, and a `vertex`
/// tag no longer reaches `getDynamicVertexIndexedAccess` at all here.
TEST(CanonicalizeStageTest,
     ThreadsDynamicVertexIndexIntoInterfaceBlockArrayMemberLoad) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_in = external addrspace(7) global [3 x { <4 x float>, float, [1 x float], [1 x float] }], !feme.spirv.MemberDecorations !10
    define <4 x float> @main(i32 %i) #0 {
      %p = getelementptr inbounds [3 x { <4 x float>, float, [1 x float], [1 x float] }], ptr addrspace(7) @gl_in, i32 0, i32 %i, i32 0
      %v = load <4 x float>, ptr addrspace(7) %p
      ret <4 x float> %v
    }
    attributes #0 = { "feme.shader.stage"="geometry" }
    !10 = !{!11, !12, !13, !14}
    !11 = !{i32 0, !15}
    !12 = !{i32 1, !16}
    !13 = !{i32 2, !17}
    !14 = !{i32 3, !18}
    !15 = !{!19}
    !19 = !{i32 11, i32 0}
    !16 = !{!20}
    !20 = !{i32 11, i32 1}
    !17 = !{!21}
    !21 = !{i32 11, i32 3}
    !18 = !{!22}
    !22 = !{i32 11, i32 4}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  Argument *IArg = F->getArg(0);

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 4u);
  EXPECT_EQ(Sig->Elements[0].SystemValue, SignatureSystemValue::Position);
  // Member 0's (`gl_Position`) own shape is a bare `<4 x float>` -- the
  // per-vertex array dimension is not folded into it.
  EXPECT_EQ(Sig->Elements[0].RowCount, 1u);
  EXPECT_EQ(Sig->Elements[0].ComponentCount, 4u);
  // (Roadmap H5f) Unlike the plain (non-block) case, a builtin interface
  // block's own per-member `RowCount` is never a per-vertex array's own
  // extent to begin with -- the outer array dimension is peeled off
  // before `addElement` ever sees this member's type.
  EXPECT_FALSE(Sig->Elements[0].RowCountIsVertexArray);

  unsigned SeenLoads = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::InputLoad)
      continue;
    ++SeenLoads;
    EXPECT_EQ(cast<ConstantInt>(CI->getArgOperand(0))->getZExtValue(),
              Sig->Elements[0].ElementID);
    EXPECT_EQ(getStageOpConstantOperand(*CI, /*Row=*/1), 0u);
    EXPECT_EQ(CI->getArgOperand(3), IArg);
  }
  EXPECT_EQ(SeenLoads, 4u);
}

/// (Roadmap H7w) The real shape a `dEQP-VK.clipping.user_defined.
/// {clip_distance,clip_cull_distance}_dynamic_index.{vert_geom,vert_tess,
/// vert_tess_geom}.*` geometry/tessellation entry's own
/// `gl_in[vertNdx].gl_ClipDistance[i] = ...`/`gl_CullDistance[i]` read
/// compiles into: a genuinely dynamic *vertex* index (`vertNdx`, a
/// loop-carried vertex-in-primitive counter) *and* a genuinely dynamic
/// *row* index (`i`, a loop-carried clip/cull-plane counter) into the same
/// access, selecting a member -- `gl_ClipDistance`, `gl_PerVertex`'s
/// third, not first, member -- that is neither `gl_Position` (member 0,
/// `ThreadsDynamicVertexIndexIntoInterfaceBlockArrayMemberLoad` above's
/// own shape, no row of its own to index) nor this global's sole element
/// (`MeshStageCanonicalizesDoublyDynamicOutputStore`'s own shape, a
/// single-member, non-block global). Before this row's own fix,
/// `getDynamicVertexIndexedAccess` still recognized this exact GEP shape
/// (peeling the vertex index, then the constant member-2 selector, then
/// the row index) and returned a `DynamicVertexIndexedAccess` for it, but
/// `resolveStageIOAccess`'s own `RowIndex` branch discarded that result
/// outright: it assumed any global reaching that branch had exactly one
/// signature element and a zero `ByteOffset`, both false for
/// `gl_ClipDistance` here (`gl_PerVertex` has four elements, and member
/// 2's own struct offset is nonzero) -- silently leaving the whole access
/// unrewritten. That raw load survived `feme-graphics-validate-stage`
/// undetected (a pointer-operand check only, not a per-shape one) and
/// reached `feme::cpu`'s JIT as a "Symbols not found" link failure
/// instead of a clean diagnostic or a correct rewrite.
TEST(CanonicalizeStageTest,
     ThreadsDynamicVertexAndRowIndexIntoInterfaceBlockMemberLoad) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_in = external addrspace(7) global [3 x { <4 x float>, float, [1 x float], [1 x float] }], !feme.spirv.MemberDecorations !10
    define float @main(i32 %vertNdx, i32 %i) #0 {
      %p = getelementptr inbounds [3 x { <4 x float>, float, [1 x float], [1 x float] }], ptr addrspace(7) @gl_in, i32 0, i32 %vertNdx, i32 2, i32 %i
      %v = load float, ptr addrspace(7) %p
      ret float %v
    }
    attributes #0 = { "feme.shader.stage"="geometry" }
    !10 = !{!11, !12, !13, !14}
    !11 = !{i32 0, !15}
    !12 = !{i32 1, !16}
    !13 = !{i32 2, !17}
    !14 = !{i32 3, !18}
    !15 = !{!19}
    !19 = !{i32 11, i32 0}
    !16 = !{!20}
    !20 = !{i32 11, i32 1}
    !17 = !{!21}
    !21 = !{i32 11, i32 3}
    !18 = !{!22}
    !22 = !{i32 11, i32 4}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  Argument *VertNdxArg = F->getArg(0);
  Argument *IArg = F->getArg(1);

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 4u);
  EXPECT_EQ(Sig->Elements[2].SystemValue, SignatureSystemValue::ClipDistance);

  unsigned SeenLoads = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::InputLoad)
      continue;
    ++SeenLoads;
    EXPECT_EQ(cast<ConstantInt>(CI->getArgOperand(0))->getZExtValue(),
              Sig->Elements[2].ElementID);
    EXPECT_EQ(CI->getArgOperand(1), IArg);
    EXPECT_EQ(CI->getArgOperand(3), VertNdxArg);
  }
  EXPECT_EQ(SeenLoads, 1u);

  // (Roadmap H7w) The original raw load through `@gl_in`, and the GEP
  // that computed its address, must both be gone -- not just the load:
  // a dead `GetElementPtrInst` left referencing this external,
  // never-defined global would still need `feme::cpu`'s JIT to resolve
  // its address, exactly the "Symbols not found" failure this row fixes.
  for (Instruction &I : instructions(F)) {
    EXPECT_FALSE(isa<LoadInst>(&I));
    if (auto *GEP = dyn_cast<GetElementPtrInst>(&I))
      EXPECT_NE(GEP->getPointerOperand(), M->getGlobalVariable("gl_in"));
  }
}

/// (Roadmap H5f) The *constant*-index counterpart of
/// `ThreadsDynamicVertexIndexIntoInputLoad`: `gl_in[k]`-shaped (or any
/// other per-vertex-arrayed `Input` global's) access with a compile-time
/// constant `k` used to fold entirely into `Row` via the ordinary
/// `getStageIOBaseAndOffset`/`resolveRowComponent` byte-offset path,
/// indistinguishable in the rewritten IR from a real matrix's constant row
/// index (`RewritesSPIRVMatrixInputLoadOneRowAtATime` above). This exact
/// same plain (non-block) per-vertex-arrayed varying, now indexed by a
/// constant `1` instead of a loop-carried `%i`, must be threaded through
/// as `Vertex` (a constant `i32 1`) exactly like the non-constant case is,
/// not folded into `Row` (which must stay the default constant 0, there
/// being no further row within one vertex's own `<4 x float>` value) --
/// for consistency with `ThreadsDynamicVertexIndexIntoInputLoad`, and so
/// `Sig->Elements[0].RowCountIsVertexArray` (also asserted here) lets a
/// consumer recognize this element's `RowCount` as the per-vertex array's
/// own extent regardless of how the shader happens to index it.
/// (Roadmap L24(a)) Uses a real `geometry`-stage function attribute for
/// the same reason `ThreadsDynamicVertexIndexIntoInputLoad` now does --
/// `isPerVertexArrayInputGlobal` is scoped to `Hull`/`Domain`/`Geometry`
/// only, since every other stage's own array-typed `Input` global is an
/// ordinary multi-element varying with no per-vertex/control-point
/// dimension to fold a constant index into (roadmap L24(a)'s own
/// `ArraySemantics.test` regression, a fragment stage's plain
/// `float arr[4]` input).
TEST(CanonicalizeStageTest, FoldsConstantVertexIndexIntoVertexOperand) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @in_texcoord = external addrspace(7) constant [3 x <4 x float>], !spirv.Decorations !0
    define <4 x float> @main() #0 {
      %p = getelementptr inbounds [3 x <4 x float>], ptr addrspace(7) @in_texcoord, i32 0, i32 1
      %v = load <4 x float>, ptr addrspace(7) %p
      ret <4 x float> %v
    }
    attributes #0 = { "feme.shader.stage"="geometry" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);
  // (Roadmap L94(h)) See `ThreadsDynamicVertexIndexIntoInputLoad`'s own
  // updated comment: `RowCount` now reflects only this element's real
  // (per-vertex) shape, with the outer per-vertex dimension peeled off
  // before it's computed, regardless of whether the shader's own index
  // into that dimension is constant (this test) or dynamic.
  EXPECT_EQ(Sig->Elements[0].RowCount, 1u);
  EXPECT_EQ(Sig->Elements[0].ComponentCount, 4u);
  EXPECT_TRUE(Sig->Elements[0].RowCountIsVertexArray);

  unsigned SeenLoads = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::InputLoad)
      continue;
    ++SeenLoads;
    EXPECT_EQ(getStageOpConstantOperand(*CI, /*Row=*/1), 0u);
    std::optional<uint64_t> Vertex =
        getStageOpConstantOperand(*CI, /*Vertex=*/3);
    ASSERT_TRUE(Vertex.has_value());
    EXPECT_EQ(*Vertex, 1u);
  }
  EXPECT_EQ(SeenLoads, 4u);

  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<LoadInst>(&I));
}

/// (Roadmap H5f) The constant-index counterpart of
/// `ThreadsDynamicVertexIndexIntoInterfaceBlockArrayMemberLoad`: a builtin
/// interface block's own per-vertex-arrayed access (`gl_in[k].
/// gl_Position`) with a constant `k` folds into `Vertex` the same way the
/// dynamic case does, not into an ordinary `Row`. (Roadmap L24(a)) Uses a
/// real `geometry`-stage function attribute, matching
/// `FoldsConstantVertexIndexIntoVertexOperand`'s own reasoning.
TEST(CanonicalizeStageTest,
     FoldsConstantVertexIndexIntoInterfaceBlockArrayMemberVertexOperand) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_in = external addrspace(7) global [3 x { <4 x float>, float, [1 x float], [1 x float] }], !feme.spirv.MemberDecorations !10
    define <4 x float> @main() #0 {
      %p = getelementptr inbounds [3 x { <4 x float>, float, [1 x float], [1 x float] }], ptr addrspace(7) @gl_in, i32 0, i32 2, i32 0
      %v = load <4 x float>, ptr addrspace(7) %p
      ret <4 x float> %v
    }
    attributes #0 = { "feme.shader.stage"="geometry" }
    !10 = !{!11, !12, !13, !14}
    !11 = !{i32 0, !15}
    !12 = !{i32 1, !16}
    !13 = !{i32 2, !17}
    !14 = !{i32 3, !18}
    !15 = !{!19}
    !19 = !{i32 11, i32 0}
    !16 = !{!20}
    !20 = !{i32 11, i32 1}
    !17 = !{!21}
    !21 = !{i32 11, i32 3}
    !18 = !{!22}
    !22 = !{i32 11, i32 4}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 4u);
  EXPECT_EQ(Sig->Elements[0].SystemValue, SignatureSystemValue::Position);
  EXPECT_EQ(Sig->Elements[0].RowCount, 1u);
  EXPECT_FALSE(Sig->Elements[0].RowCountIsVertexArray);

  unsigned SeenLoads = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::InputLoad)
      continue;
    ++SeenLoads;
    EXPECT_EQ(cast<ConstantInt>(CI->getArgOperand(0))->getZExtValue(),
              Sig->Elements[0].ElementID);
    EXPECT_EQ(getStageOpConstantOperand(*CI, /*Row=*/1), 0u);
    std::optional<uint64_t> Vertex =
        getStageOpConstantOperand(*CI, /*Vertex=*/3);
    ASSERT_TRUE(Vertex.has_value());
    EXPECT_EQ(*Vertex, 2u);
  }
  EXPECT_EQ(SeenLoads, 4u);
}

/// (Roadmap H6b) The store-side, `Output`-storage-class (address space 8)
/// mirror of `ThreadsDynamicVertexIndexIntoInputLoad`: a mesh entry's own
/// per-vertex/per-primitive output array
/// (`gl_MeshVerticesEXT[i]`/`gl_MeshPrimitivesEXT[i]`-shaped, or any other
/// per-vertex/per-primitive-arrayed plain `Output` varying) is *written*
/// through a genuinely dynamic index -- the invocation's own per-vertex/
/// per-primitive output slot -- rather than geometry's loop-carried read
/// index, but hits the exact same `getStageIOBaseAndOffset` limitation:
/// before generalizing `getDynamicVertexIndexedAccess` to `Output` globals
/// too (previously `Input`-only, address space 7, via
/// `isDynamicIndexedArrayGlobal`), this shape resolved to `std::nullopt`
/// and was left an unrewritten raw store on a still-`external` global.
/// Unlike `Input`'s H5f, this deliberately does *not* extend to a
/// *constant* `Output`-array index (see `isPerVertexArrayInputGlobal`'s
/// own comment: a constant index into an `Output` array already has a
/// real, different meaning in production use, an ordinary matrix
/// output's own per-row store --
/// `RewritesSPIRVArrayOutputStorePerElementByteOffset` above), so
/// `RowCountIsVertexArray` stays `false` here even though this global is
/// structurally identical to `ThreadsDynamicVertexIndexIntoInputLoad`'s own
/// `Input` one.
///
/// (Roadmap L128) This test's own function is tagged the real stage this
/// shape actually occurs in (`mesh`), not `vertex` as it was tagged
/// before: `isDynamicIndexedArrayGlobal` now checks \p Stage (see that
/// function's own comment), so a `vertex`-tagged tag no longer reaches
/// `getDynamicVertexIndexedAccess` at all here. Retagging to `mesh` also
/// now legitimately exercises `addElements`'s own, separately-added
/// `PerInvocationOutputArray` peeling (`Stage == Mesh && AddrSpace == 8
/// && !D.Patch`) for the first time in this test -- previously
/// unreachable under the old `vertex` tag -- which collapses this
/// element's own `RowCount` down to `1` (the peeled-off outer array
/// dimension is this invocation's own per-vertex/per-primitive output
/// slot, addressed by `Vertex` below, not a real per-row dimension of
/// its own) instead of this test's original `RowCount == 3` expectation
/// (written before `PerInvocationOutputArray` existed, and never
/// exercised end-to-end until this stage-tag correction).
TEST(CanonicalizeStageTest, ThreadsDynamicVertexIndexIntoOutputStore) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @out_verts = external addrspace(8) global [3 x <4 x float>], !spirv.Decorations !0
    define void @main(i32 %i, <4 x float> %v) #0 {
      %p = getelementptr inbounds [3 x <4 x float>], ptr addrspace(8) @out_verts, i32 0, i32 %i
      store <4 x float> %v, ptr addrspace(8) %p
      ret void
    }
    attributes #0 = { "feme.shader.stage"="mesh" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  Argument *IArg = F->getArg(0);

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);
  EXPECT_EQ(Sig->Elements[0].RowCount, 1u);
  EXPECT_EQ(Sig->Elements[0].ComponentCount, 4u);
  EXPECT_FALSE(Sig->Elements[0].RowCountIsVertexArray);

  unsigned SeenStores = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    ++SeenStores;
    EXPECT_EQ(getStageOpConstantOperand(*CI, /*Row=*/1), 0u);
    EXPECT_EQ(CI->getArgOperand(4), IArg);
    EXPECT_FALSE(isa<Constant>(CI->getArgOperand(4)));
  }
  EXPECT_EQ(SeenStores, 4u);

  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<StoreInst>(&I));
}

TEST(CanonicalizeStageTest, ThreadsDynamicVertexIndexThroughByteArrayGEP) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    target datalayout = "e-p:32:32"
    @out_verts = external addrspace(8) global [3 x <4 x float>], !spirv.Decorations !0
    define void @main(i32 %i, <4 x float> %v) #0 {
      %p = getelementptr [16 x i8], ptr addrspace(8) @out_verts, i32 %i
      store <4 x float> %v, ptr addrspace(8) %p
      ret void
    }
    attributes #0 = { "feme.shader.stage"="hull" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  unsigned SeenStores = 0;
  for (Instruction &I : instructions(F)) {
    EXPECT_FALSE(isa<StoreInst>(&I));
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    ++SeenStores;
    EXPECT_EQ(getStageOpConstantOperand(*CI, /*Row=*/1), 0u);
    EXPECT_EQ(CI->getArgOperand(4), F->getArg(0));
  }
  EXPECT_EQ(SeenStores, 4u);
}

/// (Roadmap L500) A Geometry entry's own *plain* user-defined `Output`
/// array varying (unlike `ThreadsDynamicVertexIndexIntoOutputStore`'s
/// mesh-only `gl_MeshVerticesEXT[]`-shaped per-vertex output slot) has no
/// per-vertex-indexed dimension at all -- a Geometry invocation's
/// `EmitVertex`-style model commits its *current*, non-array-indexed
/// output values one emitted vertex at a time, so a loop-carried store
/// into `outputData[i]` (`dEQP-VK.pipeline.*.max_varyings.
/// test_geometry_io_between_geometry_fragment`'s own spec-constant-sized
/// shape, reduced here) must thread `i` through as this store's `Row`
/// operand, exactly like `getDynamicRowIndexedAccess`'s ordinary,
/// non-vertex-arrayed `Row`-folding already does for every other stage.
/// Before this fix, `isDynamicIndexedArrayGlobal` wrongly accepted
/// Geometry's own `Output` (address space 8) array here too (a shape it
/// only ever reserved for `Hull`/`Mesh`), so `getDynamicVertexIndexedAccess`
/// claimed this access instead, threading the loop-carried index through
/// as a bogus `Vertex` operand while `Row` silently defaulted to a
/// constant `0` for every iteration -- every store but the last
/// overwrote the very same `Row`, leaving every other array element's own
/// location never genuinely written.
TEST(CanonicalizeStageTest,
     ThreadsLoopCarriedIndexIntoGeometryOutputArrayRowNotVertex) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @outputData = external addrspace(8) global [15 x <4 x i32>], !spirv.Decorations !0
    define void @main(i32 %i) #0 {
      %p = getelementptr inbounds [15 x <4 x i32>], ptr addrspace(8) @outputData, i32 0, i32 %i
      store <4 x i32> splat (i32 1), ptr addrspace(8) %p
      ret void
    }
    attributes #0 = { "feme.shader.stage"="geometry" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  Argument *IArg = F->getArg(0);

  // (Roadmap H2e) A dynamically-`Row`-indexed store also writes through
  // to its own shadow alloca (for a later read-back of the same element
  // to resolve to), via an ordinary `getelementptr`/`store` pair -- unlike
  // `ThreadsDynamicVertexIndexIntoOutputStore`'s `Vertex`-indexed shape,
  // whose own shadow tracking takes a different, allocaless path. That
  // shadow-side `StoreInst` is expected and legitimate, so (unlike that
  // other test) this one does not assert their absence -- only that the
  // real `feme.stage.output.store` calls below address the right
  // operand.
  unsigned SeenStores = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    ++SeenStores;
    // The loop-carried index must land in `Row` (operand 1), not
    // `Vertex` (operand 4): Geometry has no per-vertex `Output` slot for
    // it to address instead.
    EXPECT_EQ(CI->getArgOperand(1), IArg);
    EXPECT_EQ(getStageOpConstantOperand(*CI, /*Vertex=*/4), 0u);
  }
  EXPECT_EQ(SeenStores, 4u);
}

/// (Roadmap L348) `dEQP-VK.spirv_assembly.instruction.graphics.indexing.
/// output.component_tessc`'s own real shape: a Hull entry's own
/// compile-time-*unrolled* per-control-point output write, where the
/// *outer* (control-point) array index is a plain constant literal (one
/// store per unrolled control point: `0`, `1`, `2`, ...), but the
/// *trailing* index selecting a lane within that control point's own
/// output vector is a genuinely dynamic, per-invocation value. Unlike
/// `ThreadsDynamicVertexIndexIntoOutputStore` above (a dynamic *outer*
/// index, constant trailing lane), this is the opposite combination:
/// `getDynamicVertexIndexedAccess`'s own manual constant-vertex-index walk
/// used to decline it outright (its "one non-constant index left" branch
/// only recognized a further array row, not a vector lane, so hitting a
/// `FixedVectorType` here always fell through to `return std::nullopt`),
/// even though the vertex index itself is a harmless compile-time
/// constant -- leaving `@gl_out` never given a real, JIT-resolvable store
/// and surfacing only as an unresolved `spirv_varN` symbol at JIT-link
/// time, with no earlier diagnostic at all (confirmed via a real
/// `feme-translate` IR reduction of this exact CTS case).
TEST(CanonicalizeStageTest,
     ThreadsConstantVertexIndexWithDynamicComponentIntoOutputStore) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_out = external addrspace(8) global [3 x <4 x float>], !spirv.Decorations !0
    define void @main(i32 %c0, i32 %c1, i32 %c2) #0 {
      %p0 = getelementptr inbounds [3 x <4 x float>], ptr addrspace(8) @gl_out, i32 0, i32 0, i32 %c0
      store float 1.000000e+00, ptr addrspace(8) %p0
      %p1 = getelementptr inbounds [3 x <4 x float>], ptr addrspace(8) @gl_out, i32 0, i32 1, i32 %c1
      store float 1.000000e+00, ptr addrspace(8) %p1
      %p2 = getelementptr inbounds [3 x <4 x float>], ptr addrspace(8) @gl_out, i32 0, i32 2, i32 %c2
      store float 1.000000e+00, ptr addrspace(8) %p2
      ret void
    }
    attributes #0 = { "feme.shader.stage"="hull" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  EXPECT_FALSE(verifyModule(*M, &errs()));
  Function *F = M->getFunction("main");
  Argument *C0 = F->getArg(0);
  Argument *C1 = F->getArg(1);
  Argument *C2 = F->getArg(2);

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);
  EXPECT_EQ(Sig->Elements[0].RowCount, 1u);
  EXPECT_EQ(Sig->Elements[0].ComponentCount, 4u);

  // Every one of the 3 compile-time-unrolled per-control-point writes
  // rewrites into a typed output-store call: `Vertex` is the matching
  // constant control-point literal (0, 1, 2), and `Component` is the
  // corresponding dynamic argument, not a constant.
  SmallVector<CallInst *, 4> Stores;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    Stores.push_back(CI);
  }
  ASSERT_EQ(Stores.size(), 3u);
  for (unsigned I = 0; I != 3; ++I) {
    CallInst *CI = Stores[I];
    EXPECT_EQ(getStageOpConstantOperand(*CI, /*Row=*/1), 0u);
    EXPECT_EQ(cast<ConstantInt>(CI->getArgOperand(4))->getZExtValue(), I)
        << "store " << I << " must thread the matching constant "
        << "control-point index through as Vertex";
    EXPECT_FALSE(isa<Constant>(CI->getArgOperand(2)))
        << "store " << I << "'s own Component operand must stay the "
        << "genuinely dynamic argument, not a constant";
  }
  EXPECT_EQ(Stores[0]->getArgOperand(2), C0);
  EXPECT_EQ(Stores[1]->getArgOperand(2), C1);
  EXPECT_EQ(Stores[2]->getArgOperand(2), C2);

  // No raw, un-rewritten GEP into `@gl_out` survives.
  for (Instruction &I : instructions(F))
    if (auto *GEP = dyn_cast<GetElementPtrInst>(&I))
      EXPECT_NE(GEP->getPointerOperand(), M->getGlobalVariable("gl_out"))
          << "a raw GEP into the stage-IO global must not survive "
             "canonicalization";
}

/// (Roadmap H6b) The builtin-interface-block-array shape a mesh entry's
/// own `gl_MeshPrimitivesEXT[]` genuinely takes (mirroring
/// `ThreadsDynamicVertexIndexIntoInterfaceBlockArrayMemberLoad`'s `gl_in[]`
/// but on the `Output`/store side): `gl_MeshPrimitivesEXT[i].
/// gl_PrimitiveID = %v` decomposes into member 0's own `ElementID`,
/// `Row`/`Component` both left at their default constant 0, and `%i`
/// itself threaded through as `Vertex` -- here standing in for the
/// per-primitive output slot, not a per-vertex one, since this helper's
/// own structural recognition (deliberately, matching
/// `isPerVertexArrayInputGlobal`'s own precedent) does not distinguish the
/// two.
/// (Roadmap L128) Tagged the real stage this shape occurs in (`mesh`),
/// not `vertex` as before `isDynamicIndexedArrayGlobal` started checking
/// `Stage` (see that function's own comment).
TEST(CanonicalizeStageTest,
     ThreadsDynamicVertexIndexIntoInterfaceBlockArrayMemberStore) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_mesh_prims = external addrspace(8) global [4 x { i32, i32 }], !feme.spirv.MemberDecorations !10
    define void @main(i32 %i, i32 %v) #0 {
      %p = getelementptr inbounds [4 x { i32, i32 }], ptr addrspace(8) @gl_mesh_prims, i32 0, i32 %i, i32 0
      store i32 %v, ptr addrspace(8) %p
      ret void
    }
    attributes #0 = { "feme.shader.stage"="mesh" }
    !10 = !{!11, !12}
    !11 = !{i32 0, !13}
    !12 = !{i32 1, !14}
    !13 = !{!15}
    !15 = !{i32 11, i32 7}
    !14 = !{!16}
    !16 = !{i32 5271}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  Argument *IArg = F->getArg(0);

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 2u);
  EXPECT_EQ(Sig->Elements[0].SystemValue, SignatureSystemValue::PrimitiveID);
  EXPECT_FALSE(Sig->Elements[0].RowCountIsVertexArray);

  unsigned SeenStores = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    ++SeenStores;
    EXPECT_EQ(cast<ConstantInt>(CI->getArgOperand(0))->getZExtValue(),
              Sig->Elements[0].ElementID);
    EXPECT_EQ(getStageOpConstantOperand(*CI, /*Row=*/1), 0u);
    EXPECT_EQ(CI->getArgOperand(4), IArg);
    EXPECT_FALSE(isa<Constant>(CI->getArgOperand(4)));
  }
  EXPECT_EQ(SeenStores, 1u);
}

/// (Roadmap H7w) `gl_ClipDistance[i]`/`gl_CullDistance[i]` with a
/// non-constant (loop-carried) index `i` -- the shape a real
/// `dEQP-VK.clipping.user_defined.clip_distance_dynamic_index`/
/// `clip_cull_distance_dynamic_index` vertex shader compiles a
/// `for (int i = ...; ...) gl_ClipDistance[i] = ...;`-style write into,
/// confirmed via a real `glslangValidator`/`feme-translate` IR reduction.
/// Unlike `ThreadsDynamicVertexIndexIntoOutputStore`/
/// `ThreadsDynamicVertexIndexIntoInterfaceBlockArrayMemberStore`'s own
/// non-constant index into a stage-IO global's *outer* per-vertex/
/// per-primitive array dimension (roadmap H5b/H6b, threaded through as
/// `Vertex`), this is a non-constant index into a builtin interface
/// block *member*'s own inner array dimension (`ClipDistance`, a plain
/// `[N x float]`) -- threaded through as `Row` instead, via
/// `getDynamicRowIndexedAccess`. Before this row,
/// `getStageIOBaseAndOffset`'s `stripAndAccumulateConstantOffsets` walk
/// could not fold a non-constant index at all, leaving this shape an
/// unrewritten raw store on a still-`external` global, diagnosed by
/// `ValidateStagePass` as an "unresolved stage-IO global-variable access."
TEST(CanonicalizeStageTest, ThreadsDynamicRowIndexIntoClipDistanceOutputStore) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_PerVertex = external addrspace(8) global { <4 x float>, float, [3 x float], [2 x float] }, !feme.spirv.MemberDecorations !10
    define void @main(i32 %i, float %v) #0 {
      %p = getelementptr inbounds { <4 x float>, float, [3 x float], [2 x float] }, ptr addrspace(8) @gl_PerVertex, i32 0, i32 2, i32 %i
      store float %v, ptr addrspace(8) %p
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !10 = !{!11, !12, !13, !14}
    !11 = !{i32 0, !15}
    !12 = !{i32 1, !16}
    !13 = !{i32 2, !17}
    !14 = !{i32 3, !18}
    !15 = !{!19}
    !19 = !{i32 11, i32 0}
    !16 = !{!20}
    !20 = !{i32 11, i32 1}
    !17 = !{!21}
    !21 = !{i32 11, i32 3}
    !18 = !{!22}
    !22 = !{i32 11, i32 4}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  Argument *IArg = F->getArg(0);
  Argument *VArg = F->getArg(1);

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 4u);
  EXPECT_EQ(Sig->Elements[2].SystemValue, SignatureSystemValue::ClipDistance);
  EXPECT_EQ(Sig->Elements[2].RowCount, 3u);

  unsigned SeenStores = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    ++SeenStores;
    EXPECT_EQ(cast<ConstantInt>(CI->getArgOperand(0))->getZExtValue(),
              Sig->Elements[2].ElementID);
    // `Row` (operand 1) is the non-constant loop index itself, not a
    // constant -- unlike every access this pass recognized before H7w.
    EXPECT_EQ(CI->getArgOperand(1), IArg);
    EXPECT_FALSE(isa<Constant>(CI->getArgOperand(1)));
    EXPECT_EQ(getStageOpConstantOperand(*CI, /*Component=*/2), 0u);
    EXPECT_EQ(CI->getArgOperand(3), VArg);
  }
  EXPECT_EQ(SeenStores, 1u);

  // No store targets `@gl_PerVertex` directly anymore -- the only
  // `StoreInst` left is the shadow alloca's own write-through (roadmap
  // H2e/H7w), an ordinary local, not the original stage-IO global.
  for (Instruction &I : instructions(F))
    if (auto *SI = dyn_cast<StoreInst>(&I))
      EXPECT_FALSE(isa<GlobalVariable>(SI->getPointerOperand()));
}

/// (Roadmap L138) The real shape `SPIRVToLLVMPatterns.cpp`'s
/// `StageIOArrayAccessChainPattern` -- combined with MLIR's own
/// `LLVM::GEPOp`-to-`llvm::GetElementPtrInst` translation -- actually
/// produces for a dynamically-selected lane within a vector-typed leaf
/// (e.g. `centroid in vec2 fs_in_pos_screen_centroid[2];`'s own
/// `fs_in_pos_screen_centroid[1][component]`, `dEQP-VK.pipeline.
/// fast_linked_library.multisample_interpolation.
/// centroid_interpolation_consistency.pushc_component_0`'s own real
/// shader): unlike a genuinely typed, dynamically-vector-indexed
/// `getelementptr` (which `collectDynamicRowTerms`'s own `FixedVectorType`
/// branch handles, but which real compiled IR never actually produces,
/// confirmed against this exact CTS shader's own decompiled SPIR-V and
/// LLVM IR this session), the *real* shape peels the dynamic lane-select
/// index off into its own, separate, byte-scaled `getelementptr` (source
/// element type a synthetic `[4 x i8]`, `4` == an `f32` lane's own byte
/// size) wrapping an ordinary constant-offset `getelementptr` chain into
/// the real stage-IO global. Before this row, `getDynamicRowIndexedAccess`
/// only recognized the array/struct-typed multi-index shape at all,
/// leaving this real shape's own `Load` an "unresolved stage-IO
/// global-variable access" (`ValidateStagePass`'s own diagnostic) --
/// `L137`'s own root cause, a `VK_ERROR_INITIALIZATION_FAILED` at
/// pipeline-creation time for all 108 of its own CTS cases.
TEST(CanonicalizeStageTest,
     ThreadsDynamicComponentIndexIntoCentroidInputLoadThroughByteGEP) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @fs_in_pos_screen_centroid = external addrspace(7) global [2 x <2 x float>], !spirv.Decorations !0
    define float @main(i64 %component) #0 {
      %base = getelementptr inbounds nuw i8, ptr addrspace(7) @fs_in_pos_screen_centroid, i64 8
      %p = getelementptr [4 x i8], ptr addrspace(7) %base, i64 %component
      %v = load float, ptr addrspace(7) %p
      ret float %v
    }
    attributes #0 = { "feme.shader.stage"="fragment" }
    !0 = !{!1}
    !1 = !{i32 30, i32 2}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  Argument *ComponentArg = F->getArg(0);

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);

  unsigned SeenLoads = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::InputLoad)
      continue;
    ++SeenLoads;
    // `Row` (operand 1) is the constant `1` from the outer byte offset
    // (`8` bytes == one `<2 x float>` row).
    EXPECT_EQ(getStageOpConstantOperand(*CI, /*Row=*/1), 1u);
    // `Component` (operand 2) is `%component` itself, zext/trunc'd to
    // i32 -- not a further constant, unlike every access this pass
    // recognized before L138.
    EXPECT_FALSE(isa<Constant>(CI->getArgOperand(2)));
  }
  EXPECT_EQ(SeenLoads, 1u);

  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<LoadInst>(&I));
  (void)ComponentArg;
}

/// (Roadmap L140) `dEQP-VK.pipeline.monolithic.multisample_interpolation.
/// nonuniform_interpolant_indexing.centroid`'s own real compiled shape:
/// `interpolateAtCentroid(inPosScreenArr[index].y)`, a *dynamic* array
/// index (`index`, per-fragment-computed) immediately followed by a
/// *constant* trailing vector-lane index (`.y`) into a plain (non-block)
/// arrayed `Interpolant` global -- one single, uniformly-typed
/// `getelementptr` with three indices (outer zero, dynamic row, constant
/// lane), unlike `ThreadsDynamicComponentIndexIntoCentroidInputLoadThroughByteGEP`'s
/// byte-GEP-wrapped shape (which only ever carries a *dynamic* trailing
/// lane). Before this row, `collectDynamicRowTerms`'s constant-index
/// branch checked `StructType`/`ArrayType` only and fell through to
/// `std::nullopt` for a constant index into a `FixedVectorType`, so this
/// whole access -- and the `feme.spirv.interpolate_at_centroid.f32` marker
/// call built on it -- was left unresolved, reaching `feme-cpu-simdize`
/// still named as the SPIR-V marker call, diagnosed there as an
/// "unsupported divergent call" instead.
TEST(CanonicalizeStageTest,
     ThreadsDynamicRowWithConstantComponentIntoInterpolantArrayLoad) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @inPosScreenArr = external addrspace(7) global [10 x <2 x float>], !spirv.Decorations !0
    define float @main(i32 %index) #0 {
      %p = getelementptr [10 x <2 x float>], ptr addrspace(7) @inPosScreenArr, i32 0, i32 %index, i32 1
      %v = load float, ptr addrspace(7) %p
      ret float %v
    }
    attributes #0 = { "feme.shader.stage"="fragment" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  Argument *IndexArg = F->getArg(0);

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);
  EXPECT_EQ(Sig->Elements[0].RowCount, 10u);

  unsigned SeenLoads = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::InputLoad)
      continue;
    ++SeenLoads;
    // `Row` (operand 1) is `%index` itself, not a constant.
    EXPECT_EQ(CI->getArgOperand(1), IndexArg);
    EXPECT_FALSE(isa<Constant>(CI->getArgOperand(1)));
    // `Component` (operand 2) is the constant lane `1` (`.y`) -- folded
    // in via the same `DynamicComponent` slot a genuinely dynamic lane
    // uses, just holding a `ConstantInt` here instead.
    EXPECT_EQ(getStageOpConstantOperand(*CI, /*Component=*/2), 1u);
  }
  EXPECT_EQ(SeenLoads, 1u);

  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<LoadInst>(&I));
}

/// (Roadmap L272) A plain (non-block, non-matrix) narrow-vector-element
/// array's own genuinely dynamic array-index write -- e.g. `vec3
/// var[4]; ...; var[dynamicIdx] = someVec3;`
/// (`dEQP-VK.glsl.indexing.varying_array.vec3_dynamic_write_static_read`'s
/// own real shape) -- compiles to `ThreadsDynamicComponentIndexIntoCentroid
/// InputLoadThroughByteGEP`'s identical byte-GEP-wrapped shape (a single
/// non-constant index into a synthetic `[N x i8]`), but with `N` == this
/// array level's own *element* size (`16`, this element type's own
/// ABI-padded `<3 x float>` allocation size under this test's default
/// `DataLayout`) rather than one scalar lane's own byte size (`4`) --
/// `getDynamicRowIndexedAccess`'s own comment documents how the two are
/// told apart. Before this row, the disambiguation compared that `N`
/// against a *single* `DL.getTypeAllocSize` candidate for this array
/// level's element type; whichever real stride a given access's own GEP
/// happened to be generated against (padded here, but tight for some
/// other, structurally-identical global -- see `resolveRowComponent`'s
/// own comment for why neither is a reliable, single-candidate guess)
/// could silently fail to match, misattributing the whole dynamic index
/// to `DynamicComponent` (a per-lane select) instead of a genuine `Row`
/// (a whole-row select): every lane of the write's own vector value then
/// received a *different*, wrongly-offset row (row 0's lane 0, row 1's
/// lane 0, row 2's lane 0, ...) instead of all three lanes sharing one
/// correct, dynamically-selected row -- `dEQP-VK.glsl.indexing.
/// varying_array.vec3_dynamic_write_static_read`'s own "Image mismatch"
/// (roadmap L272), not a pipeline-creation rejection, since every operand
/// was still a validly-shaped, in-range constant/`Value*`.
TEST(CanonicalizeStageTest,
     ThreadsDynamicRowIndexIntoVec3ArrayOutputStoreThroughByteGEP) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @out_arr = external addrspace(8) global [4 x <3 x float>], !spirv.Decorations !0
    define void @main(i64 %idx, <3 x float> %v) #0 {
      %p = getelementptr [16 x i8], ptr addrspace(8) @out_arr, i64 %idx
      store <3 x float> %v, ptr addrspace(8) %p
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  Argument *IdxArg = F->getArg(0);

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);
  EXPECT_EQ(Sig->Elements[0].RowCount, 4u);
  EXPECT_EQ(Sig->Elements[0].ComponentCount, 3u);

  unsigned SeenStores = 0;
  Value *RowValue = nullptr;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    ++SeenStores;
    // `Row` (operand 1) must be the *same* non-constant value -- derived
    // from `%idx` itself (zext/trunc'd to i32) -- for every one of the
    // vector's three lane stores, not a constant, and not the lane index
    // misattributed to it.
    Value *Row = CI->getArgOperand(1);
    EXPECT_FALSE(isa<Constant>(Row));
    if (!RowValue)
      RowValue = Row;
    else
      EXPECT_EQ(Row, RowValue);
    if (auto *Trunc = dyn_cast<TruncInst>(Row))
      EXPECT_EQ(Trunc->getOperand(0), IdxArg);
    else
      EXPECT_EQ(Row, IdxArg);
    // `Component` (operand 2) is the constant lane (`0`, `1`, `2`), one
    // per store, not the dynamic `%idx`.
    std::optional<uint64_t> Component = getStageOpConstantOperand(*CI, 2);
    ASSERT_TRUE(Component.has_value());
    EXPECT_LT(*Component, 3u);
  }
  EXPECT_EQ(SeenStores, 3u);

  // No store targets `@out_arr` directly anymore -- the only `StoreInst`s
  // left are the shadow alloca's own write-throughs (roadmap H2e/H7w),
  // ordinary locals, not the original stage-IO global.
  for (Instruction &I : instructions(F))
    if (auto *SI = dyn_cast<StoreInst>(&I))
      EXPECT_FALSE(isa<GlobalVariable>(SI->getPointerOperand()));
}


/// (Roadmap H6k) A multi-`ElementID` builtin interface block whose own
/// value type is an arrayed `StructType` (a mesh entry's own
/// `PerPrimitiveEXT`/`PerVertexEXT`-decorated block, e.g.
/// `gl_MeshPrimitivesEXT[]`), accessed through a *constant* array index
/// rather than `ThreadsDynamicVertexIndexIntoInterfaceBlockArrayMemberStore`'s
/// dynamic one -- the exact shape a real, glslang-compiled
/// `dEQP-VK.mesh_shader.ext.in_out.*` mesh entry's own
/// `gl_MeshVerticesEXT[k].gl_Position = ...`-style compile-time-unrolled
/// per-vertex output store takes. Before this row, a constant `Output`
/// array index was deliberately *not* folded into `Vertex` (roadmap H6b,
/// to avoid misrouting a real matrix output's own constant row index) --
/// safe for every stage this implementation gives a genuine per-row
/// matrix output *except* mesh (`isPerVertexArrayMeshOutputGlobal`'s own
/// comment) -- so this shape used to reach `resolveOffsetWithinElement`
/// with the whole array-of-struct (`GV->getValueType()`) as `ElemTy` and
/// more than one `ElementID`, which cannot itself be cast to a
/// `StructType` and so resolved to `std::nullopt` (left unrewritten). A
/// mesh entry's own constant-indexed access now takes the identical fold
/// `ThreadsDynamicVertexIndexIntoInterfaceBlockArrayMemberStore`'s dynamic
/// one already did, peeling the constant array index into `Vertex` before
/// `resolveOffsetWithinElement` picks the right member's own `ElementID`
/// out of the (now correctly per-element, not per-array) struct type --
/// exactly what stopped the real CTS case's own `StageStorage` corruption
/// (this row's own crash, `feme-graphics-validate-stage`'s "row is out of
/// range" diagnostic converted what used to be silent heap corruption
/// into a compile-time-visible one before this fix).
TEST(CanonicalizeStageTest,
     FoldsConstantIndexIntoArrayedBuiltinInterfaceBlockMemberStore) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_mesh_prims = external addrspace(8) global [4 x { i32, i32 }], !feme.spirv.MemberDecorations !10
    define void @main(i32 %v) #0 {
      %p = getelementptr inbounds [4 x { i32, i32 }], ptr addrspace(8) @gl_mesh_prims, i32 0, i32 1, i32 0
      store i32 %v, ptr addrspace(8) %p
      ret void
    }
    attributes #0 = { "feme.shader.stage"="mesh" }
    !10 = !{!11, !12}
    !11 = !{i32 0, !13}
    !12 = !{i32 1, !14}
    !13 = !{!15}
    !15 = !{i32 11, i32 7}
    !14 = !{!16}
    !16 = !{i32 5271}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 2u);
  EXPECT_EQ(Sig->Elements[0].SystemValue, SignatureSystemValue::PrimitiveID);
  EXPECT_FALSE(Sig->Elements[0].RowCountIsVertexArray);

  unsigned SeenStores = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    ++SeenStores;
    EXPECT_EQ(cast<ConstantInt>(CI->getArgOperand(0))->getZExtValue(),
              Sig->Elements[0].ElementID);
    EXPECT_EQ(getStageOpConstantOperand(*CI, /*Row=*/1), 0u);
    EXPECT_EQ(getStageOpConstantOperand(*CI, /*Vertex=*/4), 1u);
  }
  EXPECT_EQ(SeenStores, 1u);

  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<StoreInst>(&I));
}

/// (Roadmap C8) glslang wraps a `varying`-block *member* -- even a matrix
/// one -- in an outer single-member struct at the SPIR-V level
/// (`dEQP-VK.glsl.linkage.varying.struct.*`'s own shape: a `mat4x2` member
/// becomes the LLVM type `{ [4 x <2 x float>] }`, confirmed against a real
/// `deqp-vk` run). This is the "aggregate" half of this milestone's
/// "matrix/aggregate stage IO" bucket the plain-matrix (bare `ArrayType`)
/// handling above does not by itself cover: the struct wrapper must be
/// peeled before the matrix inside it is recognized, or the whole struct
/// is treated as one opaque, wrongly-shaped "scalar" element.
TEST(CanonicalizeStageTest,
     RewritesSPIRVSingleMemberStructWrappedMatrixOutputStore) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @out_wrapped = external addrspace(8) global { [4 x <2 x float>] }, !spirv.Decorations !0
    define void @main([4 x <2 x float>] %m) #0 {
      %wrapped = insertvalue { [4 x <2 x float>] } poison, [4 x <2 x float>] %m, 0
      store { [4 x <2 x float>] } %wrapped, ptr addrspace(8) @out_wrapped
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !0 = !{!1}
    !1 = !{i32 30, i32 1}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);
  const SignatureElement &Mat = Sig->Elements[0];
  EXPECT_EQ(Mat.Direction, SignatureDirection::Output);
  EXPECT_EQ(Mat.ComponentCount, 2u);
  EXPECT_EQ(Mat.RowCount, 4u);

  std::set<std::pair<uint64_t, uint64_t>> SeenRowComponent;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    std::optional<uint64_t> Row = getStageOpConstantOperand(*CI, 1);
    std::optional<uint64_t> Component = getStageOpConstantOperand(*CI, 2);
    ASSERT_TRUE(Row.has_value());
    ASSERT_TRUE(Component.has_value());
    SeenRowComponent.insert({*Row, *Component});
  }
  EXPECT_EQ(SeenRowComponent.size(), 8u);
  for (uint64_t Row = 0; Row != 4; ++Row)
    for (uint64_t Component = 0; Component != 2; ++Component)
      EXPECT_TRUE(SeenRowComponent.count({Row, Component}))
          << "row " << Row << " component " << Component;
}

/// (Roadmap H2e) An `Output`-direction global read back after being
/// written earlier in the same, straight-line invocation (unlike DXIL's
/// genuinely write-only `storeOutput`, SPIR-V's `Output` storage class
/// permits this) resolves directly to the stored value -- no
/// `feme.stage.input.load` at all, since the read is not a genuine input.
TEST(CanonicalizeStageTest, OutputReadBackResolvesToStoredValueStraightLine) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @out_var = external addrspace(8) global float, !spirv.Decorations !0
    define void @main() #0 {
      store float 1.000000e+00, ptr addrspace(8) @out_var
      %v = load float, ptr addrspace(8) @out_var
      %v2 = fadd float %v, 1.000000e+00
      store float %v2, ptr addrspace(8) @out_var
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  // No `feme.stage.input.load` at all: the read-back is not a genuine
  // input, and no leftover `alloca`/load/store of a shadow value survives
  // `PromoteMemToReg`.
  unsigned SawStore = 0;
  for (Instruction &I : instructions(F)) {
    EXPECT_FALSE(isa<AllocaInst>(&I));
    EXPECT_FALSE(isa<LoadInst>(&I));
    EXPECT_FALSE(isa<StoreInst>(&I));
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind))
      continue;
    EXPECT_NE(Kind, StageOpKind::InputLoad);
    if (Kind == StageOpKind::OutputStore)
      ++SawStore;
  }
  EXPECT_EQ(SawStore, 2u);
}

/// The same read-back, but across a real control-flow join -- the shape
/// `dEQP-VK.multiview.input_instance`'s own vertex shader takes (a
/// compound `gl_Position.y += 1.0f;` guarded by an `if`): the read-back
/// inside the conditional block resolves to the value stored in the
/// dominating entry block, without any `feme.stage.input.load`.
TEST(CanonicalizeStageTest, OutputReadBackResolvesAcrossControlFlow) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @out_var = external addrspace(8) global float, !spirv.Decorations !0
    define void @main(i1 %cond) #0 {
    entry:
      store float 1.000000e+00, ptr addrspace(8) @out_var
      br i1 %cond, label %if.then, label %if.end
    if.then:
      %v = load float, ptr addrspace(8) @out_var
      %v2 = fadd float %v, 1.000000e+00
      store float %v2, ptr addrspace(8) @out_var
      br label %if.end
    if.end:
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  unsigned SawStore = 0;
  for (Instruction &I : instructions(F)) {
    EXPECT_FALSE(isa<AllocaInst>(&I));
    EXPECT_FALSE(isa<LoadInst>(&I));
    EXPECT_FALSE(isa<StoreInst>(&I));
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind))
      continue;
    EXPECT_NE(Kind, StageOpKind::InputLoad);
    if (Kind == StageOpKind::OutputStore)
      ++SawStore;
  }
  EXPECT_EQ(SawStore, 2u);
}

/// (Roadmap L256) `dEQP-VK.glsl.indexing.varying_array.
/// vec2_dynamic_loop_write_dynamic_loop_read`'s own real shape: a
/// same-invocation write-then-read-back (`OutputReadBackResolvesTo
/// StoredValueStraightLine`'s own pattern) but through a *dynamically
/// selected vector lane* (`ThreadsDynamicComponentIndexIntoCentroidInput
/// LoadThroughByteGEP`'s own byte-flattened GEP shape) rather than a
/// plain scalar -- i.e. `Row` (the outer, byte-flattened array index)
/// stays a compile-time constant (`1`) while `Component` (the inner
/// byte-flattened lane index) is genuinely dynamic, the reverse of every
/// other `ShadowValueMap` shape this pass recognized before this row
/// (which only ever special-cased a dynamic `Row` with a constant
/// `Component`). Before this fix, `ShadowValueMap::getOrCreate`
/// unconditionally did `cast<ConstantInt>(Component)`, assuming a
/// shadowed `Output` read-back's vector-lane index could never itself be
/// dynamic -- crashing `deqp-vk` outright (`Assertion 'isa<To>(Val) &&
/// "cast<Ty>() argument of incompatible type!"' failed`) rather than
/// producing a normal test failure.
TEST(CanonicalizeStageTest,
     OutputReadBackResolvesThroughDynamicComponentByteGEP) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @out_var = external addrspace(8) global [2 x <2 x float>], !spirv.Decorations !0
    define void @main(i64 %component, float %v) #0 {
      %base = getelementptr inbounds nuw i8, ptr addrspace(8) @out_var, i64 8
      %p = getelementptr [4 x i8], ptr addrspace(8) %base, i64 %component
      store float %v, ptr addrspace(8) %p
      %r = load float, ptr addrspace(8) %p
      %r2 = fadd float %r, 1.000000e+00
      store float %r2, ptr addrspace(8) %p
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !0 = !{!1}
    !1 = !{i32 30, i32 2}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  // No `feme.stage.input.load` at all: the read-back resolves directly
  // to the shadowed stored value, exactly like the plain-scalar
  // `OutputReadBackResolvesToStoredValueStraightLine` case -- a dynamic
  // `Component` does not change that. No raw load/store of `@out_var`
  // (or a GEP into it) survives either.
  unsigned SawStore = 0;
  for (Instruction &I : instructions(F)) {
    if (auto *SI = dyn_cast<StoreInst>(&I))
      EXPECT_FALSE(isa<GlobalVariable>(SI->getPointerOperand()));
    if (auto *LI = dyn_cast<LoadInst>(&I))
      EXPECT_FALSE(isa<GlobalVariable>(LI->getPointerOperand()));
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind))
      continue;
    EXPECT_NE(Kind, StageOpKind::InputLoad);
    if (Kind == StageOpKind::OutputStore) {
      ++SawStore;
      // `Row` (operand 1) is the constant `1` from the outer byte
      // offset, while `Component` (operand 2) is genuinely dynamic --
      // the reverse of this pass's older dynamic-`Row`-only shapes.
      EXPECT_EQ(getStageOpConstantOperand(*CI, /*Row=*/1), 1u);
      EXPECT_FALSE(isa<Constant>(CI->getArgOperand(2)));
    }
  }
  EXPECT_EQ(SawStore, 2u);
}

/// (Roadmap L257) `dEQP-VK.glsl.indexing.varying_array.
/// vec2_dynamic_write_dynamic_read`'s own real shape: a same-invocation
/// write-then-read-back through a genuinely dynamic *array-element* (row)
/// index into a `vec2 var[4]` varying -- `var[dynamicIdx] = ...;
/// ...; = var[dynamicIdx]` -- rather than a dynamic vector-lane
/// (`Component`) select. This compiles to the exact same synthetic `[N x
/// i8]` byte-flattened `getelementptr` shape
/// `OutputReadBackResolvesThroughDynamicComponentByteGEP` above covers,
/// but with `N` == 8 (one `vec2` row's own byte size) rather than `N` ==
/// 4 (one scalar lane's own byte size): before this fix,
/// `getDynamicRowIndexedAccess` did not tell the two apart at all,
/// unconditionally treating the dynamic index as a `Component` (a lane
/// select within row 0) regardless of `N`, silently mis-targeting every
/// whole-row dynamic-array-index write at row 0's own first lane instead
/// of the real dynamically-selected row -- producing a wrong (but not
/// crashing) `Image mismatch`, not a compile-time or runtime error.
TEST(CanonicalizeStageTest,
     OutputReadBackResolvesThroughDynamicRowByteGEP) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @out_var = external addrspace(8) global [4 x <2 x float>], !spirv.Decorations !0
    define void @main(i64 %row, <2 x float> %v) #0 {
      %p = getelementptr [8 x i8], ptr addrspace(8) @out_var, i64 %row
      store <2 x float> %v, ptr addrspace(8) %p
      %r = load <2 x float>, ptr addrspace(8) %p
      %r2 = fadd <2 x float> %r, <float 1.000000e+00, float 1.000000e+00>
      store <2 x float> %r2, ptr addrspace(8) %p
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  // No `feme.stage.input.load` at all: the read-back resolves directly
  // to the shadowed stored value, exactly like the plain-scalar and
  // dynamic-component cases above. No raw load/store of `@out_var` (or a
  // GEP into it) survives either.
  unsigned SawStore = 0;
  for (Instruction &I : instructions(F)) {
    if (auto *SI = dyn_cast<StoreInst>(&I))
      EXPECT_FALSE(isa<GlobalVariable>(SI->getPointerOperand()));
    if (auto *LI = dyn_cast<LoadInst>(&I))
      EXPECT_FALSE(isa<GlobalVariable>(LI->getPointerOperand()));
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind))
      continue;
    EXPECT_NE(Kind, StageOpKind::InputLoad);
    if (Kind == StageOpKind::OutputStore) {
      ++SawStore;
      // `Row` (operand 1) is genuinely dynamic -- the real target row,
      // not folded into a constant `0` -- for every lane's own store
      // (the `vec2` element is decomposed into one `OutputStore` per
      // lane, each sharing the same dynamic `Row`). `Component`
      // (operand 2) is a plain constant lane index (`0` or `1`), not
      // itself dynamic: the whole row is dynamically selected, but each
      // lane within it is still enumerated at compile time, the
      // opposite of `OutputReadBackResolvesThroughDynamicComponentByte
      // GEP` above (constant `Row`, dynamic `Component`).
      EXPECT_FALSE(isa<Constant>(CI->getArgOperand(1)));
      EXPECT_TRUE(isa<ConstantInt>(CI->getArgOperand(2)));
    }
  }
  // Two top-level (store, read-back-modify-store) writes, each split
  // into one `OutputStore` per `vec2` lane.
  EXPECT_EQ(SawStore, 4u);
}

/// (Roadmap H4a) A SPIR-V `TessellationControl` entry point with no
/// `OpControlBarrier` (`llvm.spv.group.memory.barrier.with.group.sync`) at
/// all needs no splitting: `canonicalizeSPIRVHullStage` treats the whole
/// body as the control-point phase.
TEST(CanonicalizeStageTest, HullStageWithNoBarrierIsNotSplit) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_out_pos = external addrspace(8) global <4 x float>, !spirv.Decorations !0
    @gl_in_pos = external addrspace(7) constant <4 x float>, !spirv.Decorations !1
    define void @main() #0 {
      %v = load <4 x float>, ptr addrspace(7) @gl_in_pos
      store <4 x float> %v, ptr addrspace(8) @gl_out_pos
      ret void
    }
    attributes #0 = { "feme.shader.stage"="hull" }
    !0 = !{!2}
    !1 = !{!2}
    !2 = !{i32 11, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  EXPECT_TRUE(M->getFunction("main"));
  EXPECT_FALSE(M->getFunction("main.patchconstant"));
  std::optional<EntrySignature> Sig =
      dxil::getEntrySignature(*M->getFunction("main"));
  ASSERT_TRUE(Sig.has_value());
  EXPECT_EQ(Sig->Elements.size(), 2u);
}

/// (Roadmap ENV5(a)(4)) A `Patch`-decorated output global carrying its
/// own non-`poison` SPIR-V initializer (`dEQP-VK.spirv_assembly.
/// instruction.spirv1p4.entrypoint.tess_con_*entry_point`'s own real
/// shape: a fixed tessellation factor the whole patch always uses) with
/// *no* store to it anywhere -- unlike `HullStageWithNoBarrierIsNotSplit`
/// above, which has no `Patch`-decorated global at all, this still needs
/// a `<entry>.patchconstant` sibling to exist (even though trivially
/// empty, since the global's own initializer already supplies the only
/// patch-constant value this entry produces) -- `compileAndValidateStages`
/// (GraphicsPipeline.cpp) unconditionally expects one whenever the module
/// declares a Hull stage at all.
TEST(CanonicalizeStageTest,
     HullStageWithInitializerOnlyPatchOutputStillGetsPatchConstantSibling) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_TessLevelOuter = addrspace(8) global [4 x float] [float 1.0, float 1.0, float 1.0, float 1.0], !spirv.Decorations !0
    @gl_out_pos = external addrspace(8) global <4 x float>, !spirv.Decorations !3
    @gl_in_pos = external addrspace(7) constant <4 x float>, !spirv.Decorations !4
    define void @main() #0 {
      %v = load <4 x float>, ptr addrspace(7) @gl_in_pos
      store <4 x float> %v, ptr addrspace(8) @gl_out_pos
      ret void
    }
    attributes #0 = { "feme.shader.stage"="hull" }
    !0 = !{!1}
    !1 = !{i32 11, i32 11}
    !3 = !{!2}
    !4 = !{!2}
    !2 = !{i32 11, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *ControlPoint = M->getFunction("main");
  Function *PatchConstant = M->getFunction("main.patchconstant");
  ASSERT_TRUE(ControlPoint);
  ASSERT_TRUE(PatchConstant);

  // The control-point phase keeps its own real (non-patch) work, since
  // this is the mixed-frequency shape (a genuine vertex-frequency write,
  // plus a patch output supplied solely by its own initializer).
  std::optional<EntrySignature> CPSig = dxil::getEntrySignature(*ControlPoint);
  ASSERT_TRUE(CPSig.has_value());
  EXPECT_EQ(CPSig->Elements.size(), 2u);
}

/// (Roadmap L485) `splitBarrierlessTessellationControlEntry`'s
/// `.patchconstant` clone is named from `F.getName()` -- `F`'s own bare
/// LLVM symbol. For a single-entry module (every other Hull test in this
/// file) that symbol is always literally "main", so the clone lands on
/// "main.patchconstant" either way. It is not always "main" in a
/// combined, multi-entry-point SPIR-V module sharing one `pName` across
/// stages (CTS's own `dEQP-VK.spirv_assembly.instruction.graphics.module.
/// same_module_tessc_tesse*`, `createCombinedModule`'s shape): SPIR-V
/// deserialization disambiguates every entry but the first sharing a
/// given `OpEntryPoint` Name onto a distinct LLVM symbol (here `@main_8`,
/// simulating a Hull entry disambiguated behind an earlier Vertex
/// `@main`), stamping the true, pre-disambiguation `OpEntryPoint` Name
/// onto a `feme.entry.name` attribute instead. `compileAndValidateStages`
/// (`GraphicsPipeline.cpp`) only ever looks the patch-constant clone up
/// by `<pName>.patchconstant` (`"main.patchconstant"` here) via
/// `findFunctionByEntryPointName`, never by `F`'s own, possibly-
/// disambiguated LLVM symbol -- so a clone named (and, before this row's
/// fix, entry-name-attributed) "main_8.patchconstant" was never
/// findable at all, producing a spurious "no hull entry point named
/// 'main.patchconstant'" diagnostic even though the clone existed and
/// was otherwise entirely correct. The clone's own `feme.entry.name`
/// must instead be derived from `F`'s own *entry point* name (`getEntry
/// PointName`, "main"), not `F`'s LLVM symbol, so the lookup always
/// succeeds regardless of whether disambiguation ever touched `F`'s own
/// symbol.
TEST(CanonicalizeStageTest,
    PatchConstantCloneIsFindableByEntryPointNameEvenWhenHullSymbolIsDisambiguated) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_TessLevelOuter = addrspace(8) global [4 x float] [float 1.0, float 1.0, float 1.0, float 1.0], !spirv.Decorations !0
    @gl_out_pos = external addrspace(8) global <4 x float>, !spirv.Decorations !3
    @gl_in_pos = external addrspace(7) constant <4 x float>, !spirv.Decorations !4
    define void @main_8() #0 {
      %v = load <4 x float>, ptr addrspace(7) @gl_in_pos
      store <4 x float> %v, ptr addrspace(8) @gl_out_pos
      ret void
    }
    attributes #0 = { "feme.shader.stage"="hull" "feme.entry.name"="main" }
    !0 = !{!1}
    !1 = !{i32 11, i32 11}
    !3 = !{!2}
    !4 = !{!2}
    !2 = !{i32 11, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));

  // The clone's own LLVM symbol is still derived from `F`'s own
  // (disambiguated) one, exactly as before this row's fix.
  EXPECT_TRUE(M->getFunction("main_8.patchconstant"));
  // What changed: it must also be findable by its *entry point* name,
  // the only way `compileAndValidateStages` ever looks it up.
  Function *PatchConstant =
      findFunctionByEntryPointName(*M, "main.patchconstant", ShaderStage::Hull);
  ASSERT_TRUE(PatchConstant);
  EXPECT_EQ(PatchConstant, M->getFunction("main_8.patchconstant"));
  EXPECT_EQ(getEntryPointName(*PatchConstant), "main.patchconstant");
}

/// `splitBarrierlessTessellationControlEntry` above) must not miss a
/// genuine per-vertex output written through a *dynamic* vertex index --
/// `out_color[gl_InvocationID] = ...`, the shape
/// `ThreadsDynamicVertexIndexIntoOutputStore` above already covers for
/// `resolveStageIOAccess`'s own store-rewriting, and every real GLSL
/// tessellation-control shader's own `out_color[]`/`gl_out[]` write --
/// alongside a `Patch`-decorated tessellation-factor write, with no
/// group-sync barrier separating them (legal: neither invocation's write
/// here ever depends on another's). Before this row's own fix,
/// `isPatchConstantOnlyEntry` (this scan's own predecessor) resolved a
/// store's target purely via `getStageIOBaseAndOffset` (constant-offset
/// only), so this dynamically-indexed store was invisible to it: the scan
/// only ever saw the `TessLevelOuter` write, wrongly concluded the whole
/// entry was patch-constant-only, and cloned the *entire* body --
/// dynamically-indexed per-vertex store included -- into a new
/// `.patchconstant` function, where `classifySPIRVElement`'s
/// `HullPatchConstant`-phase branch misclassifies that non-`patch`-
/// decorated store as a captured-value read-back (`Direction::Input`,
/// never a store): the exact gap
/// `GraphicsPipelineTest.AcceptsTessellationControlBarrierlessDynamic
/// VertexIndexedMixedStoreSource` reproduces end to end via
/// `PatchConstantWrapper.cpp`'s own "masked output store references an
/// unknown patch-output signature element" error. Now that
/// `classifyTessControlOutputs` also resolves a dynamically-indexed store
/// via `getStageIOGlobal`, it correctly sees both the patch- and
/// non-patch-frequency writes: `splitBarrierlessTessellationControlEntry`
/// recognizes this as a genuine mix and splits it via
/// `pruneStageIOStoresByFrequency`, producing a real, correctly-pruned
/// `.patchconstant` sibling (only the `TessLevelOuter` write survives in
/// it, as a `PatchOutput` signature element) with the original `main`
/// pruned down to only its own `out_color` write (an ordinary `Output`
/// element, its `TessLevelOuter` write removed).
/// (Roadmap L217) `pruneStageIOStoresByFrequency`'s own dead-input-load
/// sweep (`pruneDeadStageInputLoads`) must remove a `feme.stage.input.
/// load` call that becomes genuinely unused once its own only consumer's
/// store is pruned from a clone -- the real gap behind every `dEQP-VK.
/// spirv_assembly.instruction.graphics.float16.opvectorshuffle.*_tessc`
/// case's own `feme-cpu-wrap-patch-constant: input load refers to an
/// unknown signature element` failure (`GraphicsPipelineTest.Accepts
/// TessellationControlBarrierlessMixedStoreThroughHelper` reproduces the
/// full, real, helper-function-mediated shape end to end; this test
/// isolates the same-function case `pruneDeadStageInputLoads` itself
/// covers). Before this row's own fix, `pruneStageIOStoresByFrequency`
/// only ever erased the pruned store itself, deliberately leaving
/// whatever fed its `value` operand behind as ordinary dead code (see
/// this function's own header comment) -- correct for a plain arithmetic
/// chain, but not for a `feme.stage.input.load` call, which is not
/// `readnone` (no stage op carries any function attributes) and so is
/// never swept up by ordinary DCE, yet still has to resolve against its
/// own clone's differently-scoped signature later.
TEST(CanonicalizeStageTest,
    NoBarrierMixedFrequencyEntryPrunesDeadInputLoadFromPatchConstantClone) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @in_color = external addrspace(7) constant <4 x float>, !spirv.Decorations !0
    @out_color = external addrspace(8) global <4 x float>, !spirv.Decorations !1
    @tess_outer = external addrspace(8) global [4 x float], !spirv.Decorations !2
    define void @main() #0 {
      %v = load <4 x float>, ptr addrspace(7) @in_color
      store <4 x float> %v, ptr addrspace(8) @out_color
      %tp = getelementptr inbounds [4 x float], ptr addrspace(8) @tess_outer, i32 0, i32 0
      store float 4.000000e+00, ptr addrspace(8) %tp
      ret void
    }
    attributes #0 = { "feme.shader.stage"="hull" }
    !0 = !{!3}
    !1 = !{!4}
    !2 = !{!5}
    !3 = !{i32 30, i32 1}
    !4 = !{i32 30, i32 0}
    !5 = !{i32 11, i32 11}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));

  Function *ControlPoint = M->getFunction("main");
  Function *PatchConstant = M->getFunction("main.patchconstant");
  ASSERT_TRUE(ControlPoint);
  ASSERT_TRUE(PatchConstant);

  auto countInputLoads = [](Function &Fn) {
    unsigned Count = 0;
    for (Instruction &I : instructions(Fn)) {
      auto *CI = dyn_cast<CallInst>(&I);
      StageOpKind Kind;
      if (CI && isStageOpCall(*CI, &Kind) && Kind == StageOpKind::InputLoad)
        ++Count;
    }
    return Count;
  };

  // The control-point phase keeps its own live `in_color` read (still
  // feeding its own surviving `out_color` store) -- one
  // `feme.stage.input.load` per vector component.
  EXPECT_EQ(countInputLoads(*ControlPoint), 4u);
  // The patch-constant phase's own copy of that same read is now
  // genuinely dead (its only consumer, the `out_color` store, was pruned
  // from this clone) -- and, unlike an ordinary dead arithmetic chain,
  // must not be left behind for `PatchConstantWrapper.cpp` to trip over.
  EXPECT_EQ(countInputLoads(*PatchConstant), 0u);

  std::optional<EntrySignature> PCSig = dxil::getEntrySignature(*PatchConstant);
  ASSERT_TRUE(PCSig.has_value());
  ASSERT_EQ(PCSig->Elements.size(), 1u);
  EXPECT_EQ(PCSig->Elements[0].Direction, SignatureDirection::PatchOutput);
}

TEST(
    CanonicalizeStageTest,
    NoBarrierMixedFrequencyEntryWithDynamicVertexIndexedStoreIsSplitAndPruned) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @out_color = external addrspace(8) global [3 x <4 x float>], !spirv.Decorations !0
    @tess_outer = external addrspace(8) global [4 x float], !spirv.Decorations !1
    define void @main(i32 %i, <4 x float> %v) #0 {
      %tp = getelementptr inbounds [4 x float], ptr addrspace(8) @tess_outer, i32 0, i32 0
      store float 4.000000e+00, ptr addrspace(8) %tp
      %cp = getelementptr inbounds [3 x <4 x float>], ptr addrspace(8) @out_color, i32 0, i32 %i
      store <4 x float> %v, ptr addrspace(8) %cp
      ret void
    }
    attributes #0 = { "feme.shader.stage"="hull" }
    !0 = !{!2}
    !1 = !{!3}
    !2 = !{i32 30, i32 0}
    !3 = !{i32 11, i32 11}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));

  Function *ControlPoint = M->getFunction("main");
  Function *PatchConstant = M->getFunction("main.patchconstant");
  ASSERT_TRUE(ControlPoint);
  ASSERT_TRUE(PatchConstant);

  // The control-point phase keeps only its own `out_color` write --
  // its own `TessLevelOuter` store is pruned away.
  std::optional<EntrySignature> CPSig = dxil::getEntrySignature(*ControlPoint);
  ASSERT_TRUE(CPSig.has_value());
  ASSERT_EQ(CPSig->Elements.size(), 1u);
  EXPECT_EQ(CPSig->Elements[0].Direction, SignatureDirection::Output);
  EXPECT_EQ(CPSig->Elements[0].Location, 0u);

  // The patch-constant phase keeps only its own `TessLevelOuter` write --
  // its own (dynamically-vertex-indexed) `out_color` store is pruned
  // away.
  std::optional<EntrySignature> PCSig = dxil::getEntrySignature(*PatchConstant);
  ASSERT_TRUE(PCSig.has_value());
  ASSERT_EQ(PCSig->Elements.size(), 1u);
  EXPECT_EQ(PCSig->Elements[0].Direction, SignatureDirection::PatchOutput);
  EXPECT_EQ(PCSig->Elements[0].SystemValue,
            SignatureSystemValue::TessFactorEdge);
}

/// (Roadmap L216) A genuine GLSL/SPIR-V `patch out` variable may be
/// legally read back within the *same* invocation that just wrote it --
/// only a *different* invocation's own write is undefined without a
/// group-sync barrier -- and `dEQP-VK.tessellation.tess_io.max_in_out`'s
/// own TCS-side self-check shaders do exactly this: write a patch output,
/// then immediately compare it against the value just stored, feeding the
/// result into an ordinary per-vertex output write. Before this row's own
/// fix, `pruneStageIOStoresByFrequency` erased the patch-frequency store
/// from the control-point clone (as shape (3) above requires) but left
/// the same-invocation read-back load behind untouched -- that load's
/// target global was never written in this clone anymore, so it silently
/// read whatever was left over instead of the value the vertex-frequency
/// output actually depends on (100% failure, all ten
/// `tess_io.max_in_out.*.tcs_patch_writes_reads_*` permutations, found via
/// a from-scratch IR trace after ruling out every tessellator-geometry and
/// `gl_TessCoord` theory prior sessions had carried forward). Now that the
/// pruned store's value is forwarded to every dominated load of the exact
/// same pointer before the store itself is erased, the control-point
/// clone's own vertex-frequency output store keeps depending on the real,
/// just-written value instead of an uninitialized read of a global this
/// clone no longer writes at all.
TEST(CanonicalizeStageTest,
    NoBarrierMixedFrequencyEntryForwardsSameInvocationPatchReadBack) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @patch_val = external addrspace(8) global float, !spirv.Decorations !0
    @tess_outer = external addrspace(8) global [4 x float], !spirv.Decorations !1
    @out_color = external addrspace(8) global float, !spirv.Decorations !2
    define void @main() #0 {
      store float 4.000000e+00, ptr addrspace(8) @patch_val
      %tp = getelementptr inbounds [4 x float], ptr addrspace(8) @tess_outer, i32 0, i32 0
      store float 4.000000e+00, ptr addrspace(8) %tp
      %rb = load float, ptr addrspace(8) @patch_val
      store float %rb, ptr addrspace(8) @out_color
      ret void
    }
    attributes #0 = { "feme.shader.stage"="hull" }
    !0 = !{!4, !5}
    !1 = !{!6}
    !2 = !{!7}
    !4 = !{i32 30, i32 0}
    !5 = !{i32 15}
    !6 = !{i32 11, i32 11}
    !7 = !{i32 30, i32 1}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));

  Function *ControlPoint = M->getFunction("main");
  Function *PatchConstant = M->getFunction("main.patchconstant");
  ASSERT_TRUE(ControlPoint);
  ASSERT_TRUE(PatchConstant);

  // No dangling read of the now-unwritten `patch_val` global survives in
  // the control-point clone -- neither as a raw `LoadInst` nor as a
  // `feme.stage.input.load` stage-op call: the store that used to feed it
  // was forwarded directly into the `out_color` store's own value, then
  // erased, and constant-folding the compare made the erstwhile load
  // itself unnecessary too.
  for (Instruction &I : instructions(*ControlPoint)) {
    if (auto *LI = dyn_cast<LoadInst>(&I))
      ASSERT_NE(LI->getPointerOperand(), M->getNamedGlobal("patch_val"));
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (CI && isStageOpCall(*CI, &Kind))
      ASSERT_NE(Kind, StageOpKind::InputLoad);
  }

  // The control-point phase keeps only its own `out_color` write, whose
  // stored value is the forwarded constant the (now-erased) `patch_val`
  // store fed it -- not a load of anything.
  std::optional<EntrySignature> CPSig = dxil::getEntrySignature(*ControlPoint);
  ASSERT_TRUE(CPSig.has_value());
  ASSERT_EQ(CPSig->Elements.size(), 1u);
  EXPECT_EQ(CPSig->Elements[0].Direction, SignatureDirection::Output);
  EXPECT_EQ(CPSig->Elements[0].Location, 1u);
  CallInst *OutColorStore = nullptr;
  for (Instruction &I : instructions(*ControlPoint)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (CI && isStageOpCall(*CI, &Kind) && Kind == StageOpKind::OutputStore)
      OutColorStore = CI;
  }
  ASSERT_TRUE(OutColorStore);
  auto *Stored = dyn_cast<ConstantFP>(OutColorStore->getArgOperand(3));
  ASSERT_TRUE(Stored);
  EXPECT_TRUE(Stored->isExactlyValue(4.0));

  // The patch-constant phase keeps both patch-frequency writes (the
  // user-defined `patch_val` and the built-in `TessLevelOuter`).
  std::optional<EntrySignature> PCSig = dxil::getEntrySignature(*PatchConstant);
  ASSERT_TRUE(PCSig.has_value());
  ASSERT_EQ(PCSig->Elements.size(), 2u);
  EXPECT_EQ(PCSig->Elements[0].Direction, SignatureDirection::PatchOutput);
  EXPECT_EQ(PCSig->Elements[0].Location, 0u);
  EXPECT_EQ(PCSig->Elements[1].Direction, SignatureDirection::PatchOutput);
  EXPECT_EQ(PCSig->Elements[1].SystemValue,
            SignatureSystemValue::TessFactorEdge);
}

/// (Roadmap H121) `classifyTessControlOutputStoreFrequency`'s own
/// per-store scan must recognize a store into a user-defined,
/// `patch`-qualified interface-block member (e.g. GLSL's own `patch out
/// TheBlock { ... } tcBlock;`, decorated as a genuine multi-member
/// `feme.spirv.MemberDecorations` block same as `RecognizesInterfaceBlock
/// PerMemberByteOffsetAccess` above, but with every member's own
/// decoration list carrying `Patch` too) as patch-frequency, not
/// unconditionally vertex-frequency. Before this row's own fix, *any*
/// store into *any* interface-block member (`GV->getMetadata("feme.spirv.
/// MemberDecorations")` non-null) was hard-coded `false` regardless of
/// its own `Patch` decoration -- correct for a builtin, always-per-vertex
/// block like `gl_PerVertex` (which never carries `Patch`), but wrong for
/// a genuine user-defined `patch out` block, whose every member is always
/// `Patch`-decorated (GLSL only lets `patch` qualify a whole block, never
/// one of its members). With only `gl_TessLevelOuter`'s own bare-global
/// write also patch-frequency, `classifyTessControlOutputs` used to see
/// this as a "genuine mix" (`SawPatchOutput && SawNonPatchOutput`, when
/// it is really patch-output-only) and `pruneStageIOStoresByFrequency`
/// then wrongly erased the whole block's own store from the
/// `.patchconstant` clone -- producing a `PatchConstant`-direction
/// `EntrySignature` missing the block's own elements entirely (root cause
/// of the real `dEQP-VK.tessellation.user_defined_io.per_patch_block.*`
/// CTS group's own `vkQueueSubmit`-time `VK_ERROR_INITIALIZATION_FAILED`,
/// `"patch-constant output -> domain stage patch input: element 0 has no
/// matching producer element"`). Now that the block-member case checks
/// its own `Patch` decoration same as a bare global does,
/// `classifyTessControlOutputs` correctly sees this as patch-output-only
/// (roadmap H4f's "shape (2)"), and the block's own store survives,
/// undropped, in the `.patchconstant` clone as a real `PatchOutput`
/// signature element.
TEST(CanonicalizeStageTest,
    NoBarrierPatchBlockMemberStoreIsClassifiedAsPatchFrequency) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @tess_outer = external addrspace(8) global [4 x float], !spirv.Decorations !0
    @tcBlock = external addrspace(8) global { float, float }, !spirv.Decorations !1, !feme.spirv.MemberDecorations !2
    define void @main() #0 {
      %tp = getelementptr inbounds [4 x float], ptr addrspace(8) @tess_outer, i32 0, i32 0
      store float 4.000000e+00, ptr addrspace(8) %tp
      store float 1.000000e+00, ptr addrspace(8) @tcBlock
      %bp = getelementptr inbounds nuw i8, ptr addrspace(8) @tcBlock, i64 4
      store float 2.000000e+00, ptr addrspace(8) %bp
      ret void
    }
    attributes #0 = { "feme.shader.stage"="hull" }
    !0 = !{!3}
    !1 = !{!4}
    !2 = !{!5, !6}
    !3 = !{i32 11, i32 11}
    !4 = !{i32 30, i32 0}
    !5 = !{i32 0, !7}
    !6 = !{i32 1, !8}
    !7 = !{!9}
    !8 = !{!9}
    !9 = !{i32 15}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));

  // Purely patch-constant (H4f's "shape (2)"): the whole body moves to a
  // new `.patchconstant` clone, and `main` itself is left an empty,
  // signature-less control-point phase.
  Function *ControlPoint = M->getFunction("main");
  Function *PatchConstant = M->getFunction("main.patchconstant");
  ASSERT_TRUE(ControlPoint);
  ASSERT_TRUE(PatchConstant);
  EXPECT_FALSE(dxil::getEntrySignature(*ControlPoint).has_value());

  std::optional<EntrySignature> PCSig = dxil::getEntrySignature(*PatchConstant);
  ASSERT_TRUE(PCSig.has_value());
  ASSERT_EQ(PCSig->Elements.size(), 3u);
  // `gl_TessLevelOuter`'s own bare-global write is discovered first (it's
  // the first store in `main`'s body), so it claims element ID 0; `tcBlock`'s
  // two members are discovered next and claim IDs 1/2. (Roadmap L339 widened
  // this phase's address-space-8 default classification from unconditional
  // `Input` to genuine `Output`, which moved `tcBlock`'s *coarse*,
  // block-level discovery-order bucket from `InputGlobals` to
  // `OutputGlobals` -- `tess_outer` was already bucketed `OutputGlobals` via
  // `isPatchOutputDecoration`'s `BuiltIn` check, so both now share one
  // discovery-order-sorted pass instead of `tcBlock` being processed in an
  // earlier, separate `InputGlobals` pass. Each element's actual
  // `SignatureDirection`/`Location`/`SystemValue` is unaffected: `tcBlock`'s
  // members still get their final `PatchOutput` direction from their own
  // per-member `Patch` decoration in `addElement`, independent of which
  // bucket the block was coarsely sorted into.)
  EXPECT_EQ(PCSig->Elements[0].Direction, SignatureDirection::PatchOutput);
  EXPECT_EQ(PCSig->Elements[0].SystemValue,
            SignatureSystemValue::TessFactorEdge);
  // `tcBlock`'s own two members both survive, undropped, as ordinary
  // `PatchOutput` elements -- before this row's own fix, they were wrongly
  // classified as vertex-frequency and pruned away entirely.
  EXPECT_EQ(PCSig->Elements[1].Direction, SignatureDirection::PatchOutput);
  EXPECT_EQ(PCSig->Elements[1].Location, 0u);
  EXPECT_EQ(PCSig->Elements[2].Direction, SignatureDirection::PatchOutput);
  EXPECT_EQ(PCSig->Elements[2].Location, 1u);
}

/// (Roadmap H4a) The real shape a GLSL tessellation-control shader's
/// SPIR-V compiles to: one entry point writing its per-vertex outputs,
/// then an `OpControlBarrier`, then the `Patch`-decorated tessellation-
/// factor/patch-constant writes. `canonicalizeSPIRVHullStage` must split
/// this into FeMe's two separately compiled phases -- the control-point
/// phase (`HullWrapperPass`'s ABI) keeping the pre-barrier code under the
/// original name, and a new `<name>.patchconstant` function (
/// `PatchConstantWrapperPass`'s ABI) cloned from the post-barrier code --
/// discriminated by `feme::cpu::isPatchConstantPhase`'s
/// `SignatureDirection::PatchOutput` test.
TEST(CanonicalizeStageTest, SplitsHullEntryAtGroupSyncBarrier) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_out_pos = external addrspace(8) global <4 x float>, !spirv.Decorations !0
    @gl_in_pos = external addrspace(7) constant <4 x float>, !spirv.Decorations !1
    @gl_TessLevelOuter = external addrspace(8) global [4 x float], !spirv.Decorations !3
    define void @main() #0 {
      %v = load <4 x float>, ptr addrspace(7) @gl_in_pos
      store <4 x float> %v, ptr addrspace(8) @gl_out_pos
      call void @llvm.spv.group.memory.barrier.with.group.sync()
      store float 1.000000e+00, ptr addrspace(8) @gl_TessLevelOuter
      ret void
    }
    declare void @llvm.spv.group.memory.barrier.with.group.sync()
    attributes #0 = { "feme.shader.stage"="hull" }
    !0 = !{!2}
    !1 = !{!2}
    !2 = !{i32 11, i32 0}
    !3 = !{!4}
    !4 = !{i32 11, i32 11}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));

  Function *ControlPoint = M->getFunction("main");
  Function *PatchConstant = M->getFunction("main.patchconstant");
  ASSERT_TRUE(ControlPoint);
  ASSERT_TRUE(PatchConstant);

  // The control-point phase keeps only the pre-barrier control-point
  // output; the barrier call itself is gone.
  std::optional<EntrySignature> CPSig = dxil::getEntrySignature(*ControlPoint);
  ASSERT_TRUE(CPSig.has_value());
  ASSERT_EQ(CPSig->Elements.size(), 2u);
  for (Instruction &I : instructions(ControlPoint))
    if (auto *CI = dyn_cast<CallInst>(&I))
      EXPECT_FALSE(CI->getCalledFunction() &&
                   CI->getCalledFunction()->getIntrinsicID() ==
                       Intrinsic::spv_group_memory_barrier_with_group_sync);

  // The patch-constant phase carries the `TessLevelOuter` write as a
  // `SignatureDirection::PatchOutput` element.
  std::optional<EntrySignature> PCSig = dxil::getEntrySignature(*PatchConstant);
  ASSERT_TRUE(PCSig.has_value());
  ASSERT_EQ(PCSig->Elements.size(), 1u);
  EXPECT_EQ(PCSig->Elements[0].Direction, SignatureDirection::PatchOutput);
  EXPECT_EQ(PCSig->Elements[0].SystemValue,
            SignatureSystemValue::TessFactorEdge);
}

TEST(CanonicalizeStageTest, GuardsBoundedPatchLocalMultiphasePrograms) {
  for (unsigned Mode = 0; Mode != 13; ++Mode) {
    SCOPED_TRACE(Mode);
    LLVMContext Ctx;
    bool SawError = false;
    Ctx.setDiagnosticHandlerCallBack(
        [](const DiagnosticInfo *DI, void *Context) {
          if (DI->getSeverity() == DS_Error)
            *static_cast<bool *>(Context) = true;
        },
        &SawError);
    StringRef Count = Mode == 5   ? "0"
                      : Mode == 6 ? "33"
                      : Mode == 8 ? "5"
                                  : "4";
    StringRef CountAttr =
        Mode == 7 ? "" : "\"feme.tessellation.output_control_points\"=\"";
    std::string Assembly =
        (Twine(R"(
      @id = external addrspace(7) constant i32, !spirv.Decorations !0
      @subgroup = external addrspace(7) constant i32, !spirv.Decorations !4
      @member_id = external addrspace(7) constant {i32}, !feme.spirv.MemberDecorations !6
      @out = external addrspace(8) global [4 x float], !spirv.Decorations !2
      @external = external global i32
      define void @main() #0 {
      entry:
        %id = load i32, ptr addrspace(7) @id
        %cond = icmp eq i32 %id, 0
        %out = getelementptr [4 x float], ptr addrspace(8) @out, i32 0, i32 %id
        store float 1.0, ptr addrspace(8) %out
        call void @_Z22__spirv_ControlBarrieriii(i32 2, i32 2, i32 4104)
    )") +
         (Mode == 1    ? "br i1 %cond, label %done, label %second\n"
          : Mode == 11 ? "br i1 %cond, label %left, label %right\n"
                         "left:\nbr label %second\n"
                         "right:\nbr label %second\n"
                       : "br label %second\n") +
         "second:\n" + (Mode == 3 ? "store i32 1, ptr @external\n" : "") +
         (Mode == 4 ? "%sg = load i32, ptr addrspace(7) @subgroup\n" : "") +
         (Mode == 10 ? "%size = call i32 @llvm.spv.subgroup.size()\n" : "") +
         (Mode == 12 ? "%member = load i32, ptr addrspace(7) @member_id\n"
                     : "") +
         "call void @_Z22__spirv_ControlBarrieriii(i32 " +
         (Mode == 9 ? "3" : "2") + R"(, i32 2, i32 4104)
        store float 2.0, ptr addrspace(8) %out
    )" +
         (Mode == 2    ? "br i1 %cond, label %second, label %done\n"
          : Mode == 11 ? "switch i32 %id, label %done "
                         "[i32 0, label %left i32 1, label %right]\n"
                       : "br label %done\n") +
         R"(
      done:
        ret void
      }
      declare void @_Z22__spirv_ControlBarrieriii(i32, i32, i32)
      declare i32 @llvm.spv.subgroup.size()
      attributes #0 = { "feme.shader.stage"="hull"
    )" + CountAttr +
         (Mode == 7 ? "" : Count) + (Mode == 7 ? "" : "\"") + R"( }
      !0 = !{!1}
      !1 = !{i32 11, i32 8}
      !2 = !{!3}
      !3 = !{i32 30, i32 0}
      !4 = !{!5}
      !5 = !{i32 11, i32 36}
      !6 = !{!7}
      !7 = !{i32 0, !0}
    )")
            .str();
    auto M = parseIR(Ctx, Assembly);
    ASSERT_TRUE(M);
    if (Mode == 0) {
      DIBuilder Debug(*M);
      auto *File = Debug.createFile("patch.glsl", ".");
      Debug.createCompileUnit(dwarf::DW_LANG_C99, File, "FeMe", false, "", 0);
      auto *SP = Debug.createFunction(
          File, "main", "main", File, 1,
          Debug.createSubroutineType(Debug.getOrCreateTypeArray({})), 1,
          DINode::FlagZero, DISubprogram::SPFlagDefinition);
      M->getFunction("main")->setSubprogram(SP);
      for (Instruction &I : instructions(M->getFunction("main")))
        I.setDebugLoc(DILocation::get(Ctx, 1, 1, SP));
      Debug.finalize();
    }
    run(*M);
    EXPECT_EQ(SawError, Mode != 0);
    Function *Program = M->getFunction("main.patchconstant");
    EXPECT_EQ(Program != nullptr, Mode == 0);
    EXPECT_FALSE(verifyModule(*M, &errs()));
    if (Mode == 0) {
      ASSERT_NE(Program, nullptr);
      EXPECT_TRUE(
          Program->hasFnAttribute(getTessellationPatchProgramAttrName()));
      auto Sig = dxil::getEntrySignature(*Program);
      ASSERT_TRUE(Sig);
      EXPECT_TRUE(none_of(Sig->Elements, [](const SignatureElement &Elt) {
        return Elt.Direction == SignatureDirection::PatchOutput;
      }));
      EXPECT_EQ(M->getFunction("main")->getInstructionCount(), 1u);
      EXPECT_FALSE(run(*M));
      EXPECT_FALSE(verifyModule(*M, &errs()));
    }
  }
}

TEST(CanonicalizeStageTest, HoistsMatchingHullSelectionBarriers) {
  for (unsigned Mode = 0; Mode != 4; ++Mode) {
    SCOPED_TRACE(Mode);
    LLVMContext Ctx;
    bool SawError = false;
    Ctx.setDiagnosticHandlerCallBack(
        [](const DiagnosticInfo *DI, void *Context) {
          if (DI->getSeverity() == DS_Error)
            *static_cast<bool *>(Context) = true;
        },
        &SawError);
    StringRef Branch =
        Mode == 1 ? "switch i32 %choice, label %left [i32 0, label %right "
                    "i32 1, label %right]\n"
                  : "br i1 %cond, label %left, label %right\n";
    StringRef Prefix =
        Mode == 2 ? "store float 2.0, ptr addrspace(8) @gl_TessLevelOuter\n"
                  : "";
    StringRef RightSemantics = Mode == 3 ? "0" : "264";
    std::string Assembly = (Twine(R"(
      @gl_out_pos = external addrspace(8) global <4 x float>, !spirv.Decorations !0
      @gl_in_pos = external addrspace(7) constant <4 x float>, !spirv.Decorations !0
      @gl_TessLevelOuter = external addrspace(8) global [4 x float], !spirv.Decorations !2
      define void @main(i1 %cond, i32 %choice) #0 {
      entry:
        %v = load <4 x float>, ptr addrspace(7) @gl_in_pos
        store <4 x float> %v, ptr addrspace(8) @gl_out_pos
    )") + Branch + R"(
      left:
    )" + Prefix + R"(
        call void @_Z22__spirv_ControlBarrieriii(i32 2, i32 2, i32 264)
        br label %merge
      right:
        %value = fadd float 1.0, 1.0
        call void @_Z22__spirv_ControlBarrieriii(i32 2, i32 2, i32 )" +
                            RightSemantics + R"()
        br label %merge
      merge:
        %result = phi float [1.0, %left], [%value, %right]
        store float %result, ptr addrspace(8) @gl_TessLevelOuter
        ret void
      }
      declare void @_Z22__spirv_ControlBarrieriii(i32, i32, i32)
      attributes #0 = { "feme.shader.stage"="hull" }
      !0 = !{!1}
      !1 = !{i32 11, i32 0}
      !2 = !{!3}
      !3 = !{i32 11, i32 11}
    )")
                               .str();
    std::unique_ptr<Module> M = parseIR(Ctx, Assembly);
    ASSERT_TRUE(M);
    run(*M);
    bool CanHoist = Mode < 2;
    EXPECT_EQ(SawError, !CanHoist);
    EXPECT_EQ(M->getFunction("main.patchconstant") != nullptr, CanHoist);
    EXPECT_FALSE(verifyModule(*M, &errs()));
    unsigned Barriers = 0;
    for (Function &F : *M)
      for (Instruction &I : instructions(F))
        if (auto *CI = dyn_cast<CallInst>(&I))
          if (CI->getCalledFunction() && CI->getCalledFunction()->getName() ==
                                             "_Z22__spirv_ControlBarrieriii")
            ++Barriers;
    EXPECT_EQ(Barriers, CanHoist ? 0u : 2u);
  }
}

TEST(CanonicalizeStageTest, HoistsBarrierFromFiniteMemoryFreeHullLoop) {
  for (unsigned Mode = 0; Mode != 3; ++Mode) {
    SCOPED_TRACE(Mode);
    LLVMContext Ctx;
    bool SawError = false;
    Ctx.setDiagnosticHandlerCallBack(
        [](const DiagnosticInfo *DI, void *Context) {
          if (DI->getSeverity() == DS_Error)
            *static_cast<bool *>(Context) = true;
        },
        &SawError);
    StringRef InitialCount = Mode == 2 ? "%count" : "4";
    StringRef MemoryAccess =
        Mode == 1 ? "store float %sum, ptr addrspace(8) @gl_TessLevelOuter\n"
                  : "";
    std::string Assembly = (Twine(R"(
      @gl_out_pos = external addrspace(8) global <4 x float>, !spirv.Decorations !0
      @gl_in_pos = external addrspace(7) constant <4 x float>, !spirv.Decorations !0
      @gl_TessLevelOuter = external addrspace(8) global [4 x float], !spirv.Decorations !2
      define void @main(i32 %count) #0 {
      entry:
        %v = load <4 x float>, ptr addrspace(7) @gl_in_pos
        store <4 x float> %v, ptr addrspace(8) @gl_out_pos
        br label %loop
      loop:
        %i = phi i32 [)") + InitialCount +
                            R"(, %entry], [%next, %loop]
        %sum = phi float [0.0, %entry], [%added, %loop]
        call void @_Z22__spirv_ControlBarrieriii(i32 2, i32 2, i32 264)
    )" + MemoryAccess + R"(
        %subnormal = call i1 @llvm.is.fpclass.f32(float %sum, i32 144)
        %zero = call float @llvm.copysign.f32(float 0.0, float %sum)
        %clean = select i1 %subnormal, float %zero, float %sum
        %added = fadd float %clean, 1.0
        %next = sub i32 %i, 1
        %more = icmp sgt i32 %next, 0
        br i1 %more, label %loop, label %exit
      exit:
        store float %added, ptr addrspace(8) @gl_TessLevelOuter
        ret void
      }
      declare void @_Z22__spirv_ControlBarrieriii(i32, i32, i32)
      declare i1 @llvm.is.fpclass.f32(float, i32 immarg)
      declare float @llvm.copysign.f32(float, float)
      attributes #0 = { "feme.shader.stage"="hull" }
      !0 = !{!1}
      !1 = !{i32 11, i32 0}
      !2 = !{!3}
      !3 = !{i32 11, i32 11}
    )")
                               .str();
    std::unique_ptr<Module> M = parseIR(Ctx, Assembly);
    ASSERT_TRUE(M);
    run(*M);
    EXPECT_EQ(SawError, Mode != 0);
    EXPECT_EQ(M->getFunction("main.patchconstant") != nullptr, Mode == 0);
    EXPECT_FALSE(verifyModule(*M, &errs()));
  }
}

/// (Roadmap H4b) A genuine MLIR-imported SPIR-V module's own
/// `spirv.ControlBarrier` does not lower to the
/// `llvm.spv.group.memory.barrier.with.group.sync` intrinsic the test
/// above uses -- MLIR upstream's own `ControlBarrierPattern`
/// (`mlir/lib/Conversion/SPIRVToLLVM/SPIRVToLLVM.cpp`) instead lowers it
/// to a call to the mangled external declaration
/// `_Z22__spirv_ControlBarrieriii` (`__spirv_ControlBarrier(int, int,
/// int)`). `isSPIRVGroupSyncBarrier` must recognize this call shape too,
/// or a real SPIR-V-imported tessellation-control module's own group sync
/// would never split into a control-point/patch-constant phase pair at
/// all -- this is the same source shape as
/// `SplitsHullEntryAtGroupSyncBarrier` above, but with the barrier call
/// replaced by the mangled-name form instead of the intrinsic.
TEST(CanonicalizeStageTest, SplitsHullEntryAtMangledSPIRVControlBarrierCall) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_out_pos = external addrspace(8) global <4 x float>, !spirv.Decorations !0
    @gl_in_pos = external addrspace(7) constant <4 x float>, !spirv.Decorations !1
    @gl_TessLevelOuter = external addrspace(8) global [4 x float], !spirv.Decorations !3
    define void @main() #0 {
      %v = load <4 x float>, ptr addrspace(7) @gl_in_pos
      store <4 x float> %v, ptr addrspace(8) @gl_out_pos
      call void @_Z22__spirv_ControlBarrieriii(i32 2, i32 2, i32 264)
      store float 1.000000e+00, ptr addrspace(8) @gl_TessLevelOuter
      ret void
    }
    declare void @_Z22__spirv_ControlBarrieriii(i32, i32, i32)
    attributes #0 = { "feme.shader.stage"="hull" }
    !0 = !{!2}
    !1 = !{!2}
    !2 = !{i32 11, i32 0}
    !3 = !{!4}
    !4 = !{i32 11, i32 11}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));

  Function *ControlPoint = M->getFunction("main");
  Function *PatchConstant = M->getFunction("main.patchconstant");
  ASSERT_TRUE(ControlPoint);
  ASSERT_TRUE(PatchConstant);

  // The control-point phase keeps only the pre-barrier control-point
  // output; the barrier call itself is gone.
  std::optional<EntrySignature> CPSig = dxil::getEntrySignature(*ControlPoint);
  ASSERT_TRUE(CPSig.has_value());
  ASSERT_EQ(CPSig->Elements.size(), 2u);
  for (Instruction &I : instructions(ControlPoint))
    if (auto *CI = dyn_cast<CallInst>(&I))
      EXPECT_FALSE(CI->getCalledFunction() &&
                   CI->getCalledFunction()->getName() ==
                       "_Z22__spirv_ControlBarrieriii");

  // The patch-constant phase carries the `TessLevelOuter` write as a
  // `SignatureDirection::PatchOutput` element.
  std::optional<EntrySignature> PCSig = dxil::getEntrySignature(*PatchConstant);
  ASSERT_TRUE(PCSig.has_value());
  ASSERT_EQ(PCSig->Elements.size(), 1u);
  EXPECT_EQ(PCSig->Elements[0].Direction, SignatureDirection::PatchOutput);
  EXPECT_EQ(PCSig->Elements[0].SystemValue,
            SignatureSystemValue::TessFactorEdge);
}

/// (Roadmap H13b) A patch-constant phase reading a per-control-point
/// builtin -- `gl_in[i].gl_Position`/`gl_ClipDistance`/`gl_CullDistance`,
/// each a real array indexed by control point, not the single, current-
/// invocation-implicit scalar `OutputControlPointID` is -- must classify
/// that read as `FromInputPatch` (routed through `PatchConstantWrapper
/// .cpp`'s generic `lowerPatchConstantInputLoad`, not the narrow, two-case
/// `lowerPatchConstantSystemValue`) exactly like an ordinary varying,
/// despite carrying a `SystemValue` of its own (these builtins have no
/// `Location`). `OutputControlPointID` remains the one system value this
/// phase reads that is *not* `FromInputPatch` -- verified alongside, to
/// pin the boundary this fix drew precisely.
TEST(CanonicalizeStageTest,
     PatchConstantPhaseMarksPositionAndClipDistanceFromInputPatch) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_in_pos = external addrspace(7) constant <4 x float>, !spirv.Decorations !0
    @gl_in_clip = external addrspace(7) constant [1 x float], !spirv.Decorations !1
    @gl_InvocationID = external addrspace(7) constant i32, !spirv.Decorations !2
    @gl_TessLevelOuter = external addrspace(8) global [4 x float], !spirv.Decorations !3
    define void @main() #0 {
      call void @llvm.spv.group.memory.barrier.with.group.sync()
      %pos = load <4 x float>, ptr addrspace(7) @gl_in_pos
      %clip = load [1 x float], ptr addrspace(7) @gl_in_clip
      %id = load i32, ptr addrspace(7) @gl_InvocationID
      %x = extractelement <4 x float> %pos, i32 0
      %c = extractvalue [1 x float] %clip, 0
      %sum = fadd float %x, %c
      %idf = uitofp i32 %id to float
      %total = fadd float %sum, %idf
      store float %total, ptr addrspace(8) @gl_TessLevelOuter
      ret void
    }
    declare void @llvm.spv.group.memory.barrier.with.group.sync()
    attributes #0 = { "feme.shader.stage"="hull" }
    !0 = !{!4}
    !1 = !{!5}
    !2 = !{!6}
    !3 = !{!7}
    !4 = !{i32 11, i32 0}
    !5 = !{i32 11, i32 3}
    !6 = !{i32 11, i32 8}
    !7 = !{i32 11, i32 11}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));

  Function *PatchConstant = M->getFunction("main.patchconstant");
  ASSERT_TRUE(PatchConstant);
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*PatchConstant);
  ASSERT_TRUE(Sig.has_value());

  const SignatureElement *PositionElt = nullptr;
  const SignatureElement *ClipDistanceElt = nullptr;
  const SignatureElement *InvocationIDElt = nullptr;
  for (const SignatureElement &Elt : Sig->Elements) {
    if (Elt.SystemValue == SignatureSystemValue::Position)
      PositionElt = &Elt;
    else if (Elt.SystemValue == SignatureSystemValue::ClipDistance)
      ClipDistanceElt = &Elt;
    else if (Elt.SystemValue == SignatureSystemValue::OutputControlPointID)
      InvocationIDElt = &Elt;
  }
  ASSERT_TRUE(PositionElt);
  ASSERT_TRUE(ClipDistanceElt);
  ASSERT_TRUE(InvocationIDElt);
  EXPECT_TRUE(PositionElt->FromInputPatch);
  EXPECT_TRUE(ClipDistanceElt->FromInputPatch);
  EXPECT_FALSE(InvocationIDElt->FromInputPatch);
}

/// (Roadmap H4c) The common, real GLSL-compiled shape
/// `SplitsHullEntryAtGroupSyncBarrier` above does not cover: a per-patch
/// tessellation factor computed from an SSA value derived from the
/// control-point body (here, `%scaled`) and read back *after*
/// `OpControlBarrier`, rather than reloaded through a fresh stage-IO
/// access. `splitTessellationControlEntry` must thread `%scaled` through a
/// new synthetic patch-shared global instead of diagnosing it as
/// unsplittable: the control-point phase gains an extra `Output`-direction
/// element (the store this pass inserts right after `%scaled`'s own
/// definition) and the patch-constant phase gains a matching `Input`-
/// direction, non-`FromInputPatch` element (the load this pass inserts at
/// its own new entry block) -- exactly the shape a genuine per-vertex
/// output's own read-back already takes, so no new stage-linking mechanism
/// is needed for `feme::graphics::linkStageElements` to carry the value
/// across.
TEST(CanonicalizeStageTest, SplitsHullEntryThreadingCapturedSSAValue) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_out_pos = external addrspace(8) global <4 x float>, !spirv.Decorations !0
    @gl_in_pos = external addrspace(7) constant <4 x float>, !spirv.Decorations !1
    @gl_TessLevelOuter = external addrspace(8) global [4 x float], !spirv.Decorations !3
    define void @main() #0 {
      %v = load <4 x float>, ptr addrspace(7) @gl_in_pos
      %scaled = fmul <4 x float> %v, %v
      store <4 x float> %scaled, ptr addrspace(8) @gl_out_pos
      call void @llvm.spv.group.memory.barrier.with.group.sync()
      %factor = extractelement <4 x float> %scaled, i32 0
      store float %factor, ptr addrspace(8) @gl_TessLevelOuter
      ret void
    }
    declare void @llvm.spv.group.memory.barrier.with.group.sync()
    attributes #0 = { "feme.shader.stage"="hull" }
    !0 = !{!2}
    !1 = !{!2}
    !2 = !{i32 11, i32 0}
    !3 = !{!4}
    !4 = !{i32 11, i32 11}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));

  Function *ControlPoint = M->getFunction("main");
  Function *PatchConstant = M->getFunction("main.patchconstant");
  ASSERT_TRUE(ControlPoint);
  ASSERT_TRUE(PatchConstant);

  // The control-point phase keeps its own two real elements, plus one new
  // synthetic `Output` element -- the captured value's own store.
  std::optional<EntrySignature> CPSig = dxil::getEntrySignature(*ControlPoint);
  ASSERT_TRUE(CPSig.has_value());
  ASSERT_EQ(CPSig->Elements.size(), 3u);
  unsigned CPOutputs = 0;
  const SignatureElement *CapturedOutput = nullptr;
  for (const SignatureElement &Elt : CPSig->Elements)
    if (Elt.Direction == SignatureDirection::Output) {
      ++CPOutputs;
      if (Elt.ComponentCount == 4)
        CapturedOutput = &Elt;
    }
  EXPECT_EQ(CPOutputs, 2u);
  ASSERT_TRUE(CapturedOutput);
  EXPECT_EQ(CapturedOutput->ComponentType, SignatureComponentType::Float);
  EXPECT_EQ(CapturedOutput->RowCount, 1u);

  // The patch-constant phase gains a matching `Input`, non-`FromInputPatch`
  // element (the captured value's own read-back) alongside its real
  // `TessLevelOuter` `PatchOutput` write; the captured value's use no
  // longer references anything defined in the control-point phase.
  std::optional<EntrySignature> PCSig = dxil::getEntrySignature(*PatchConstant);
  ASSERT_TRUE(PCSig.has_value());
  ASSERT_EQ(PCSig->Elements.size(), 2u);
  const SignatureElement *CapturedInput = nullptr;
  for (const SignatureElement &Elt : PCSig->Elements)
    if (Elt.Direction == SignatureDirection::Input)
      CapturedInput = &Elt;
  ASSERT_TRUE(CapturedInput);
  EXPECT_FALSE(CapturedInput->FromInputPatch);
  EXPECT_EQ(CapturedInput->ComponentCount, 4u);
  EXPECT_EQ(CapturedInput->ComponentType, SignatureComponentType::Float);

  for (Instruction &I : instructions(PatchConstant))
    for (Value *Op : I.operands())
      if (auto *OpI = dyn_cast<Instruction>(Op))
        EXPECT_EQ(OpI->getFunction(), PatchConstant)
            << "patch-constant phase must not reference any value still "
               "defined in the control-point phase";
}

/// (Roadmap H4c-b) `dEQP-VK.spirv_assembly.instruction.graphics.barrier.
/// in_function`'s own real shape: a `GetElementPtrInst` computing the
/// address of this invocation's own per-vertex output (here,
/// `@gl_out_pos[%id]`, never `Patch`-decorated) *before* the one group-
/// sync barrier, with the actual store through that already-computed
/// pointer placed *after* it -- unlike `SplitsHullEntryThreadingCaptured
/// SSAValue` above, where the crossing value is an ordinary scalar.
/// Naively routing the computed *address* itself through the generic
/// "capture an SSA value via a private global" mechanism is unsound here:
/// that global's own synthetic `Location` decoration makes
/// `canonicalizeSPIRVStage`'s later global-discovery scan treat it as a
/// genuine (if spurious) extra signature element, and the real store
/// through the reloaded pointer keeps addressing `@gl_out_pos` with a
/// payload of pointer type -- which never resolves to any of
/// `feme::getStageOpInfo`'s real scalar/vector overloads, so
/// `@gl_out_pos` itself is never actually given a real store any later
/// pass can see, surfacing only as an unresolved `spirv_varN` symbol at
/// JIT-link time with no earlier diagnostic at all. The fix clones the
/// `GetElementPtrInst` itself, fresh, into the patch-constant phase
/// (capturing only its scalar index operand by value, the same way
/// `SplitsHullEntryThreadingCapturedSSAValue` above already does) so the
/// patch-constant phase's own store keeps directly addressing the real
/// `@gl_out_pos` global with its real `<4 x float>` payload, letting
/// `canonicalizeSPIRVStage` rewrite it into an ordinary typed `Output`
/// store exactly as it would in the control-point phase.
TEST(CanonicalizeStageTest, SplitsHullEntryCloningCapturedOutputPointer) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_invocation_id = external addrspace(7) constant i32, !spirv.Decorations !5
    @gl_in_pos = external addrspace(7) constant [32 x <4 x float>], !spirv.Decorations !1
    @gl_out_pos = external addrspace(8) global [3 x <4 x float>], !spirv.Decorations !0
    define void @main() #0 {
      %id = load i32, ptr addrspace(7) @gl_invocation_id
      %src = getelementptr [32 x <4 x float>], ptr addrspace(7) @gl_in_pos, i32 0, i32 %id
      %v = load <4 x float>, ptr addrspace(7) %src
      %dst = getelementptr [3 x <4 x float>], ptr addrspace(8) @gl_out_pos, i32 0, i32 %id
      call void @llvm.spv.group.memory.barrier.with.group.sync()
      store <4 x float> %v, ptr addrspace(8) %dst
      ret void
    }
    declare void @llvm.spv.group.memory.barrier.with.group.sync()
    attributes #0 = { "feme.shader.stage"="hull" }
    !0 = !{!2}
    !1 = !{!2}
    !2 = !{i32 11, i32 0}
    !5 = !{!6}
    !6 = !{i32 11, i32 8}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  EXPECT_FALSE(verifyModule(*M, &errs()));

  Function *ControlPoint = M->getFunction("main");
  Function *PatchConstant = M->getFunction("main.patchconstant");
  ASSERT_TRUE(ControlPoint);
  ASSERT_TRUE(PatchConstant);

  // No synthetic pointer-typed capture global was created for the GEP's
  // own computed address -- only (at most) a scalar one for its index
  // operand -- unlike the buggy fallback this test guards against, which
  // would capture the address itself.
  for (GlobalVariable &GV : M->globals())
    if (GV.getName().contains("patchconst.capture"))
      EXPECT_FALSE(GV.getValueType()->isPointerTy())
          << "a crossing stage-IO-global address must never itself be "
             "threaded through a synthetic capture global: " << GV;

  // The patch-constant phase's store still addresses the real
  // `@gl_out_pos` global directly, with a real `<4 x float>` payload --
  // not a pointer -- so it gets rewritten into an ordinary typed `Output`
  // stage-op call rather than surviving as a raw, unresolved store.
  bool FoundTypedStore = false;
  for (Instruction &I : instructions(PatchConstant)) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (!CI)
      continue;
    StageOpKind Kind;
    if (!isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    EXPECT_FALSE(CI->getArgOperand(3)->getType()->isPointerTy())
        << "an output-store call's own value operand must never be a "
           "pointer: " << *CI;
    FoundTypedStore = true;
  }
  EXPECT_TRUE(FoundTypedStore);

  // No instruction left in either phase still references `@gl_out_pos`
  // via a raw, un-rewritten `GetElementPtrInst`/`StoreInst` pair -- every
  // real use was folded into the typed stage-op call checked above.
  for (Function *F : {ControlPoint, PatchConstant})
    for (Instruction &I : instructions(*F))
      if (auto *GEP = dyn_cast<GetElementPtrInst>(&I))
        EXPECT_NE(GEP->getPointerOperand(), M->getGlobalVariable("gl_out_pos"))
            << "a raw GEP into the stage-IO global must not survive "
               "canonicalization in "
            << F->getName();
}

/// (Roadmap L223) A captured value that is (through the inliner's own
/// well-known convention of hoisting every inlined callee's static
/// `alloca` into the *caller's* entry block) an `alloca` whose every real
/// use -- the GEP/store that builds it up, the final whole-value reload,
/// and the `llvm.lifetime.start`/`.end` markers bracketing it -- lies
/// entirely on the patch-constant side of the barrier must NOT be routed
/// through a synthetic global the way `SplitsHullEntryThreadingCaptured
/// SSAValue` above's ordinary SSA-value capture is: that mechanism has
/// the patch-constant phase (a function invoked separately by the CPU
/// runtime, never inlined back into the control-point phase) dereference
/// a pointer into the control-point phase's own already-unwound stack
/// frame -- a dangling-pointer bug -- and, before that, produced an
/// entirely invalid `llvm.lifetime.start/end` marker on the reloaded
/// pointer value (rejected by `llvm::verifyModule`, since only a real
/// `alloca`/`poison` may be marked). Instead, the alloca itself must be
/// cloned directly into the patch-constant phase (real, independent stack
/// storage, no dangling access, and no synthetic global at all), leaving
/// its lifetime markers pointing at a real local alloca in the same
/// function they execute in.
TEST(CanonicalizeStageTest, SplitsHullEntryCloningCapturedAlloca) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_TessLevelOuter = external addrspace(8) global [4 x float], !spirv.Decorations !0
    define void @main() #0 {
    entry:
      %output = alloca float
      call void @llvm.spv.group.memory.barrier.with.group.sync()
      call void @llvm.lifetime.start.p0(ptr %output)
      store float 2.000000e+00, ptr %output
      %reloaded = load float, ptr %output
      call void @llvm.lifetime.end.p0(ptr %output)
      store float %reloaded, ptr addrspace(8) @gl_TessLevelOuter
      ret void
    }
    declare void @llvm.spv.group.memory.barrier.with.group.sync()
    declare void @llvm.lifetime.start.p0(ptr)
    declare void @llvm.lifetime.end.p0(ptr)
    attributes #0 = { "feme.shader.stage"="hull" }
    !0 = !{!1}
    !1 = !{i32 11, i32 11}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));

  // The whole module remains well-formed: no invalid lifetime-marker
  // operand, no other verifier violation introduced by the split.
  std::string VerifyErrors;
  raw_string_ostream VerifyOS(VerifyErrors);
  EXPECT_FALSE(verifyModule(*M, &VerifyOS)) << VerifyErrors;

  Function *ControlPoint = M->getFunction("main");
  Function *PatchConstant = M->getFunction("main.patchconstant");
  ASSERT_TRUE(ControlPoint);
  ASSERT_TRUE(PatchConstant);

  // No synthetic capture global was created for the alloca: unlike the
  // ordinary-SSA-value capture case, this one is handled by cloning, not
  // by global-routing, so the patch-constant phase gains no extra
  // stage-IO element beyond its own real `TessLevelOuter` write.
  std::optional<EntrySignature> PCSig = dxil::getEntrySignature(*PatchConstant);
  ASSERT_TRUE(PCSig.has_value());
  ASSERT_EQ(PCSig->Elements.size(), 1u);
  EXPECT_EQ(PCSig->Elements[0].Direction, SignatureDirection::PatchOutput);

  // The patch-constant phase owns a real, independent local `alloca` of
  // its own -- not a reload of any pointer defined in the control-point
  // phase.
  const AllocaInst *ClonedAlloca = nullptr;
  for (Instruction &I : instructions(PatchConstant))
    if (auto *AI = dyn_cast<AllocaInst>(&I))
      ClonedAlloca = AI;
  ASSERT_TRUE(ClonedAlloca);

  for (Instruction &I : instructions(PatchConstant)) {
    for (Value *Op : I.operands())
      if (auto *OpI = dyn_cast<Instruction>(Op))
        EXPECT_EQ(OpI->getFunction(), PatchConstant)
            << "patch-constant phase must not reference any value still "
               "defined in the control-point phase";
    // Any lifetime marker retained by the split must reference the real,
    // locally-cloned alloca -- never a value from another function.
    if (auto *II = dyn_cast<IntrinsicInst>(&I))
      if (II->getIntrinsicID() == Intrinsic::lifetime_start ||
          II->getIntrinsicID() == Intrinsic::lifetime_end)
        EXPECT_EQ(II->getArgOperand(0)->stripPointerCasts(), ClonedAlloca);
  }

  // The control-point phase never had, and still has no, ordinary
  // stage-IO signature of its own for this shape (its only content was
  // the hoisted alloca and the barrier, both consumed by the split).
  EXPECT_FALSE(dxil::getEntrySignature(*ControlPoint).has_value());
}

/// (Roadmap L339) An ordinary HLSL/GLSL local variable computed *before*
/// the barrier and read back *after* it (`dEQP-VK.tessellation.shader_
/// input_output.cross_invocation_per_{vertex,patch}_*`'s own `<type> d =
/// <type>(gl_InvocationID); ...; barrier(); ... = d + ...;` shape) can
/// fail to be promoted to a pure SSA value by an earlier mem2reg pass
/// (e.g. when a structured-CFG lowering leaves conditional stores to it),
/// leaving a real `alloca` whose users are split across *both* sides of
/// the barrier -- neither `SplitsHullEntryThreadingCapturedSSAValue`'s
/// ordinary-SSA-value path (`V` here is a `ptr`, not the real scalar
/// value) nor `SplitsHullEntryCloningCapturedAlloca`'s all-in-Region
/// clone-only path (some of `%tmp`'s users, the store, lie outside \c
/// Region) applies. Routing the alloca's own *address* through a
/// synthetic global (the generic capture mechanism, applied naively)
/// would have the patch-constant phase -- a separate call, dispatched
/// once the control-point phase's own call has already returned and its
/// stack frame has unwound -- dereference a dangling pointer: a real
/// segfault reproduced by every `cross_invocation_per_vertex_*` CTS case
/// once the patch-constant phase became genuinely multi-invocation
/// (roadmap L339) and this dangling read stopped "working" by sheer
/// accidental timing. The fix captures the alloca's *value* (read right
/// at the barrier, after the one store that precedes it) by value
/// through the same synthetic-global mechanism, then clones a fresh,
/// independent alloca into the patch-constant phase pre-populated with
/// that captured value -- every in-Region load keeps working unmodified.
TEST(CanonicalizeStageTest, SplitsHullEntryCapturingMixedUseAlloca) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_TessLevelOuter = external addrspace(8) global [4 x float], !spirv.Decorations !0
    define void @main() #0 {
    entry:
      %tmp = alloca float
      store float 3.000000e+00, ptr %tmp
      call void @llvm.spv.group.memory.barrier.with.group.sync()
      %reloaded = load float, ptr %tmp
      store float %reloaded, ptr addrspace(8) @gl_TessLevelOuter
      ret void
    }
    declare void @llvm.spv.group.memory.barrier.with.group.sync()
    attributes #0 = { "feme.shader.stage"="hull" }
    !0 = !{!1}
    !1 = !{i32 11, i32 11}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));

  std::string VerifyErrors;
  raw_string_ostream VerifyOS(VerifyErrors);
  EXPECT_FALSE(verifyModule(*M, &VerifyOS)) << VerifyErrors;

  Function *ControlPoint = M->getFunction("main");
  Function *PatchConstant = M->getFunction("main.patchconstant");
  ASSERT_TRUE(ControlPoint);
  ASSERT_TRUE(PatchConstant);

  // Unlike the all-in-Region alloca case, this *does* need a synthetic
  // capture global -- a matching `Output` (control-point side) /
  // `Input`, non-`FromInputPatch` (patch-constant side) element pair --
  // since the alloca's own store lies outside `Region`.
  std::optional<EntrySignature> CPSig = dxil::getEntrySignature(*ControlPoint);
  ASSERT_TRUE(CPSig.has_value());
  const SignatureElement *CapturedOutput = nullptr;
  for (const SignatureElement &Elt : CPSig->Elements)
    if (Elt.Direction == SignatureDirection::Output)
      CapturedOutput = &Elt;
  ASSERT_TRUE(CapturedOutput);
  EXPECT_EQ(CapturedOutput->ComponentType, SignatureComponentType::Float);

  std::optional<EntrySignature> PCSig = dxil::getEntrySignature(*PatchConstant);
  ASSERT_TRUE(PCSig.has_value());
  const SignatureElement *CapturedInput = nullptr;
  for (const SignatureElement &Elt : PCSig->Elements)
    if (Elt.Direction == SignatureDirection::Input)
      CapturedInput = &Elt;
  ASSERT_TRUE(CapturedInput);
  EXPECT_FALSE(CapturedInput->FromInputPatch);
  EXPECT_EQ(CapturedInput->ComponentType, SignatureComponentType::Float);

  // The patch-constant phase owns a real, independent local `alloca` of
  // its own, pre-populated with the captured value -- not a reload of
  // any pointer defined in the control-point phase.
  const AllocaInst *ClonedAlloca = nullptr;
  for (Instruction &I : instructions(PatchConstant))
    if (auto *AI = dyn_cast<AllocaInst>(&I))
      ClonedAlloca = AI;
  ASSERT_TRUE(ClonedAlloca);

  for (Instruction &I : instructions(PatchConstant))
    for (Value *Op : I.operands())
      if (auto *OpI = dyn_cast<Instruction>(Op))
        EXPECT_EQ(OpI->getFunction(), PatchConstant)
            << "patch-constant phase must not reference any value still "
               "defined in the control-point phase";
}

/// (Roadmap L347) A per-vertex `Output` global written pre-barrier and then
/// *self-read* (read back, then partially overwritten) post-barrier --
/// `misc_draw.tess_factor_barrier_bug`'s own exact shape
/// (`gl_out[gl_InvocationID].gl_Position = ...;` pre-barrier, then
/// `gl_out[gl_InvocationID].gl_Position.xy = (... + gl_out[gl_InvocationID]
/// .gl_Position.xy) / ...;` post-barrier). Unlike `OutputReadBackResolves
/// ToStoredValueStraightLine` above (the same shape in a single,
/// unsplit function, which already worked), `splitTessellationControlEntry`
/// here moves the pre-barrier store into the control-point phase's own
/// function clone and the self-read + final store into a *separate*
/// `.patchconstant` function clone: the self-read has no dominating store
/// left in its own function for `PromoteMemToReg` to recover an SSA value
/// from, and would (before this row's `ShadowValueMap::SeedFromOutputLoad`
/// fix) resolve to `poison`/`undef` instead of the real captured value.
TEST(CanonicalizeStageTest, SplitsHullEntryPatchConstantPhaseOutputSelfRead) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_out_pos = external addrspace(8) global <4 x float>, !spirv.Decorations !0
    define void @main() #0 {
      store <4 x float> <float 1.000000e+00, float 1.000000e+00, float 1.000000e+00, float 1.000000e+00>, ptr addrspace(8) @gl_out_pos
      call void @llvm.spv.group.memory.barrier.with.group.sync()
      %reloaded = load <4 x float>, ptr addrspace(8) @gl_out_pos
      %doubled = fadd <4 x float> %reloaded, %reloaded
      store <4 x float> %doubled, ptr addrspace(8) @gl_out_pos
      ret void
    }
    declare void @llvm.spv.group.memory.barrier.with.group.sync()
    attributes #0 = { "feme.shader.stage"="hull" }
    !0 = !{!1}
    !1 = !{i32 11, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));

  std::string VerifyErrors;
  raw_string_ostream VerifyOS(VerifyErrors);
  EXPECT_FALSE(verifyModule(*M, &VerifyOS)) << VerifyErrors;

  Function *ControlPoint = M->getFunction("main");
  Function *PatchConstant = M->getFunction("main.patchconstant");
  ASSERT_TRUE(ControlPoint);
  ASSERT_TRUE(PatchConstant);

  // The element is classified `Output` (it has a real store in the
  // patch-constant phase), never `Input`.
  std::optional<EntrySignature> PCSig = dxil::getEntrySignature(*PatchConstant);
  ASSERT_TRUE(PCSig.has_value());
  ASSERT_EQ(PCSig->Elements.size(), 1u);
  EXPECT_EQ(PCSig->Elements[0].Direction, SignatureDirection::Output);

  // The core regression check: no `undef`/`poison` value is actually
  // *inserted* into a vector (as opposed to the idiomatic `poison` base
  // operand every `insertelement` chain starts from while building up a
  // vector one lane at a time, which is not itself a bug) -- the
  // self-read must resolve to a real seeded `feme.stage.output.load`
  // value, not a synthesized placeholder.
  for (Instruction &I : instructions(PatchConstant)) {
    if (auto *IE = dyn_cast<InsertElementInst>(&I)) {
      EXPECT_FALSE(isa<UndefValue>(IE->getOperand(1)))
          << "patch-constant phase must not insert undef for a "
             "self-indexed Output read: " << I;
      continue;
    }
    for (Value *Op : I.operands())
      EXPECT_FALSE(isa<UndefValue>(Op))
          << "patch-constant phase must not read back undef for a "
             "self-indexed Output read: " << I;
  }

  // A `feme.stage.output.load` call seeds the self-read.
  unsigned OutputLoads = 0;
  for (Instruction &I : instructions(PatchConstant)) {
    StageOpKind Kind;
    auto *CI = dyn_cast<CallInst>(&I);
    if (CI && isStageOpCall(*CI, &Kind) && Kind == StageOpKind::OutputLoad)
      ++OutputLoads;
  }
  EXPECT_GT(OutputLoads, 0u);
}

/// (Roadmap H4f) A no-barrier tessellation-control entry point whose only
/// stage-IO writes are patch-frequency (`Patch`-decorated or a tess-factor
/// `BuiltIn`) is legally the case whenever `OutputVertices == 1`
/// (`dEQP-VK.tessellation.winding.*`'s own `layout(vertices = 1) out;`
/// shape, which writes only `gl_TessLevelInner`/`gl_TessLevelOuter` and
/// never touches `gl_out[]` at all): a single control-point invocation has
/// nothing to distinguish "per control point" from "per patch" here, so
/// the whole entry is semantically already the patch-constant phase.
/// `HullStageWithNoBarrierIsNotSplit` above must keep not splitting a
/// no-barrier entry with an ordinary (non-patch) output write; this shape
/// must split unconditionally instead, moving the whole body into a new
/// `<name>.patchconstant` clone and leaving the original entry point as a
/// trivial, empty control-point phase.
TEST(CanonicalizeStageTest, NoBarrierPatchConstantOnlyEntryIsSplitWhole) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_TessLevelOuter = external addrspace(8) global [4 x float], !spirv.Decorations !0
    define void @main() #0 {
      store float 5.000000e+00, ptr addrspace(8) @gl_TessLevelOuter
      ret void
    }
    attributes #0 = { "feme.shader.stage"="hull" }
    !0 = !{!1}
    !1 = !{i32 11, i32 11}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));

  Function *ControlPoint = M->getFunction("main");
  Function *PatchConstant = M->getFunction("main.patchconstant");
  ASSERT_TRUE(ControlPoint);
  ASSERT_TRUE(PatchConstant);

  // The control-point phase is left trivial: no stage-IO signature (an
  // absent one is treated identically to an explicitly empty one -- see
  // `feme::cpu::CompiledStage::create`, roadmap H4g), and no instructions
  // beyond its own `ret void`.
  EXPECT_FALSE(dxil::getEntrySignature(*ControlPoint).has_value());
  ASSERT_EQ(ControlPoint->size(), 1u);
  EXPECT_EQ(ControlPoint->front().size(), 1u);
  EXPECT_TRUE(isa<ReturnInst>(ControlPoint->front().front()));

  // The patch-constant phase carries the whole original body, including
  // the `TessLevelOuter` write as a `SignatureDirection::PatchOutput`
  // element.
  std::optional<EntrySignature> PCSig = dxil::getEntrySignature(*PatchConstant);
  ASSERT_TRUE(PCSig.has_value());
  ASSERT_EQ(PCSig->Elements.size(), 1u);
  EXPECT_EQ(PCSig->Elements[0].Direction, SignatureDirection::PatchOutput);
  EXPECT_EQ(PCSig->Elements[0].SystemValue,
            SignatureSystemValue::TessFactorEdge);
}

/// A barrier-free control-point body that writes `gl_TessLevelOuter[
/// gl_InvocationID]` produces one patch factor per control point; the
/// patch-constant phase has to replay every control point's write.
TEST(CanonicalizeStageTest, NoBarrierInvocationIndexedPatchWriteReplaysAll) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @id = external addrspace(7) constant i32, !spirv.Decorations !2
    @gl_TessLevelOuter = external addrspace(8) global [4 x float], !spirv.Decorations !0
    define void @main() #0 {
      %id = load i32, ptr addrspace(7) @id
      %p = getelementptr [4 x float], ptr addrspace(8) @gl_TessLevelOuter, i32 0, i32 %id
      store float 1.000000e+00, ptr addrspace(8) %p
      ret void
    }
    attributes #0 = { "feme.shader.stage"="hull" "feme.tessellation.output_control_points"="4" }
    !0 = !{!1}
    !1 = !{i32 11, i32 11}
    !2 = !{!3}
    !3 = !{i32 11, i32 8}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  EXPECT_FALSE(verifyModule(*M, &errs()));

  Function *PatchConstant = M->getFunction("main.patchconstant");
  ASSERT_TRUE(PatchConstant);
  EXPECT_TRUE(
      PatchConstant->hasFnAttribute(getTessellationPatchProgramAttrName()));
  std::optional<EntrySignature> PCSig = dxil::getEntrySignature(*PatchConstant);
  ASSERT_TRUE(PCSig.has_value());
  ASSERT_EQ(PCSig->Elements.size(), 1u);
  EXPECT_EQ(PCSig->Elements[0].Direction, SignatureDirection::PatchOutput);
  EXPECT_EQ(PCSig->Elements[0].SystemValue,
            SignatureSystemValue::TessFactorEdge);
}

/// Ray query ops only touch their own private query object; the patch-
/// constant clone must keep them (erasing `OpRayQueryProceedKHR` would
/// leave a poison loop condition behind).
TEST(CanonicalizeStageTest, NoBarrierPatchConstantCloneKeepsRayQueryOps) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @pos = external addrspace(8) global <4 x float>, !spirv.Decorations !2
    @gl_TessLevelOuter = external addrspace(8) global [4 x float], !spirv.Decorations !0
    define void @main() #0 {
    entry:
      %q = alloca i32
      store <4 x float> zeroinitializer, ptr addrspace(8) @pos
      br label %loop
    loop:
      %more = call i1 @feme.spv.ray.op.4477.0(ptr %q)
      br i1 %more, label %loop, label %done
    done:
      store float 1.000000e+00, ptr addrspace(8) @gl_TessLevelOuter
      ret void
    }
    declare i1 @feme.spv.ray.op.4477.0(ptr)
    attributes #0 = { "feme.shader.stage"="hull" }
    !0 = !{!1}
    !1 = !{i32 11, i32 11}
    !2 = !{!3}
    !3 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  EXPECT_FALSE(verifyModule(*M, &errs()));
  Function *PatchConstant = M->getFunction("main.patchconstant");
  ASSERT_TRUE(PatchConstant);
  EXPECT_TRUE(any_of(instructions(PatchConstant), [](Instruction &I) {
    auto *CI = dyn_cast<CallInst>(&I);
    return CI && CI->getCalledFunction() &&
           CI->getCalledFunction()->getName() == "feme.spv.ray.op.4477.0";
  }));
}

/// (Roadmap L243) A patch-frequency-only-looking entry (only a
/// `TessLevelOuter` write, the same shape
/// `NoBarrierPatchConstantOnlyEntryIsSplitWhole` above exercises) that also
/// performs a storage-buffer atomic RMW must *not* take that test's
/// trivial-empty-stub fast path: `dEQP-VK.pipeline.monolithic.no_position
/// .*.ssbo_writes.*`'s own real-world shape, an `atomicAdd` alongside a
/// patch-frequency-only stage-IO write, needs its atomic dispatched once
/// per real control-point invocation, which the trivial stub (executed
/// per-invocation but with an empty body) cannot provide -- confirmed by a
/// prior regression (roadmap L243, `got 1 but expected 3`) where this
/// entry's *whole* body, atomic included, was moved into the once-per-
/// patch clone alone.
TEST(CanonicalizeStageTest,
     NoBarrierPatchConstantOnlyEntryWithSideEffectKeepsControlPointClone) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_TessLevelOuter = external addrspace(8) global [4 x float], !spirv.Decorations !0
    @counter = external global i32
    define void @main() #0 {
      store float 5.000000e+00, ptr addrspace(8) @gl_TessLevelOuter
      %old = atomicrmw add ptr @counter, i32 1 monotonic
      ret void
    }
    attributes #0 = { "feme.shader.stage"="hull" }
    !0 = !{!1}
    !1 = !{i32 11, i32 11}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));

  Function *ControlPoint = M->getFunction("main");
  Function *PatchConstant = M->getFunction("main.patchconstant");
  ASSERT_TRUE(ControlPoint);
  ASSERT_TRUE(PatchConstant);

  // Unlike the no-side-effect case, the control-point phase is *not* left
  // trivial: it must still run its atomic once per real invocation.
  bool ControlPointHasAtomic =
      any_of(instructions(*ControlPoint),
             [](Instruction &I) { return isa<AtomicRMWInst>(I); });
  EXPECT_TRUE(ControlPointHasAtomic);

  // The patch-constant phase keeps the `TessLevelOuter` write but not the
  // atomic -- `F`'s own copy already covers it with the correct,
  // once-per-invocation multiplicity.
  bool PatchConstantHasAtomic =
      any_of(instructions(*PatchConstant),
             [](Instruction &I) { return isa<AtomicRMWInst>(I); });
  EXPECT_FALSE(PatchConstantHasAtomic);
  std::optional<EntrySignature> PCSig = dxil::getEntrySignature(*PatchConstant);
  ASSERT_TRUE(PCSig.has_value());
  ASSERT_EQ(PCSig->Elements.size(), 1u);
  EXPECT_EQ(PCSig->Elements[0].Direction, SignatureDirection::PatchOutput);
}

/// (Roadmap L243) A genuine mixed-frequency entry (both a patch-frequency
/// `TessLevelOuter` write and a vertex-frequency `gl_Position` write, the
/// same shape `NoBarrierMixedFrequencyEntryForwardsSameInvocationPatchRead
/// Back` above exercises) that also performs a storage-buffer atomic RMW
/// must keep that atomic in the control-point phase only: before this fix,
/// this shape's own existing frequency-based store pruning left the atomic
/// untouched in *both* clones, so it ran twice per invocation-multiplicity
/// unit (once correctly in the control-point phase, once spuriously in the
/// once-per-patch clone -- roadmap L243's `got 4 but expected 3`).
TEST(CanonicalizeStageTest,
     NoBarrierMixedFrequencyEntryWithSideEffectPrunesPatchConstantClone) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_TessLevelOuter = external addrspace(8) global [4 x float], !spirv.Decorations !0
    @gl_out_pos = external addrspace(8) global <4 x float>, !spirv.Decorations !1
    @counter = external global i32
    define void @main() #0 {
      store float 5.000000e+00, ptr addrspace(8) @gl_TessLevelOuter
      store <4 x float> zeroinitializer, ptr addrspace(8) @gl_out_pos
      %old = atomicrmw add ptr @counter, i32 1 monotonic
      ret void
    }
    attributes #0 = { "feme.shader.stage"="hull" }
    !0 = !{!2}
    !1 = !{!3}
    !2 = !{i32 11, i32 11}
    !3 = !{i32 11, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));

  Function *ControlPoint = M->getFunction("main");
  Function *PatchConstant = M->getFunction("main.patchconstant");
  ASSERT_TRUE(ControlPoint);
  ASSERT_TRUE(PatchConstant);

  bool ControlPointHasAtomic =
      any_of(instructions(*ControlPoint),
             [](Instruction &I) { return isa<AtomicRMWInst>(I); });
  EXPECT_TRUE(ControlPointHasAtomic);

  bool PatchConstantHasAtomic =
      any_of(instructions(*PatchConstant),
             [](Instruction &I) { return isa<AtomicRMWInst>(I); });
  EXPECT_FALSE(PatchConstantHasAtomic);
}

/// (Roadmap H4a) `BuiltIn InvocationId` (SPIR-V code 8, `gl_InvocationID`)
/// maps to `SignatureSystemValue::InvocationID`, and `BuiltIn
/// PatchVertices` (code 14, `gl_PatchVerticesIn`) to `SignatureSystemValue
/// ::PatchVertices` with `SignatureFrequency::PerPatch` -- the hull
/// control-point phase's own identity and input-patch-size system values.
TEST(CanonicalizeStageTest, HullStageMapsInvocationIdAndPatchVertices) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_InvocationID = external addrspace(7) constant i32, !spirv.Decorations !0
    @gl_PatchVerticesIn = external addrspace(7) constant i32, !spirv.Decorations !1
    @gl_out_pos = external addrspace(8) global <4 x float>, !spirv.Decorations !2
    define void @main() #0 {
      %id = load i32, ptr addrspace(7) @gl_InvocationID
      %pv = load i32, ptr addrspace(7) @gl_PatchVerticesIn
      %f = sitofp i32 %id to float
      %v = insertelement <4 x float> poison, float %f, i32 0
      store <4 x float> %v, ptr addrspace(8) @gl_out_pos
      ret void
    }
    attributes #0 = { "feme.shader.stage"="hull" }
    !0 = !{!3}
    !1 = !{!4}
    !2 = !{!5}
    !3 = !{i32 11, i32 8}
    !4 = !{i32 11, i32 14}
    !5 = !{i32 11, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 3u);

  const SignatureElement &InvocationId = Sig->Elements[0];
  EXPECT_EQ(InvocationId.Direction, SignatureDirection::Input);
  EXPECT_EQ(InvocationId.SystemValue, SignatureSystemValue::InvocationID);

  const SignatureElement &PatchVertices = Sig->Elements[1];
  EXPECT_EQ(PatchVertices.Direction, SignatureDirection::Input);
  EXPECT_EQ(PatchVertices.SystemValue, SignatureSystemValue::PatchVertices);
  EXPECT_EQ(PatchVertices.Frequency, SignatureFrequency::PerPatch);
}

/// (Roadmap H4a) A domain (tessellation-evaluation) stage entry point's
/// `BuiltIn TessCoord` (code 13, `gl_TessCoord`) input maps to
/// `SignatureSystemValue::DomainLocation` (its FeMe-native spelling), and a
/// `Patch`-decorated input -- `gl_TessLevelOuter` here, read back by the
/// domain stage -- becomes a `SignatureDirection::PatchInput` element.
TEST(CanonicalizeStageTest, DomainStageMapsTessCoordAndPatchInput) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_TessCoord = external addrspace(7) constant <3 x float>, !spirv.Decorations !0
    @gl_TessLevelOuter = external addrspace(7) constant [4 x float], !spirv.Decorations !1
    @gl_out_pos = external addrspace(8) global <4 x float>, !spirv.Decorations !2
    define void @main() #0 {
      %tc = load <3 x float>, ptr addrspace(7) @gl_TessCoord
      %tf = load [4 x float], ptr addrspace(7) @gl_TessLevelOuter
      %tf0 = extractvalue [4 x float] %tf, 0
      %tcx = extractelement <3 x float> %tc, i32 0
      %sum = fadd float %tcx, %tf0
      %v = insertelement <4 x float> poison, float %sum, i32 0
      store <4 x float> %v, ptr addrspace(8) @gl_out_pos
      ret void
    }
    attributes #0 = { "feme.shader.stage"="domain" }
    !0 = !{!3}
    !1 = !{!4}
    !2 = !{!5}
    !3 = !{i32 11, i32 13}
    !4 = !{i32 11, i32 11}
    !5 = !{i32 11, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 3u);

  const SignatureElement &TessCoord = Sig->Elements[0];
  EXPECT_EQ(TessCoord.Direction, SignatureDirection::Input);
  EXPECT_EQ(TessCoord.SystemValue, SignatureSystemValue::DomainLocation);

  const SignatureElement &TessLevelOuter = Sig->Elements[1];
  EXPECT_EQ(TessLevelOuter.Direction, SignatureDirection::PatchInput);
  EXPECT_EQ(TessLevelOuter.SystemValue, SignatureSystemValue::TessFactorEdge);
  EXPECT_EQ(TessLevelOuter.Frequency, SignatureFrequency::PerPatch);
}

/// (Roadmap L81) A domain stage's own `BuiltIn PrimitiveId` (code 7,
/// `gl_PrimitiveID`) read is a genuine, pipeline-supplied system value --
/// never patch-constant-forwarded data -- even though a real DXC/SPIR-V
/// compile decorates it `Patch` (decoration code 15, uniform across the
/// whole patch) the same way a true patch-constant-forwarded tessellation
/// factor is decorated. Before this fix, `isPatchOutputDecoration` alone
/// decided this classification, wrongly routing `gl_PrimitiveID` into
/// `SignatureDirection::PatchInput` (expecting a patch-constant-phase
/// `PatchOutput` producer that never exists for it) -- the domain-stage
/// analog of roadmap L80's identical hull-stage mistake. It must instead be
/// recognized alongside `DomainLocation`/`PatchVertices` as a genuinely
/// synthesized, non-forwarded `SignatureDirection::Input`.
TEST(CanonicalizeStageTest, DomainStageMapsPrimitiveIDAsSynthesizedInput) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_PrimitiveID = external addrspace(7) constant i32, !spirv.Decorations !0
    @gl_out_pos = external addrspace(8) global <4 x float>, !spirv.Decorations !1
    define void @main() #0 {
      %pid = load i32, ptr addrspace(7) @gl_PrimitiveID
      %pidf = uitofp i32 %pid to float
      %v = insertelement <4 x float> poison, float %pidf, i32 0
      store <4 x float> %v, ptr addrspace(8) @gl_out_pos
      ret void
    }
    attributes #0 = { "feme.shader.stage"="domain" }
    !0 = !{!2, !3}
    !1 = !{!4}
    !2 = !{i32 11, i32 7}
    !3 = !{i32 15}
    !4 = !{i32 11, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 2u);

  const SignatureElement &PrimitiveID = Sig->Elements[0];
  EXPECT_EQ(PrimitiveID.Direction, SignatureDirection::Input);
  EXPECT_EQ(PrimitiveID.SystemValue, SignatureSystemValue::PrimitiveID);
  EXPECT_EQ(PrimitiveID.Frequency, SignatureFrequency::PerPatch);
}

/// (Roadmap H5c) A geometry entry point's `BuiltIn PrimitiveId` (code 7,
/// `gl_PrimitiveIDIn` as an `Input`), `InvocationId` (code 8,
/// `gl_InvocationID`), `Layer`/`ViewportIndex` (codes 9/10,
/// `gl_Layer`/`gl_ViewportIndex` as `Output`s), and `PrimitiveId` again
/// (this time as an `Output`, `gl_PrimitiveID`) all map onto the same
/// `SignatureSystemValue`s `getSystemValueForBuiltIn` already produces for
/// every other stage -- unlike Hull/Domain (`HullStageMapsInvocationIdAnd
/// PatchVertices`/`DomainStageMapsTessCoordAndPatchInput` above), a
/// geometry entry needs no barrier-splitting (`canonicalizeSPIRVHullStage`)
/// and no new system-value work, per `CanonicalizeStagePass::run` now
/// routing `ShaderStage::Geometry` straight through `canonicalizeSPIRVStage`
/// with `SPIRVCanonicalPhase::Ordinary`, exactly like Domain.
TEST(CanonicalizeStageTest, GeometryStageMapsSystemValues) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_PrimitiveIDIn = external addrspace(7) constant i32, !spirv.Decorations !0
    @gl_InvocationID = external addrspace(7) constant i32, !spirv.Decorations !1
    @gl_Layer = external addrspace(8) global i32, !spirv.Decorations !2
    @gl_ViewportIndex = external addrspace(8) global i32, !spirv.Decorations !3
    @gl_PrimitiveID = external addrspace(8) global i32, !spirv.Decorations !4
    define void @main() #0 {
      %pid = load i32, ptr addrspace(7) @gl_PrimitiveIDIn
      %iid = load i32, ptr addrspace(7) @gl_InvocationID
      %sum = add i32 %pid, %iid
      store i32 %sum, ptr addrspace(8) @gl_Layer
      store i32 %sum, ptr addrspace(8) @gl_ViewportIndex
      store i32 %sum, ptr addrspace(8) @gl_PrimitiveID
      ret void
    }
    attributes #0 = { "feme.shader.stage"="geometry" }
    !0 = !{!5}
    !1 = !{!6}
    !2 = !{!7}
    !3 = !{!8}
    !4 = !{!9}
    !5 = !{i32 11, i32 7}
    !6 = !{i32 11, i32 8}
    !7 = !{i32 11, i32 9}
    !8 = !{i32 11, i32 10}
    !9 = !{i32 11, i32 7}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 5u);

  const SignatureElement &PrimitiveIDIn = Sig->Elements[0];
  EXPECT_EQ(PrimitiveIDIn.Direction, SignatureDirection::Input);
  EXPECT_EQ(PrimitiveIDIn.SystemValue, SignatureSystemValue::PrimitiveID);

  const SignatureElement &InvocationId = Sig->Elements[1];
  EXPECT_EQ(InvocationId.Direction, SignatureDirection::Input);
  EXPECT_EQ(InvocationId.SystemValue, SignatureSystemValue::InvocationID);

  const SignatureElement &Layer = Sig->Elements[2];
  EXPECT_EQ(Layer.Direction, SignatureDirection::Output);
  EXPECT_EQ(Layer.SystemValue, SignatureSystemValue::RenderTargetArrayIndex);

  const SignatureElement &ViewportIndex = Sig->Elements[3];
  EXPECT_EQ(ViewportIndex.Direction, SignatureDirection::Output);
  EXPECT_EQ(ViewportIndex.SystemValue,
            SignatureSystemValue::ViewportArrayIndex);

  const SignatureElement &PrimitiveID = Sig->Elements[4];
  EXPECT_EQ(PrimitiveID.Direction, SignatureDirection::Output);
  EXPECT_EQ(PrimitiveID.SystemValue, SignatureSystemValue::PrimitiveID);
}

/// (Roadmap L114) A fragment entry's `BuiltIn SamplePosition` (code 19,
/// `gl_SamplePosition`) input now maps to
/// `SignatureSystemValue::SamplePosition` instead of falling through to
/// `None` (which made it an ordinary, `Location`-less varying that
/// `Executor.cpp`'s fragment-input linkage loop always rejected outright:
/// `"fragment input element N has no location to link against a vertex
/// output"`, the `dEQP-VK.pipeline.monolithic.multisample_shader_builtin.
/// sample_position.*` failure this fixes).
TEST(CanonicalizeStageTest, FragmentStageMapsSamplePositionBuiltin) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_SamplePosition = external addrspace(7) constant <2 x float>, !spirv.Decorations !0
    @out_var = external addrspace(8) global <2 x float>, !spirv.Decorations !1
    define void @main() #0 {
      %v = load <2 x float>, ptr addrspace(7) @gl_SamplePosition
      store <2 x float> %v, ptr addrspace(8) @out_var
      ret void
    }
    attributes #0 = { "feme.shader.stage"="fragment" }
    !0 = !{!2}
    !1 = !{!3}
    !2 = !{i32 11, i32 19}
    !3 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 2u);

  const SignatureElement &SamplePosition = Sig->Elements[0];
  EXPECT_EQ(SamplePosition.Direction, SignatureDirection::Input);
  EXPECT_EQ(SamplePosition.SystemValue, SignatureSystemValue::SamplePosition);
  EXPECT_EQ(SamplePosition.ComponentCount, 2u);
}

/// (Roadmap L280) A fragment entry's `BuiltIn PointCoord` (code 16,
/// `gl_PointCoord`) input now maps to
/// `SignatureSystemValue::PointCoord` instead of falling through to
/// `None` (which made it an ordinary, `Location`-less varying that
/// `Executor.cpp`'s fragment-input linkage loop always rejected outright,
/// exactly like `SamplePosition` above used to -- the
/// `dEQP-VK.glsl.builtin_var.simple.pointcoord*` failures this fixes).
TEST(CanonicalizeStageTest, FragmentStageMapsPointCoordBuiltin) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_PointCoord = external addrspace(7) constant <2 x float>, !spirv.Decorations !0
    @out_var = external addrspace(8) global <2 x float>, !spirv.Decorations !1
    define void @main() #0 {
      %v = load <2 x float>, ptr addrspace(7) @gl_PointCoord
      store <2 x float> %v, ptr addrspace(8) @out_var
      ret void
    }
    attributes #0 = { "feme.shader.stage"="fragment" }
    !0 = !{!2}
    !1 = !{!3}
    !2 = !{i32 11, i32 16}
    !3 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 2u);

  const SignatureElement &PointCoord = Sig->Elements[0];
  EXPECT_EQ(PointCoord.Direction, SignatureDirection::Input);
  EXPECT_EQ(PointCoord.SystemValue, SignatureSystemValue::PointCoord);
  EXPECT_EQ(PointCoord.ComponentCount, 2u);
}

/// (Roadmap H5e-d) A geometry entry compiled from an `emit`-count shape
/// that ends its primitive without ever emitting on that stream/count
/// combination (e.g. a CTS `dEQP-VK.geometry.emit.*_emit_0_end_1` case)
/// calls only `EndPrimitive` -- already lowered to `feme.stage.stream.cut`
/// by `SPIRVToLLVMPatterns` by the time this pass runs -- and neither
/// reads nor writes a single stage-IO global. Confirm this still gets an
/// (empty) `!feme.signature` attached: `feme::cpu::GeometryWrapperPass`
/// (`GeometryWrapper.cpp`) hard-requires one on any geometry entry using a
/// stage op at all, a stream cut included, and previously never got one
/// here since the signature-building branch was scoped to entries with at
/// least one stage-IO global.
TEST(CanonicalizeStageTest, GeometryStreamCutOnlyEntryStillGetsASignature) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      call void @feme.stage.stream.cut(i32 0)
      ret void
    }
    declare void @feme.stage.stream.cut(i32)
    attributes #0 = { "feme.shader.stage"="geometry" }
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  EXPECT_TRUE(Sig->Elements.empty());
}

/// (Roadmap H91) A mesh entry that calls `SetMeshOutputsEXT(0, 0)` -- the
/// real shape a CTS `properties.{mesh,task}_{payload,shared_memory,
/// payload_and_shared_memory}_size` case's own mesh shader takes, since its
/// only real work is reading a task payload/shared memory back and writing
/// a pass/fail flag into an ordinary storage-buffer resource, never a
/// single per-vertex/per-primitive `Output` -- reads/writes no stage-IO
/// global at all, hitting the exact same "discovery loop found nothing,
/// signature-building branch above never ran" gap
/// `GeometryStreamCutOnlyEntryStillGetsASignature` above already covers
/// for geometry's own analogous stream-cut-only shape.
/// `feme::cpu::MeshOutputWrapperPass` is exactly as strict about requiring
/// an attached signature as `GeometryWrapperPass` is, so before this row's
/// own fix this left the mesh entry with no `!feme.signature` metadata at
/// all, later hitting `MeshOutputWrapperPass`'s own "requires attached
/// feme.signature metadata" diagnostic instead.
TEST(CanonicalizeStageTest, MeshSetOutputsOnlyEntryStillGetsASignature) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      call void @feme.stage.set_mesh_outputs(i32 0, i32 0)
      ret void
    }
    declare void @feme.stage.set_mesh_outputs(i32, i32)
    attributes #0 = { "feme.shader.stage"="mesh" }
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  EXPECT_TRUE(Sig->Elements.empty());
}

/// (Roadmap L131) A Fragment (or Vertex) entry that reads/writes no
/// stage-IO global at all -- e.g. a fragment shader that only reads a
/// push constant and writes a bound storage image via `imageStore`
/// (`dEQP-VK.pipeline.monolithic.push_constant.graphics_pipeline.
/// overwrite`'s own shape), or, as tested most minimally here, one that
/// does nothing at all -- hits the exact same "discovery loop found
/// nothing, signature-building branch above never ran" gap
/// `GeometryStreamCutOnlyEntryStillGetsASignature` above already covers
/// for geometry's own analogous stream-cut-only shape. Before this fix,
/// this left the entry with no `!feme.signature` metadata at all, later
/// hitting `feme::cpu::FragmentWrapperPass`'s own "requires attached
/// feme.signature metadata" diagnostic once it reached a stage op (every
/// fragment entry unconditionally uses one, via the masked-output-store/
/// return-masks calls `SPIRVToLLVMPatterns` always emits for
/// helper-invocation/quad semantics).
TEST(CanonicalizeStageTest, FragmentWithNoStageIOStillGetsASignature) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      ret void
    }
    attributes #0 = { "feme.shader.stage"="fragment" }
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  EXPECT_TRUE(Sig->Elements.empty());
}

/// (Roadmap L131) Unlike Geometry/Mesh (only ever routed through
/// `canonicalizeSPIRVStage`, with no DXIL-origin ambiguity to preserve), a
/// genuine DXIL-origin Vertex/Fragment entry is *also* dispatched here
/// (`CanonicalizeStagePass::run` always runs this function for every
/// Vertex/Fragment entry, alongside `canonicalizeDXILStage`) -- so
/// `FragmentWithNoStageIOStillGetsASignature`'s own fix must not clobber a
/// signature a DXIL-origin entry already has attached (e.g. from
/// `feme::dxil::MetadataRaisingPass`) with a fresh, incorrectly-empty one.
/// This test attaches a real, non-empty signature directly (standing in
/// for what `MetadataRaisingPass` would have already done for a genuine
/// DXIL-origin entry) before running the pass, and confirms it survives
/// unmodified.
TEST(CanonicalizeStageTest,
    FragmentWithPreAttachedSignatureIsNotClobbered) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 {
      ret void
    }
    attributes #0 = { "feme.shader.stage"="fragment" }
  )");
  ASSERT_TRUE(M);
  Function *F = M->getFunction("main");
  EntrySignature Existing;
  SignatureElement Elt;
  Elt.Direction = SignatureDirection::Output;
  Elt.Location = 0;
  Elt.ComponentCount = 4;
  Elt.ComponentType = SignatureComponentType::Float;
  Existing.Elements.push_back(Elt);
  dxil::setEntrySignature(*F, Existing);

  run(*M);

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);
  EXPECT_EQ(Sig->Elements[0].Direction, SignatureDirection::Output);
  ASSERT_TRUE(Sig->Elements[0].Location.has_value());
  EXPECT_EQ(*Sig->Elements[0].Location, 0u);
  EXPECT_EQ(Sig->Elements[0].ComponentCount, 4u);
}

/// (Roadmap H92) A mesh entry's own per-vertex `Output` block whose one
/// array member is *itself* dynamically indexed by a second, independent
/// loop variable -- `loc[pointIdx].elements[elemIdx] = ...`, the real
/// shape `dEQP-VK.mesh_shader.ext.properties.max_mesh_output_size_
/// with_payload_per_vertex_no_view_index`'s own mesh shader compiles a
/// per-vertex `layout(location=0) out LocationBlock loc[];` (`struct
/// LocationBlock { uvec4 elements[locationCount]; };`, `locationCount` a
/// spec constant already resolved to a compile-time array extent by the
/// time this pass runs) write into -- both the outer per-vertex array
/// dimension (`pointIdx`) and the inner `elements` array dimension
/// (`elemIdx`) are genuinely non-constant, not the single dynamic index
/// every other dynamically-indexed shape this file covers has. Before
/// H92's own fix, `getDynamicVertexIndexedAccess` only allowed the one,
/// outer (vertex) index to be non-constant -- any further non-constant
/// index made it bail out entirely, leaving this access unrewritten and
/// surfacing later as `feme-graphics-validate-stage`'s "unresolved
/// stage-IO global-variable access" diagnostic.
TEST(CanonicalizeStageTest, MeshStageCanonicalizesDoublyDynamicOutputStore) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    %struct.LocationBlock = type { [4 x <4 x i32>] }
    @loc = external addrspace(8) global [96 x %struct.LocationBlock], !spirv.Decorations !0
    define void @main(i32 %pointIdx, i32 %elemIdx, <4 x i32> %v) #0 {
      %p = getelementptr inbounds [96 x %struct.LocationBlock], ptr addrspace(8) @loc, i32 0, i32 %pointIdx, i32 0, i32 %elemIdx
      store <4 x i32> %v, ptr addrspace(8) %p
      ret void
    }
    attributes #0 = { "feme.shader.stage"="mesh" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  Argument *PointIdxArg = F->getArg(0);
  Argument *ElemIdxArg = F->getArg(1);

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);

  unsigned SeenStores = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    ++SeenStores;
    // Operand order: ElementID, Row, Component, Val, Vertex.
    EXPECT_EQ(CI->getArgOperand(1), ElemIdxArg);
    EXPECT_EQ(CI->getArgOperand(4), PointIdxArg);
  }
  EXPECT_EQ(SeenStores, 4u);
  // Unlike `MeshStageCanonicalizesOutputArrayStore` above (a compile-time
  // constant `Row`), this element's shadow value (roadmap H2e) is keyed
  // on a genuinely dynamic `Row` (`elemIdx`), so `ShadowValueMap::
  // getOrCreate` gives it a non-promotable, `RowCount`-sized array
  // alloca instead of one plain scalar alloca per row -- real `StoreInst`s
  // into that array legitimately remain after `PromoteMemToReg`, unlike
  // every other test in this file that only exercises a constant `Row`.
  // What matters here is that the original store directly through `@loc`
  // itself (the raw SPIR-V stage-IO global) is gone.
  for (Instruction &I : instructions(F)) {
    auto *SI = dyn_cast<StoreInst>(&I);
    if (!SI)
      continue;
    EXPECT_NE(SI->getPointerOperand()->stripPointerCasts(),
             M->getGlobalVariable("loc"));
  }
}

/// (Roadmap H110) A mesh entry's own per-primitive `Output` block with
/// exactly one primitive -- so its outer per-primitive array index is
/// always the compile-time constant `0`, unlike
/// `MeshStageCanonicalizesDoublyDynamicOutputStore` above's genuinely
/// dynamic outer index -- whose one struct member is itself an array
/// written through a loop-carried, genuinely non-constant index:
/// `ls[0].location_var[i] = ...`, the real shape
/// `dEQP-VK.mesh_shader.ext.properties.max_mesh_output_components`'s own
/// mesh shader compiles a per-primitive
/// `layout(location=0) perprimitiveEXT flat out LocationStruct ls[];`
/// (`struct LocationStruct { uvec4 location_var[maxLocations]; };`) write
/// into. Before this roadmap entry, `getDynamicVertexIndexedAccess`
/// rejected *any* constant outer index outright (leaving it for the
/// ordinary constant-offset path, which cannot fold the further
/// non-constant inner index either), and `getDynamicRowIndexedAccess`
/// explicitly excludes any `isDynamicIndexedArrayGlobal` global (to avoid
/// double-recognizing `getDynamicVertexIndexedAccess`'s own shape) -- so
/// this access fell through both functions entirely unresolved, surfacing
/// as `feme-graphics-validate-stage`'s "unresolved stage-IO
/// global-variable access" diagnostic.
TEST(CanonicalizeStageTest,
     MeshStageCanonicalizesConstantOuterDynamicInnerOutputStore) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    %struct.LocationStruct = type { [4 x <4 x i32>] }
    @ls = external addrspace(8) global [1 x %struct.LocationStruct], !spirv.Decorations !0
    define void @main(i32 %i, <4 x i32> %v) #0 {
      %p = getelementptr inbounds [1 x %struct.LocationStruct], ptr addrspace(8) @ls, i32 0, i32 0, i32 0, i32 %i
      store <4 x i32> %v, ptr addrspace(8) %p
      ret void
    }
    attributes #0 = { "feme.shader.stage"="mesh" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  Argument *IdxArg = F->getArg(0);

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);

  unsigned SeenStores = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    ++SeenStores;
    // Operand order: ElementID, Row, Component, Val, Vertex.
    EXPECT_EQ(CI->getArgOperand(1), IdxArg);
    auto *VertexConst = dyn_cast<ConstantInt>(CI->getArgOperand(4));
    ASSERT_NE(VertexConst, nullptr);
    EXPECT_TRUE(VertexConst->isZero());
  }
  EXPECT_EQ(SeenStores, 4u);
  // As in `MeshStageCanonicalizesDoublyDynamicOutputStore` above, the
  // genuinely dynamic `Row` (`i`) gives this element a non-promotable,
  // `RowCount`-sized array alloca rather than one plain scalar alloca per
  // row -- what matters is that the original store directly through
  // `@ls` itself is gone.
  for (Instruction &I : instructions(F)) {
    auto *SI = dyn_cast<StoreInst>(&I);
    if (!SI)
      continue;
    EXPECT_NE(SI->getPointerOperand()->stripPointerCasts(),
              M->getGlobalVariable("ls"));
  }
}

/// (Roadmap H76) The real shape a `dEQP-VK.mesh_shader.ext.smoke.fast_lib.
/// depth_only_points_position_components`/`depth_only_triangles_position_
/// components` mesh entry's own per-component position write compiles
/// into: `gl_MeshVerticesEXT[outIndex].gl_Position.x = ...` (and `.y`/`.z`/
/// `.w` likewise), where `outIndex` -- unlike every other
/// constant-vertex-index test in this file -- is a genuinely dynamic
/// per-invocation value (`col * primitiveVertices + i`, `col` itself
/// `gl_LocalInvocationIndex`). `getDynamicVertexIndexedAccess`'s own
/// constant-index loop (peeling whatever follows the one non-constant
/// vertex index) only ever handled `StructType` (a builtin interface
/// block's own member) and `ArrayType` (a further-nested array
/// dimension) -- a `FixedVectorType` (the vector-component index this
/// per-component write's own trailing `i32 0`/`1`/`2`/`3` GEP index
/// walks into, once `gl_Position`'s own struct member has already been
/// peeled) fell through to the function's final `return std::nullopt`,
/// leaving the whole access unrewritten and surfacing later as
/// `feme-graphics-validate-stage`'s "unresolved stage-IO global-variable
/// access" diagnostic -- exactly this milestone's own real CTS failures.
/// Fixed by adding a `FixedVectorType` case to that loop, mirroring
/// `resolveRowComponent`'s own vector-component byte-offset accumulation.
TEST(CanonicalizeStageTest,
     ThreadsDynamicVertexIndexThroughVectorComponentOutputStore) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_mesh_verts = external addrspace(8) global [64 x { <4 x float>, float }], !feme.spirv.MemberDecorations !10
    define void @main(i32 %outIndex, float %x, float %y, float %z, float %w) #0 {
      %px = getelementptr inbounds [64 x { <4 x float>, float }], ptr addrspace(8) @gl_mesh_verts, i32 0, i32 %outIndex, i32 0, i32 0
      store float %x, ptr addrspace(8) %px
      %py = getelementptr inbounds [64 x { <4 x float>, float }], ptr addrspace(8) @gl_mesh_verts, i32 0, i32 %outIndex, i32 0, i32 1
      store float %y, ptr addrspace(8) %py
      %pz = getelementptr inbounds [64 x { <4 x float>, float }], ptr addrspace(8) @gl_mesh_verts, i32 0, i32 %outIndex, i32 0, i32 2
      store float %z, ptr addrspace(8) %pz
      %pw = getelementptr inbounds [64 x { <4 x float>, float }], ptr addrspace(8) @gl_mesh_verts, i32 0, i32 %outIndex, i32 0, i32 3
      store float %w, ptr addrspace(8) %pw
      ret void
    }
    attributes #0 = { "feme.shader.stage"="mesh" }
    !10 = !{!11, !12}
    !11 = !{i32 0, !13}
    !12 = !{i32 1, !14}
    !13 = !{!15}
    !15 = !{i32 11, i32 0}
    !14 = !{!16}
    !16 = !{i32 11, i32 1}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  Argument *OutIndexArg = F->getArg(0);

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 2u);
  EXPECT_EQ(Sig->Elements[0].SystemValue, SignatureSystemValue::Position);
  EXPECT_EQ(Sig->Elements[0].ComponentCount, 4u);

  unsigned SeenStores = 0;
  SmallVector<uint64_t, 4> SeenComponents;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    ++SeenStores;
    EXPECT_EQ(cast<ConstantInt>(CI->getArgOperand(0))->getZExtValue(),
              Sig->Elements[0].ElementID);
    auto *Component = dyn_cast<ConstantInt>(CI->getArgOperand(2));
    ASSERT_TRUE(Component);
    SeenComponents.push_back(Component->getZExtValue());
    EXPECT_EQ(CI->getArgOperand(4), OutIndexArg);
  }
  EXPECT_EQ(SeenStores, 4u);
  llvm::sort(SeenComponents);
  EXPECT_EQ(SeenComponents, (SmallVector<uint64_t, 4>{0, 1, 2, 3}));
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<StoreInst>(&I));
}

/// (Roadmap H6i) `CanonicalizeStagePass::run`'s stage filter now accepts
/// `ShaderStage::Mesh`, routing it through `canonicalizeSPIRVStage` the
/// same way `ThreadsDynamicVertexIndexIntoOutputStore` above already
/// exercised with a `"vertex"`-tagged stand-in (the filter did not accept
/// `Mesh` yet when that test was written, roadmap H6b). Re-run with a
/// genuine `"mesh"` stage attribute to confirm the whole pass -- not just
/// `canonicalizeSPIRVStage` called directly -- now actually reaches a mesh
/// entry's own dynamically-indexed per-vertex `Output`-array store.
TEST(CanonicalizeStageTest, MeshStageCanonicalizesOutputArrayStore) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @out_verts = external addrspace(8) global [3 x <4 x float>], !spirv.Decorations !0
    define void @main(i32 %i, <4 x float> %v) #0 {
      %p = getelementptr inbounds [3 x <4 x float>], ptr addrspace(8) @out_verts, i32 0, i32 %i
      store <4 x float> %v, ptr addrspace(8) %p
      ret void
    }
    attributes #0 = { "feme.shader.stage"="mesh" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  Argument *IArg = F->getArg(0);

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);

  unsigned SeenStores = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    ++SeenStores;
    EXPECT_EQ(CI->getArgOperand(4), IArg);
    EXPECT_FALSE(isa<Constant>(CI->getArgOperand(4)));
  }
  EXPECT_EQ(SeenStores, 4u);
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<StoreInst>(&I));
}

/// (Roadmap H6j) A real `dEQP-VK.mesh_shader.ext.in_out.*` case's plain
/// (non-block) per-vertex output varying (e.g. `layout(location=0) out
/// vec4 v_color[];`) reflects `RowCount`/`ComponentCount` for the *fragment-
/// visible* per-vertex shape (1, 4), not the outer per-vertex array extent
/// (`OutputVertices`, here 3) `getStageIORowShape` would otherwise fold in
/// -- unlike `MeshStageCanonicalizesOutputArrayStore` above, which only
/// checks the store rewrite itself and does not assert on the resulting
/// signature's shape. Before this row's own fix, this element's `RowCount`
/// was wrongly 3 (the array extent), disagreeing with the fragment stage's
/// own unarrayed `vec4` input at the same location -- `GraphicsPipeline.
/// cpp`'s `validateStageInterfaces`/`feme::graphics::executeDraws`'s own
/// varying-linking loop, both of which compare `RowCount` by `Location`
/// across stages -- and failing at `vkQueueSubmit` with "vertex output and
/// fragment input at location %u disagree on component/row count or
/// type" despite both sides sharing the same `layout(location=...)`.
/// `RowCountIsVertexArray` stays `false`: the array dimension is peeled
/// off here (like a builtin interface block's own per-member element),
/// not folded into `RowCount` and flagged.
TEST(CanonicalizeStageTest, MeshStagePeelsPerVertexArrayFromOutputRowCount) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @out_verts = external addrspace(8) global [3 x <4 x float>], !spirv.Decorations !0
    define void @main(i32 %i, <4 x float> %v) #0 {
      %p = getelementptr inbounds [3 x <4 x float>], ptr addrspace(8) @out_verts, i32 0, i32 %i
      store <4 x float> %v, ptr addrspace(8) %p
      ret void
    }
    attributes #0 = { "feme.shader.stage"="mesh" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);
  EXPECT_EQ(Sig->Elements[0].Location, 0u);
  EXPECT_EQ(Sig->Elements[0].RowCount, 1u);
  EXPECT_EQ(Sig->Elements[0].ComponentCount, 4u);
  EXPECT_FALSE(Sig->Elements[0].RowCountIsVertexArray);
}

/// (Roadmap H29g) A hull entry's own plain (non-block) per-control-point
/// output varying (e.g. `layout(location=0) out vec4 vtxColor[];` against
/// `layout(vertices = 3) out;`) takes the same treatment as the mesh shape
/// above and for the same reason: its outer array dimension is the output
/// patch's own control point count, not a matrix row count, and the domain
/// stage links against it by `Location` expecting the single control point
/// each of its own inputs describes. Before this row's own fix this
/// element's `RowCount` was wrongly 3, failing at `vkQueueSubmit` with
/// "hull stage output -> domain stage input: element %u and its producer
/// element %u disagree on component/row count or type".
TEST(CanonicalizeStageTest,
     HullStagePeelsPerControlPointArrayFromOutputRowCount) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @out_cps = external addrspace(8) global [3 x <4 x float>], !spirv.Decorations !0
    define void @main(i32 %i, <4 x float> %v) #0 {
      %p = getelementptr inbounds [3 x <4 x float>], ptr addrspace(8) @out_cps, i32 0, i32 %i
      store <4 x float> %v, ptr addrspace(8) %p
      ret void
    }
    attributes #0 = { "feme.shader.stage"="hull" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));

  std::optional<EntrySignature> Sig =
      dxil::getEntrySignature(*M->getFunction("main"));
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);
  EXPECT_EQ(Sig->Elements[0].Location, 0u);
  EXPECT_EQ(Sig->Elements[0].RowCount, 1u);
  EXPECT_EQ(Sig->Elements[0].ComponentCount, 4u);
  EXPECT_FALSE(Sig->Elements[0].RowCountIsVertexArray);
}

/// (Roadmap L24(b)) `gl_TessLevelOuter`/`gl_TessLevelInner` (`BuiltIn
/// TessLevelOuter`/`TessLevelInner`, always `Patch`-decorated) are *not*
/// shaped like the per-control-point output array
/// `HullStagePeelsPerControlPointArrayFromOutputRowCount` above covers --
/// every one of their (up to four) rows is a genuine, independently
/// meaningful whole-patch tess factor, not one row per control point --
/// so `PerInvocationOutputArray`'s peeling must not apply to them. Before
/// this fix, this element's `RowCount` was wrongly collapsed to `1`
/// (`std::ceil`/`computeSegmentCount`-fed `feme::graphics::TessFactors::
/// Edges[1]` and beyond then silently stuck at its `1.0` default,
/// undercounting real per-line tessellation-factor rows) purely because
/// this global happens to share the same address space (8) and stage
/// (`Hull`) `PerInvocationOutputArray` otherwise recognizes -- exactly the
/// gap `Graphics/IsolineDomainTessellation.test` (roadmap L24(b)) hit.
/// Mixes in a genuine per-control-point output write too (no barrier
/// between them, the same barrierless-mixed-frequency shape
/// `NoBarrierMixedFrequencyEntryWithDynamicVertexIndexedStoreIsSplitAndPruned`
/// above already exercises) so `splitBarrierlessTessellationControlEntry`
/// produces a real `main.patchconstant` sibling to read the `TessFactorEdge`
/// element's `RowCount` off of.
TEST(CanonicalizeStageTest,
     HullStageDoesNotPeelPatchTessFactorOutputRowCount) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @out_cps = external addrspace(8) global [3 x <4 x float>], !spirv.Decorations !0
    @gl_TessLevelOuter = external addrspace(8) global [4 x float], !spirv.Decorations !1
    define void @main(i32 %i, <4 x float> %v) #0 {
      %p = getelementptr inbounds [3 x <4 x float>], ptr addrspace(8) @out_cps, i32 0, i32 %i
      store <4 x float> %v, ptr addrspace(8) %p
      %p0 = getelementptr inbounds [4 x float], ptr addrspace(8) @gl_TessLevelOuter, i32 0, i32 0
      store float 1.0, ptr addrspace(8) %p0
      %p1 = getelementptr inbounds [4 x float], ptr addrspace(8) @gl_TessLevelOuter, i32 0, i32 1
      store float 4.0, ptr addrspace(8) %p1
      ret void
    }
    attributes #0 = { "feme.shader.stage"="hull" }
    !0 = !{!2}
    !1 = !{!3, !4}
    !2 = !{i32 30, i32 0}
    !3 = !{i32 11, i32 11}
    !4 = !{i32 15}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));

  Function *PatchConstant = M->getFunction("main.patchconstant");
  ASSERT_TRUE(PatchConstant);
  std::optional<EntrySignature> PCSig =
      dxil::getEntrySignature(*PatchConstant);
  ASSERT_TRUE(PCSig.has_value());
  ASSERT_EQ(PCSig->Elements.size(), 1u);
  EXPECT_EQ(PCSig->Elements[0].SystemValue,
            SignatureSystemValue::TessFactorEdge);
  EXPECT_EQ(PCSig->Elements[0].RowCount, 4u);
  EXPECT_FALSE(PCSig->Elements[0].RowCountIsVertexArray);
}

/// (Roadmap L24(b)) The `Input`-side counterpart of the fix above: a
/// Domain stage's own `gl_TessLevelOuter` read-back must not be flagged
/// `RowCountIsVertexArray` either, even though it is an address-space-7
/// (`Input`) array on a stage (`Domain`) `isPerVertexArrayInputGlobal`
/// otherwise treats as per-vertex-arrayed (e.g. `gl_in[]`-shaped control
/// points) -- it is `Patch`-decorated, the same whole-patch (not
/// per-vertex) shape as the `Output`-side test above. Before this fix,
/// `StageLink.cpp`'s `effectiveRowCount` folded this element's real
/// `RowCount` (4) down to `1` when linking it against the Hull stage's own
/// producer, a spurious `vkQueueSubmit`-time "disagree on component/row
/// count or type" -- `Feature/Semantics/HullSystemValues.test`'s own
/// regression while fixing the `Output`-side row above, since before it,
/// both sides happened to independently (for different reasons)
/// mis-collapse to `RowCount == 1` and coincidentally agree.
TEST(CanonicalizeStageTest,
     DomainStageDoesNotTreatPatchTessFactorInputAsPerVertexArray) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_TessLevelOuter = external addrspace(7) constant [4 x float], !spirv.Decorations !0
    @gl_out_pos = external addrspace(8) global <4 x float>, !spirv.Decorations !1
    define void @main() #0 {
      %tf = load [4 x float], ptr addrspace(7) @gl_TessLevelOuter
      %tf0 = extractvalue [4 x float] %tf, 0
      %v = insertelement <4 x float> poison, float %tf0, i32 0
      store <4 x float> %v, ptr addrspace(8) @gl_out_pos
      ret void
    }
    attributes #0 = { "feme.shader.stage"="domain" }
    !0 = !{!2, !3}
    !1 = !{!4}
    !2 = !{i32 11, i32 11}
    !3 = !{i32 15}
    !4 = !{i32 11, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));

  std::optional<EntrySignature> Sig =
      dxil::getEntrySignature(*M->getFunction("main"));
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 2u);
  const SignatureElement &TessLevelOuter = Sig->Elements[0];
  EXPECT_EQ(TessLevelOuter.SystemValue, SignatureSystemValue::TessFactorEdge);
  EXPECT_EQ(TessLevelOuter.RowCount, 4u);
  EXPECT_FALSE(TessLevelOuter.RowCountIsVertexArray);
}

/// (Roadmap H6k) A real `dEQP-VK.mesh_shader.ext.in_out.*` mesh entry's own
/// per-vertex output store is not always dynamically indexed the way
/// `MeshStageCanonicalizesOutputArrayStore` above models it -- glslang
/// commonly unrolls a small, compile-time-bounded per-vertex output loop
/// into one *constant*-indexed store per vertex instead (`out_verts[1] =
/// ...`, not `out_verts[i] = ...`). Before this row's own fix,
/// `resolveStageIOAccess`'s ordinary constant-offset path folded that
/// constant index into an ordinary `Row` operand rather than `Vertex` --
/// exactly the roadmap H6b-era treatment deliberately kept for every
/// *other* stage's own genuine per-row matrix output store, but wrong here
/// because a mesh entry's plain `Output` global's `RowCount` has been
/// peeled to the fragment-visible per-vertex shape (roadmap H6j, `1` for a
/// `vec4`) rather than the array's own extent: a constant vertex index
/// greater than 0 folded into `Row` this way silently exceeds that
/// `RowCount`, corrupting `feme::graphics::StageStorage`'s own storage
/// past its allocated bounds at runtime (roadmap H6k's own named
/// heap-corruption crash) rather than being rejected or handled correctly.
/// Confirms the fix directly: a constant `out_verts[1]` store's own
/// `feme.stage.output.store` call now threads a constant `1` through the
/// `Vertex` operand (index 4), not `Row` (index 1, which must stay the
/// ordinary default `0`).
TEST(CanonicalizeStageTest, FoldsConstantVertexIndexIntoOutputStoreForMesh) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @out_verts = external addrspace(8) global [3 x <4 x float>], !spirv.Decorations !0
    define void @main(<4 x float> %v) #0 {
      %p = getelementptr inbounds [3 x <4 x float>], ptr addrspace(8) @out_verts, i32 0, i32 1
      store <4 x float> %v, ptr addrspace(8) %p
      ret void
    }
    attributes #0 = { "feme.shader.stage"="mesh" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);
  EXPECT_EQ(Sig->Elements[0].RowCount, 1u);

  unsigned SeenStores = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    ++SeenStores;
    auto *Row = dyn_cast<ConstantInt>(CI->getArgOperand(1));
    ASSERT_TRUE(Row);
    EXPECT_EQ(Row->getZExtValue(), 0u);
    auto *Vertex = dyn_cast<ConstantInt>(CI->getArgOperand(4));
    ASSERT_TRUE(Vertex);
    EXPECT_EQ(Vertex->getZExtValue(), 1u);
  }
  EXPECT_EQ(SeenStores, 4u);
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<StoreInst>(&I));
}

/// (Roadmap H6k) The single-member-block counterpart to
/// `FoldsConstantVertexIndexIntoOutputStoreForMesh` above: a real
/// `dEQP-VK.mesh_shader.ext.in_out.*` mesh entry's `gl_MeshVerticesEXT`
/// (`out gl_MeshPerVertexEXT { vec4 gl_Position; } gl_MeshVerticesEXT[];`)
/// is a single-member builtin interface block (one `!feme.spirv.
/// MemberDecorations`-decorated member, `gl_Position`), not a plain
/// per-vertex array -- `addElements`'s own block-decompose path
/// (`isSPIRVStageIOGlobal`'s `MemberDecorations` branch) still assigns it
/// exactly one `ElementID`, same as a plain global would, but reaches
/// `resolveStageIOAccess` down the "block" side rather than the "plain
/// array" one `FoldsConstantVertexIndexIntoOutputStoreForMesh` exercises.
/// This is the *exact* shape a real, glslang-compiled
/// `dEQP-VK.mesh_shader.ext.in_out.32_bits_only.permutation_1.mesh_only`
/// case's own `gl_MeshVerticesEXT[k].gl_Position = ...` constant-indexed,
/// compile-time-unrolled store takes (confirmed against a real `deqp-vk`
/// run's own SPIR-V disassembly) -- the specific real-world shape this
/// row's own fix (extending `isPerVertexArrayMeshOutputGlobal` to cover a
/// builtin block, not just a plain array) was needed to unblock; the
/// earlier, narrower fix (plain-array-only) left this exact shape still
/// routing through the ordinary matrix-`Row` fold and still corrupting
/// `StageStorage` at runtime for every real mesh case using
/// `gl_MeshVerticesEXT`/`gl_MeshPrimitivesEXT`.
TEST(CanonicalizeStageTest,
     FoldsConstantVertexIndexIntoSingleMemberInterfaceBlockOutputStore) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_mesh_verts = external addrspace(8) global [4 x { <4 x float> }], !feme.spirv.MemberDecorations !10
    define void @main(<4 x float> %v) #0 {
      %p = getelementptr inbounds [4 x { <4 x float> }], ptr addrspace(8) @gl_mesh_verts, i32 0, i32 1, i32 0
      store <4 x float> %v, ptr addrspace(8) %p
      ret void
    }
    attributes #0 = { "feme.shader.stage"="mesh" }
    !10 = !{!11}
    !11 = !{i32 0, !12}
    !12 = !{!13}
    !13 = !{i32 11, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);
  EXPECT_EQ(Sig->Elements[0].SystemValue, SignatureSystemValue::Position);
  EXPECT_EQ(Sig->Elements[0].RowCount, 1u);
  EXPECT_EQ(Sig->Elements[0].ComponentCount, 4u);

  unsigned SeenStores = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    ++SeenStores;
    auto *Row = dyn_cast<ConstantInt>(CI->getArgOperand(1));
    ASSERT_TRUE(Row);
    EXPECT_EQ(Row->getZExtValue(), 0u);
    auto *Vertex = dyn_cast<ConstantInt>(CI->getArgOperand(4));
    ASSERT_TRUE(Vertex);
    EXPECT_EQ(Vertex->getZExtValue(), 1u);
  }
  EXPECT_EQ(SeenStores, 4u);
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<StoreInst>(&I));
}

/// (Roadmap H6l) The exact shape a real
/// `dEQP-VK.mesh_shader.ext.builtin.cull_primitives` mesh entry's own
/// `gl_MeshVerticesEXT[k].gl_Position = ...` constant-indexed,
/// compile-time-unrolled per-vertex store takes once its own
/// `gl_MeshPerVertexEXT` block carries all four of `gl_PerVertex`'s
/// members (`gl_Position`/`gl_PointSize`/`gl_ClipDistance`/
/// `gl_CullDistance`), not just
/// `FoldsConstantVertexIndexIntoSingleMemberInterfaceBlockOutputStore`'s
/// `gl_Position`-only shape. `{<4 x float>, float, [1 x float], [1 x
/// float]}`'s own `StructLayout` places `gl_Position` at byte 0,
/// `gl_PointSize` at 16, `gl_ClipDistance` at 20 and `gl_CullDistance` at
/// 24 (the same offsets `RecognizesInterfaceBlockPerMemberByteOffsetAccess`
/// above already covers for one, unarrayed instance) -- so *this* struct's
/// own last member ends at byte 28, not the 32 `DataLayout::
/// getTypeAllocSize` reports once the struct's own leading `<4 x float>`
/// member forces 16-byte alignment padding at its tail. Before this row,
/// `resolveStageIOAccess`'s constant-vertex-index fold used that
/// ABI-padded 32 as `VertexSize`, so vertex *1*'s own `gl_Position` (real,
/// SPIR-V-embedded byte offset 28) resolved with `VertexIdx == 0` and
/// `Residual == 28` -- landing past `gl_Position`'s own member (offset 0)
/// and inside `gl_CullDistance`'s (offset 24, one 4-byte element), an
/// out-of-range `Row`/`Component` for that 1-element member, exactly this
/// row's own `feme-graphics-validate-stage` diagnostic. Fixed by
/// `getPackedMeshElementSize`, which reports the tightly packed 28 --
/// matching the real embedded offsets -- instead.
TEST(CanonicalizeStageTest,
     FoldsConstantVertexIndexIntoMultiMemberInterfaceBlockOutputStore) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_mesh_verts = external addrspace(8) global [2 x { <4 x float>, float, [1 x float], [1 x float] }], !feme.spirv.MemberDecorations !10
    define void @main(<4 x float> %v) #0 {
      %p = getelementptr inbounds [2 x { <4 x float>, float, [1 x float], [1 x float] }], ptr addrspace(8) @gl_mesh_verts, i32 0, i32 1, i32 0
      store <4 x float> %v, ptr addrspace(8) %p
      ret void
    }
    attributes #0 = { "feme.shader.stage"="mesh" }
    !10 = !{!11, !12, !13, !14}
    !11 = !{i32 0, !15}
    !12 = !{i32 1, !16}
    !13 = !{i32 2, !17}
    !14 = !{i32 3, !18}
    !15 = !{!19}
    !19 = !{i32 11, i32 0}
    !16 = !{!20}
    !20 = !{i32 11, i32 1}
    !17 = !{!21}
    !21 = !{i32 11, i32 3}
    !18 = !{!22}
    !22 = !{i32 11, i32 4}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 4u);
  EXPECT_EQ(Sig->Elements[0].SystemValue, SignatureSystemValue::Position);
  EXPECT_EQ(Sig->Elements[0].ComponentCount, 4u);

  unsigned SeenStores = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    ++SeenStores;
    EXPECT_EQ(cast<ConstantInt>(CI->getArgOperand(0))->getZExtValue(),
              Sig->Elements[0].ElementID);
    auto *Vertex = dyn_cast<ConstantInt>(CI->getArgOperand(4));
    ASSERT_TRUE(Vertex);
    EXPECT_EQ(Vertex->getZExtValue(), 1u);
  }
  EXPECT_EQ(SeenStores, 4u);
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<StoreInst>(&I));
}

/// (Roadmap H6l) The plain-array counterpart of
/// `FoldsConstantVertexIndexIntoMultiMemberInterfaceBlockOutputStore`
/// above: a real `dEQP-VK.mesh_shader.ext.builtin.cull_primitives` mesh
/// entry's own `gl_PrimitiveTriangleIndicesEXT[k] = ...` constant-indexed
/// store addresses a `[N x <3 x i32>]` (`uvec3[]`), whose own element
/// (`uvec3`) allocates to 16 bytes (`DataLayout::getTypeAllocSize` pads a
/// 3-wide vector up to a 4-wide SIMD register) but is addressed 12 bytes
/// apart in the real, SPIR-V-embedded offsets (`uvec3`'s own tightly
/// packed 3-`i32` size) -- the same ABI-vs-packed gap
/// `FoldsConstantVertexIndexIntoMultiMemberInterfaceBlockOutputStore`
/// covers for a struct-shaped element, but for a vector-shaped one
/// instead. Before this row, primitive 2's own real byte offset (24)
/// divided by the ABI-padded 16 misrouted to `VertexIdx == 1` (not 2) --
/// silently misdirecting which primitive's own triangle indices a real
/// mesh entry's store actually lands on, since `Vertex` (unlike `Row`/
/// `Component`) is never range-checked by `ValidateStage.cpp`.
TEST(CanonicalizeStageTest,
     FoldsConstantVertexIndexIntoPlainVectorArrayOutputStoreWithPadding) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_prim_tri_indices = external addrspace(8) global [4 x <3 x i32>], !spirv.Decorations !0
    define void @main(<3 x i32> %v) #0 {
      %p = getelementptr inbounds [4 x <3 x i32>], ptr addrspace(8) @gl_prim_tri_indices, i32 0, i32 2
      store <3 x i32> %v, ptr addrspace(8) %p
      ret void
    }
    attributes #0 = { "feme.shader.stage"="mesh" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);
  EXPECT_EQ(Sig->Elements[0].ComponentCount, 3u);

  unsigned SeenStores = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    ++SeenStores;
    auto *Vertex = dyn_cast<ConstantInt>(CI->getArgOperand(4));
    ASSERT_TRUE(Vertex);
    EXPECT_EQ(Vertex->getZExtValue(), 2u);
  }
  // `uvec3`'s 3 components each get their own `Row`-0 store (see
  // `loadStageIOValue`/`storeStageIOValue`'s own component recursion),
  // all sharing the one, correctly-folded `Vertex` operand this test
  // exists to check.
  EXPECT_EQ(SeenStores, 3u);
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<StoreInst>(&I));
}

/// (Roadmap H29r) The three `VK_EXT_mesh_shader` primitive-index builtins
/// (`gl_PrimitiveTriangleIndicesEXT`, SPIR-V `BuiltIn` 5294, plus its line
/// (5295) and point (5296) siblings) must reflect as
/// `SignatureSystemValue::PrimitiveIndices` at `PerPrimitive` frequency.
/// This is what lets `MeshOutputWrapperPass` route the resulting output
/// store into `FemeMeshArgs::PrimitiveIndices` -- a flat, primitive-major
/// `uint32_t` array of its own -- rather than into the per-vertex/
/// per-primitive *attribute* storage every other mesh output uses. Before
/// this row these three mapped to `None`, so a real
/// `gl_PrimitiveTriangleIndicesEXT[i] = uvec3(...)` write landed in the
/// per-vertex attribute block and `PrimitiveIndices` stayed at its
/// zero-initialized default, degenerating every emitted primitive to
/// "all vertices are vertex 0" (see `MeshOutputWrapper.h`'s file comment,
/// whose "left open by this row" note this row closes).
TEST(CanonicalizeStageTest,
     ClassifiesMeshPrimitiveIndexBuiltinsAsPrimitiveIndices) {
  for (auto [BuiltIn, Components] :
       {std::pair<unsigned, unsigned>{5294, 3}, {5295, 2}, {5296, 1}}) {
    LLVMContext Ctx;
    std::string IR = formatv(R"(
      @gl_prim_indices = external addrspace(8) global [2 x <{0} x i32>], !spirv.Decorations !0
      define void @main(<{0} x i32> %v) #0 {{
        %p = getelementptr inbounds [2 x <{0} x i32>], ptr addrspace(8) @gl_prim_indices, i32 0, i32 1
        store <{0} x i32> %v, ptr addrspace(8) %p
        ret void
      }
      attributes #0 = {{ "feme.shader.stage"="mesh" }
      !0 = !{{!1}
      !1 = !{{i32 11, i32 {1}}
    )",
                             Components, BuiltIn);
    std::unique_ptr<Module> M = parseIR(Ctx, IR);
    ASSERT_TRUE(M) << "BuiltIn " << BuiltIn;
    EXPECT_TRUE(run(*M)) << "BuiltIn " << BuiltIn;
    Function *F = M->getFunction("main");

    std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
    ASSERT_TRUE(Sig.has_value()) << "BuiltIn " << BuiltIn;
    ASSERT_EQ(Sig->Elements.size(), 1u) << "BuiltIn " << BuiltIn;
    EXPECT_EQ(Sig->Elements[0].SystemValue,
              SignatureSystemValue::PrimitiveIndices)
        << "BuiltIn " << BuiltIn;
    // Per-primitive by definition, even though SPIR-V does not also
    // decorate these three `PerPrimitiveEXT`.
    EXPECT_EQ(Sig->Elements[0].Frequency, SignatureFrequency::PerPrimitive)
        << "BuiltIn " << BuiltIn;
    // The topology's own vertices-per-primitive: 3/2/1 for triangles/
    // lines/points.
    EXPECT_EQ(Sig->Elements[0].ComponentCount, Components)
        << "BuiltIn " << BuiltIn;
  }
}

/// (Roadmap H6m) The exact shape a real
/// `dEQP-VK.mesh_shader.ext.builtin.cull_primitives` mesh entry's own
/// `gl_MeshPrimitivesEXT[i].gl_CullPrimitiveEXT = %v` store takes: SPIR-V's
/// `OpTypeBool` (`gl_CullPrimitiveEXT`'s own declared GLSL `bool`,
/// `VK_EXT_mesh_shader`'s per-primitive cull builtin, `BuiltIn` code 4485)
/// is LLVM `i1`, which `StageStorage::buildStageStorage` has no
/// addressable layout for -- its per-element strides are all hard-coded
/// to a 4-byte scalar -- and previously reached it unchanged, failing
/// `vkQueueSubmit` with "stage element N has a 1-bit scalar; only 32-bit
/// elements are implemented yet" now that H6l's own fix lets this case
/// clear `feme-graphics-validate-stage` for the first time. Fixed by
/// canonicalizing the `i1` scalar to an ordinary 32-bit element at this
/// SPIR-V-to-`feme.stage.*` boundary (`getComponentType`, `loadStageIOValue`/
/// `storeStageIOValue`), mirroring how a real GPU driver represents a
/// shader-visible `bool` in memory: the reflected `SignatureElement` is
/// `{Bool, 32}`, the emitted `feme.stage.output.store`'s value operand is
/// the `i1` zero-extended to `i32`, and `buildStageStorage` now succeeds
/// building storage for it instead of erroring.
TEST(CanonicalizeStageTest,
     CanonicalizesBoolPerPrimitiveOutputStoreToA32BitElement) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_mesh_prims = external addrspace(8) global [4 x { i1 }], !feme.spirv.MemberDecorations !10
    define void @main(i32 %i, i1 %v) #0 {
      %p = getelementptr inbounds [4 x { i1 }], ptr addrspace(8) @gl_mesh_prims, i32 0, i32 %i, i32 0
      store i1 %v, ptr addrspace(8) %p
      ret void
    }
    attributes #0 = { "feme.shader.stage"="mesh" }
    !10 = !{!11}
    !11 = !{i32 0, !12}
    !12 = !{!13, !14}
    !13 = !{i32 11, i32 4485}
    !14 = !{i32 5271}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  Argument *IArg = F->getArg(0);

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);
  EXPECT_EQ(Sig->Elements[0].ComponentType, SignatureComponentType::Bool);
  EXPECT_EQ(Sig->Elements[0].BitWidth, 32u);

  unsigned SeenStores = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    ++SeenStores;
    EXPECT_EQ(CI->getArgOperand(4), IArg);
    Value *StoredVal = CI->getArgOperand(3);
    EXPECT_TRUE(StoredVal->getType()->isIntegerTy(32));
    auto *ZExt = dyn_cast<ZExtInst>(StoredVal);
    ASSERT_TRUE(ZExt);
    EXPECT_TRUE(ZExt->getOperand(0)->getType()->isIntegerTy(1));
  }
  EXPECT_EQ(SeenStores, 1u);

  // `StageStorage::buildStageStorage` -- previously erroring "stage
  // element 0 has a 1-bit scalar; only 32-bit elements are implemented
  // yet" on this exact signature -- now succeeds, confirming the fix all
  // the way through the boundary this row's own scope covers.
  Expected<StageStorage> Storage = buildStageStorage(
      *Sig, SignatureDirection::Output, /*InvocationCount=*/4);
  ASSERT_THAT_EXPECTED(Storage, Succeeded());
  EXPECT_EQ(Storage->Elements[0].BitWidth, 32u);
  EXPECT_EQ(Storage->Elements[0].ScalarKind,
            static_cast<uint32_t>(cpu::StageLayoutScalarKind::Bool));
}

/// (Roadmap L201(a)) A 16-bit scalar integer (SPIR-V's `OpTypeInt 16`,
/// LLVM `i16`) stage-IO input/output canonicalizes to a 32-bit element the
/// same way `i1` does just above, rather than surviving to
/// `StageStorage::buildStageStorage` at its true 16-bit width (which
/// previously errored `"stage element 0 has a 16-bit scalar; only 32-bit
/// (or, for a float, 16-bit widened) elements are implemented yet"`,
/// exactly the message a real CTS run of
/// `dEQP-VK.spirv_assembly.instruction.graphics.16bit_storage.
/// input_output_int_16_to_16.scalar_sint0_frag` hit before this fix): the
/// reflected `SignatureElement` is `{SInt, 32}`, the emitted
/// `feme.stage.output.store`'s value operand is the `i16` zero-extended
/// to `i32` -- deliberately bit-preserving, not numeric, regardless of
/// this element's own `SignatureComponentType::SInt` tag: this same CTS
/// group's own `scalar_sint*` cases are declared `OpTypeInt 16 1` yet
/// (per that source file's own comment) still require bit-exact, not
/// numeric, round-tripping, so a numeric `sext` here is wrong (an
/// earlier version of this fix tried it, which broke the sibling
/// `scalar_uint*`/`vector_uint*` cases that share this same
/// `SignatureComponentType::SInt` tag instead) -- and the mirrored
/// `feme.stage.input.load` truncated back down to `i16`, and
/// `buildStageStorage` now succeeds building storage for it instead of
/// erroring.
TEST(CanonicalizeStageTest,
     CanonicalizesInt16StageIOScalarToA32BitElement) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @in_var = external addrspace(7) constant i16, !spirv.Decorations !0
    @out_var = external addrspace(8) global i16, !spirv.Decorations !1
    define void @main() #0 {
      %v = load i16, ptr addrspace(7) @in_var
      store i16 %v, ptr addrspace(8) @out_var
      ret void
    }
    attributes #0 = { "feme.shader.stage"="fragment" }
    !0 = !{!2}
    !1 = !{!3}
    !2 = !{i32 30, i32 0}
    !3 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 2u);
  EXPECT_EQ(Sig->Elements[0].ComponentType, SignatureComponentType::SInt);
  EXPECT_EQ(Sig->Elements[0].BitWidth, 32u);
  EXPECT_EQ(Sig->Elements[1].ComponentType, SignatureComponentType::SInt);
  EXPECT_EQ(Sig->Elements[1].BitWidth, 32u);

  unsigned SeenLoads = 0, SeenStores = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind))
      continue;
    if (Kind == StageOpKind::InputLoad) {
      ++SeenLoads;
      EXPECT_TRUE(CI->getType()->isIntegerTy(32));
    }
    if (Kind == StageOpKind::OutputStore) {
      ++SeenStores;
      Value *StoredVal = CI->getArgOperand(3);
      EXPECT_TRUE(StoredVal->getType()->isIntegerTy(32));
      auto *ZExt = dyn_cast<ZExtInst>(StoredVal);
      ASSERT_TRUE(ZExt);
      EXPECT_TRUE(ZExt->getOperand(0)->getType()->isIntegerTy(16));
    }
  }
  EXPECT_EQ(SeenLoads, 1u);
  EXPECT_EQ(SeenStores, 1u);
  // The load's own `i32` result is truncated back down to `i16` before
  // any other use sees it (`main`'s own `store i16 %v, ...` did not
  // change shape, only what feeds it).
  bool SawTruncToI16 = false;
  for (Instruction &I : instructions(F))
    if (auto *T = dyn_cast<TruncInst>(&I))
      if (T->getDestTy()->isIntegerTy(16))
        SawTruncToI16 = true;
  EXPECT_TRUE(SawTruncToI16);

  // `StageStorage::buildStageStorage` -- previously erroring "stage
  // element N has a 16-bit scalar; only 32-bit (or, for a float, 16-bit
  // widened) elements are implemented yet" on this exact signature -- now
  // succeeds for both directions, confirming the fix all the way through
  // the boundary this row's own scope covers.
  Expected<StageStorage> InStorage = buildStageStorage(
      *Sig, SignatureDirection::Input, /*InvocationCount=*/4);
  ASSERT_THAT_EXPECTED(InStorage, Succeeded());
  Expected<StageStorage> OutStorage = buildStageStorage(
      *Sig, SignatureDirection::Output, /*InvocationCount=*/4);
  ASSERT_THAT_EXPECTED(OutStorage, Succeeded());
}

/// (Roadmap L206) The one case the test just above deliberately does
/// *not* cover: an `out_var` carrying `!feme.spirv.Int16Signed` metadata
/// (the marker `feme::spirv::attachStageIOInt16Signedness` attaches on a
/// genuinely `OpTypeInt 16 1`-declared global, once real SPIR-V input
/// reaches this pass through `SPIRVToLLVMPatterns.cpp` -- this test
/// attaches it by hand, the same way the plain `!spirv.Decorations`
/// metadata above is hand-written rather than produced by a real
/// conversion run, to keep this a focused, single-phase unit test) widens
/// with `sext`, not `zext` -- the CPU-side fix for
/// `dEQP-VK.spirv_assembly.instruction.graphics.16bit_storage.
/// input_output_int_16_to_16.scalar_sint*`/`vector_sint*`, whose stored
/// value must reach `Executor.cpp`'s `readFragmentColorInt` sign-extended
/// to match that helper's own signed reinterpretation of the destination
/// attachment's format. A sibling `in_var` with no such metadata (this
/// test's own `SignatureElement` index 0) keeps widening with `zext`,
/// confirming the choice is genuinely per-element, not a pass-wide
/// default flip (the exact defect an earlier, reverted attempt at this
/// fix had: switching every `i16` store to `sext` unconditionally traded
/// the `sint` cases' failures for the `uint` cases' instead, since both
/// shapes share the same `SignatureComponentType::SInt` reflected tag and
/// so cannot be told apart at that level).
TEST(CanonicalizeStageTest,
     CanonicalizesSignedInt16StageIOScalarWithSExt) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @in_var = external addrspace(7) constant i16, !spirv.Decorations !0
    @out_var = external addrspace(8) global i16, !spirv.Decorations !1, !feme.spirv.Int16Signed !4
    define void @main() #0 {
      %v = load i16, ptr addrspace(7) @in_var
      store i16 %v, ptr addrspace(8) @out_var
      ret void
    }
    attributes #0 = { "feme.shader.stage"="fragment" }
    !0 = !{!2}
    !1 = !{!3}
    !2 = !{i32 30, i32 0}
    !3 = !{i32 30, i32 1}
    !4 = !{}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 2u);

  unsigned SeenStores = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    ++SeenStores;
    Value *StoredVal = CI->getArgOperand(3);
    EXPECT_TRUE(StoredVal->getType()->isIntegerTy(32));
    auto *SExt = dyn_cast<SExtInst>(StoredVal);
    ASSERT_TRUE(SExt);
    EXPECT_TRUE(SExt->getOperand(0)->getType()->isIntegerTy(16));
  }
  EXPECT_EQ(SeenStores, 1u);
}

/// through `TaskPayloadGlobalVariablePattern`'s own address-space-14 global
/// import shape (roadmap H6h) -- canonicalizes into
/// `feme.stage.task.payload.store` by its resolved constant byte offset,
/// now that `CanonicalizeStagePass::run`'s stage filter accepts
/// `ShaderStage::Amplification` and routes it through
/// `canonicalizeSPIRVStage`. Unlike a stage-IO store, this carries no
/// `SignatureElement` at all: the payload is raw, task-defined memory, not
/// a signature (`!feme.signature` stays entirely absent -- neither
/// `InputGlobals` nor `OutputGlobals` see this address space at all).
TEST(CanonicalizeStageTest, AmplificationStageCanonicalizesTaskPayloadStore) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @payload = external addrspace(14) global { i32, [4 x float] }
    define void @main(float %v) #0 {
      store i32 1, ptr addrspace(14) @payload
      store float %v, ptr addrspace(14) getelementptr inbounds nuw (i8, ptr addrspace(14) @payload, i64 4)
      ret void
    }
    attributes #0 = { "feme.shader.stage"="amplification" }
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  Argument *VArg = F->getArg(0);

  EXPECT_FALSE(dxil::getEntrySignature(*F).has_value());

  unsigned SeenStores = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) ||
        Kind != StageOpKind::TaskPayloadStore)
      continue;
    if (SeenStores == 0) {
      EXPECT_EQ(getStageOpConstantOperand(*CI, /*Offset=*/0), 0u);
      EXPECT_EQ(cast<ConstantInt>(CI->getArgOperand(1))->getZExtValue(), 1u);
    } else {
      EXPECT_EQ(getStageOpConstantOperand(*CI, /*Offset=*/0), 4u);
      EXPECT_EQ(CI->getArgOperand(1), VArg);
    }
    ++SeenStores;
  }
  EXPECT_EQ(SeenStores, 2u);
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<StoreInst>(&I));
}

/// (Roadmap L30, updated by H91) A mesh entry's own bounded payload read --
/// the load-side counterpart of `AmplificationStageCanonicalizesTaskPayloadStore`
/// above, through the very same `TaskPayloadGlobalVariablePattern`
/// address-space-14 global import shape, just read by the mesh workgroup a
/// task workgroup's `EmitMeshTasksEXT` dispatched instead of written by the
/// task workgroup itself -- canonicalizes into `feme.stage.task.payload.load`
/// by its resolved constant byte offset, now that `canonicalizeSPIRVStage`'s
/// `LoadInst` branch has a fallback mirroring its `StoreInst` branch's own.
/// This synthetic entry has no stage-IO global reads/writes and (unlike a
/// real mesh entry) no `SetMeshOutputsEXT` call either, but H91's own
/// Mesh-stage empty-signature fallback (mirroring the pre-existing
/// Geometry-stage one) still attaches an *empty* `SignatureElement`-less
/// signature here: `MeshOutputWrapperPass` requires an attached signature
/// for any mesh entry whose body contains a recognized stage op call --
/// which a `TaskPayloadLoad` already is -- regardless of whether that op is
/// itself an output/`SetMeshOutputsEXT` op, so leaving this entry
/// signature-less would reproduce H91's own "requires attached
/// feme.signature metadata" diagnostic the moment such a shape reached that
/// pass in the real pipeline.
TEST(CanonicalizeStageTest, MeshStageCanonicalizesTaskPayloadLoad) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @payload = external addrspace(14) global { i32, [4 x float] }
    define float @main() #0 {
      %tag = load i32, ptr addrspace(14) @payload
      %v = load float, ptr addrspace(14) getelementptr inbounds nuw (i8, ptr addrspace(14) @payload, i64 4)
      ret float %v
    }
    attributes #0 = { "feme.shader.stage"="mesh" }
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  auto Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  EXPECT_TRUE(Sig->Elements.empty());

  unsigned SeenLoads = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) ||
        Kind != StageOpKind::TaskPayloadLoad)
      continue;
    if (SeenLoads == 0) {
      EXPECT_TRUE(CI->getType()->isIntegerTy(32));
      EXPECT_EQ(getStageOpConstantOperand(*CI, /*Offset=*/0), 0u);
    } else {
      EXPECT_TRUE(CI->getType()->isFloatTy());
      EXPECT_EQ(getStageOpConstantOperand(*CI, /*Offset=*/0), 4u);
    }
    ++SeenLoads;
  }
  EXPECT_EQ(SeenLoads, 2u);
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<LoadInst>(&I));
}

/// (Roadmap L39) A vector-typed task-payload write -- e.g. a real
/// `float3`/`float4` payload member, unlike the plain scalar `float`
/// `AmplificationStageCanonicalizesTaskPayloadStore` above already covers
/// -- decomposes into one scalar `feme.stage.task.payload.store` per
/// vector lane at consecutive byte offsets, rather than reaching
/// `feme.stage.task.payload.store` with the whole `<3 x float>` wrapped
/// verbatim as its `value` operand (the shape that made
/// `feme::cpu::SIMDizePass`'s own generic per-lane widening fail with
/// "has a divergent value '' of vector type", since every other
/// `feme.stage.*` call's operands are always scalar).
TEST(CanonicalizeStageTest, AmplificationStageDecomposesVectorTaskPayloadStore) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @payload = external addrspace(14) global { <3 x float> }
    define void @main(<3 x float> %v) #0 {
      store <3 x float> %v, ptr addrspace(14) @payload
      ret void
    }
    attributes #0 = { "feme.shader.stage"="amplification" }
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  Argument *VArg = F->getArg(0);

  unsigned SeenStores = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) ||
        Kind != StageOpKind::TaskPayloadStore)
      continue;
    EXPECT_EQ(getStageOpConstantOperand(*CI, /*Offset=*/0), SeenStores * 4);
    Value *Val = CI->getArgOperand(1);
    EXPECT_TRUE(Val->getType()->isFloatTy());
    auto *EEI = dyn_cast<ExtractElementInst>(Val);
    ASSERT_TRUE(EEI);
    EXPECT_EQ(EEI->getVectorOperand(), VArg);
    EXPECT_EQ(cast<ConstantInt>(EEI->getIndexOperand())->getZExtValue(),
              SeenStores);
    ++SeenStores;
  }
  EXPECT_EQ(SeenStores, 3u);
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<StoreInst>(&I));
}

/// (Roadmap L39) The load-side mirror of
/// `AmplificationStageDecomposesVectorTaskPayloadStore` above: a
/// vector-typed task-payload read decomposes into one scalar
/// `feme.stage.task.payload.load` per vector lane at consecutive byte
/// offsets, rebuilt with `insertelement` into the original `<3 x float>`
/// result, rather than reaching `feme.stage.task.payload.load` with a
/// whole-vector result type.
TEST(CanonicalizeStageTest, MeshStageDecomposesVectorTaskPayloadLoad) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @payload = external addrspace(14) global { <3 x float> }
    define <3 x float> @main() #0 {
      %v = load <3 x float>, ptr addrspace(14) @payload
      ret <3 x float> %v
    }
    attributes #0 = { "feme.shader.stage"="mesh" }
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  unsigned SeenLoads = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) ||
        Kind != StageOpKind::TaskPayloadLoad)
      continue;
    EXPECT_TRUE(CI->getType()->isFloatTy());
    EXPECT_EQ(getStageOpConstantOperand(*CI, /*Offset=*/0), SeenLoads * 4);
    ++SeenLoads;
  }
  EXPECT_EQ(SeenLoads, 3u);

  auto *Ret = cast<ReturnInst>(F->back().getTerminator());
  Value *RetVal = Ret->getReturnValue();
  EXPECT_TRUE(RetVal->getType()->isVectorTy());
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<LoadInst>(&I));
}

/// (Roadmap L47) A task entry's own payload write through a genuinely
/// *dynamic* index into one of its own array members -- e.g.
/// `payload.branch[gl_LocalInvocationIndex] = ...`, the exact shape a
/// real `dEQP-VK.mesh_shader.ext.query.*.task_mesh.*` CTS case's own
/// source (`vktMeshShaderQueryTestsEXT.cpp`) compiles into -- unlike
/// `AmplificationStageCanonicalizesTaskPayloadStore` above, whose access
/// is always a compile-time-constant offset. Before this row,
/// `getStageIOBaseAndOffset`'s `stripAndAccumulateConstantOffsets` walk
/// could not fold the non-constant array index at all, so it stopped at
/// (and returned) the GEP itself rather than the `@payload` global,
/// leaving this store entirely unrewritten -- the raw `addrspace(14)`
/// store on the imported global survived all the way to
/// `feme::cpu::SIMDizePass`'s widening and then JIT link time, where the
/// global (never meant to survive this far) had no definition anywhere
/// for the JIT to resolve (`"JIT session error: Symbols not found"`).
/// `getTaskPayloadDynamicOffsetAccess` now recognizes this one additional
/// shape, computing a real dynamic *byte* offset `Value*` (the index
/// multiplied by the array element's own byte size) in its place.
TEST(CanonicalizeStageTest,
    AmplificationStageCanonicalizesDynamicTaskPayloadStore) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @payload = external addrspace(14) global { [4 x i32], i32 }
    define void @main(i32 %v, i32 %idx) #0 {
      %addr = getelementptr { [4 x i32], i32 }, ptr addrspace(14) @payload, i32 0, i32 0, i32 %idx
      store i32 %v, ptr addrspace(14) %addr
      ret void
    }
    attributes #0 = { "feme.shader.stage"="amplification" }
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  Argument *VArg = F->getArg(0);
  Argument *IdxArg = F->getArg(1);

  unsigned SeenStores = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) ||
        Kind != StageOpKind::TaskPayloadStore)
      continue;
    ++SeenStores;
    // The offset operand is not a constant -- it depends on %idx -- so
    // `getStageOpConstantOperand` (which only ever recognizes a literal
    // `ConstantInt`) correctly reports it as unresolvable at compile time.
    EXPECT_FALSE(getStageOpConstantOperand(*CI, /*Offset=*/0).has_value());
    auto *Mul = dyn_cast<BinaryOperator>(CI->getArgOperand(0));
    ASSERT_TRUE(Mul);
    EXPECT_EQ(Mul->getOpcode(), Instruction::Mul);
    EXPECT_EQ(Mul->getOperand(0), IdxArg);
    EXPECT_EQ(cast<ConstantInt>(Mul->getOperand(1))->getZExtValue(), 4u);
    EXPECT_EQ(CI->getArgOperand(1), VArg);
  }
  EXPECT_EQ(SeenStores, 1u);
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<StoreInst>(&I));
}

/// (Roadmap L47) The load-side mirror of
/// `AmplificationStageCanonicalizesDynamicTaskPayloadStore` above -- a
/// mesh entry's own payload read through the same dynamically-indexed
/// array-member shape.
TEST(CanonicalizeStageTest, MeshStageCanonicalizesDynamicTaskPayloadLoad) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @payload = external addrspace(14) global { [4 x i32], i32 }
    define i32 @main(i32 %idx) #0 {
      %addr = getelementptr { [4 x i32], i32 }, ptr addrspace(14) @payload, i32 0, i32 0, i32 %idx
      %v = load i32, ptr addrspace(14) %addr
      ret i32 %v
    }
    attributes #0 = { "feme.shader.stage"="mesh" }
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  Argument *IdxArg = F->getArg(0);

  unsigned SeenLoads = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) ||
        Kind != StageOpKind::TaskPayloadLoad)
      continue;
    ++SeenLoads;
    EXPECT_TRUE(CI->getType()->isIntegerTy(32));
    EXPECT_FALSE(getStageOpConstantOperand(*CI, /*Offset=*/0).has_value());
    auto *Mul = dyn_cast<BinaryOperator>(CI->getArgOperand(0));
    ASSERT_TRUE(Mul);
    EXPECT_EQ(Mul->getOpcode(), Instruction::Mul);
    EXPECT_EQ(Mul->getOperand(0), IdxArg);
    EXPECT_EQ(cast<ConstantInt>(Mul->getOperand(1))->getZExtValue(), 4u);
  }
  EXPECT_EQ(SeenLoads, 1u);
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<LoadInst>(&I));
}

/// (Roadmap L47) A dynamic index that is *not* the final GEP index (e.g.
/// a per-invocation-indexed struct member selector before a further
/// constant component index) is not this shape --
/// `getTaskPayloadDynamicOffsetAccess` only recognizes the array-final-
/// index case real CTS shaders take (matching
/// `getDynamicRowIndexedAccess`'s identical restriction for ordinary
/// stage-IO globals) -- so this store is correctly left unrewritten for
/// `feme::graphics::ValidateStagePass` to diagnose, the same as any other
/// genuinely unsupported shape.
TEST(CanonicalizeStageTest,
    LeavesNonFinalDynamicTaskPayloadIndexUnrewritten) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @payload = external addrspace(14) global { [4 x [2 x i32]], i32 }
    define void @main(i32 %v, i32 %idx) #0 {
      %addr = getelementptr { [4 x [2 x i32]], i32 }, ptr addrspace(14) @payload, i32 0, i32 0, i32 %idx, i32 1
      store i32 %v, ptr addrspace(14) %addr
      ret void
    }
    attributes #0 = { "feme.shader.stage"="amplification" }
  )");
  ASSERT_TRUE(M);
  // Nothing in the module is rewritten at all -- this GEP shape is not
  // recognized by any canonicalization path.
  EXPECT_FALSE(run(*M));
  Function *F = M->getFunction("main");

  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    EXPECT_FALSE(CI && isStageOpCall(*CI, &Kind) &&
                (Kind == StageOpKind::TaskPayloadStore ||
                 Kind == StageOpKind::TaskPayloadLoad));
  }
  bool SawStore = false;
  for (Instruction &I : instructions(F))
    if (isa<StoreInst>(&I))
      SawStore = true;
  EXPECT_TRUE(SawStore);
}

/// (Roadmap H101k) A single-real-member array-of-block-instances global
/// (`layout(..., xfb_offset = 44) out BlockC { mat3x4 d; } blockC[2];`,
/// this test's own `@spirv_var_4`) whose one member's own declared offset
/// (44) is non-zero gets an LLVM-level leading `[44 x i8]` pad field
/// synthesized ahead of it (`layOutStructIfOffsetsMatch`,
/// SPIRVToLLVMPatterns.cpp) purely to reproduce that offset -- growing
/// its per-instance struct's own LLVM field count to 2 (pad + the real,
/// tight-vector-substituted matrix member) despite still declaring only
/// one real GLSL member. Before this fix, `addElements`' own
/// `TakeBlockPath` decision (`PeekedST->getNumElements() > 1`) mistook
/// that padded LLVM field count for "2 real SPIR-V members", taking the
/// wrong (multi-member block) path and misaligning `MemberDecorations`
/// (keyed by real SPIR-V member index) against the padded LLVM struct's
/// own field indices -- and even once excluded from that path,
/// `resolveOffsetWithinElement`'s own recursion had no way to peel a
/// *2*-member struct the way `peelSingleMemberStruct` peels a genuine
/// 1-member one -- so every store to `@spirv_var_4` was left entirely
/// unrewritten, keeping the (never-defined) global itself live all the
/// way to JIT-link time (the `Symbols not found: [ spirv_var_46 ]` crash
/// `dEQP-VK.transform_feedback.fuzz.random_geometry.all_instance_
/// array.11` exposed). A sibling genuinely-multi-member block
/// (`@spirv_var_3`, `BlockB { ivec3 a; vec4 b; uvec2 c[2]; }`, unaffected
/// by this fix -- its own `PeekedMemberDecorations.size() == 3` already
/// correctly took `TakeBlockPath` before and after) is exercised
/// alongside it, confirming this fix does not regress the genuinely
/// multi-member case it must still distinguish this one from.
TEST(CanonicalizeStageTest,
    RewritesArrayOfBlockInstancesWithLeadingPadBeforeTightMatrixMember) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    %feme.tight_vector = type { [3 x i32] }
    %feme.tight_vector.1 = type { [4 x float] }
    %feme.tight_vector.2 = type { [2 x i32] }
    %feme.tight_vector.3 = type { [4 x float] }

    @spirv_var_3 = external addrspace(8) global { %feme.tight_vector, %feme.tight_vector.1, [2 x %feme.tight_vector.2] }, !spirv.Decorations !4, !feme.spirv.MemberDecorations !16
    @spirv_var_4 = external addrspace(8) global [2 x { [44 x i8], [3 x %feme.tight_vector.3] }], !spirv.Decorations !6, !feme.spirv.MemberDecorations !20

    declare void @feme.stage.stream.cut(i32)
    declare void @feme.stage.stream.emit(i32)

    define void @main() #0 {
      store <3 x i32> <i32 -89, i32 30, i32 -70>, ptr addrspace(8) @spirv_var_3, align 4
      store <4 x float> <float -6.000000e+01, float 7.200000e+01, float -1.020000e+02, float -1.000000e+02>, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @spirv_var_3, i64 12), align 4
      store <2 x i32> <i32 84, i32 31>, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @spirv_var_3, i64 28), align 4
      store <2 x i32> <i32 68, i32 104>, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @spirv_var_3, i64 36), align 4
      store [3 x <4 x float>] [<4 x float> <float 1.400000e+01, float 8.300000e+01, float -1.170000e+02, float 7.500000e+01>, <4 x float> <float 1.200000e+01, float -1.800000e+01, float -1.010000e+02, float 1.000000e+02>, <4 x float> <float -3.400000e+01, float -3.500000e+01, float -4.300000e+01, float 4.800000e+01>], ptr addrspace(8) @spirv_var_4, align 4
      store [3 x <4 x float>] [<4 x float> <float 4.000000e+00, float -6.000000e+01, float 3.700000e+01, float 5.200000e+01>, <4 x float> <float 9.800000e+01, float -8.000000e+01, float -6.200000e+01, float -5.400000e+01>, <4 x float> <float -7.900000e+01, float 3.000000e+00, float -9.700000e+01, float -1.180000e+02>], ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @spirv_var_4, i64 92), align 4
      call void @feme.stage.stream.emit(i32 0)
      call void @feme.stage.stream.cut(i32 0)
      ret void
    }

    attributes #0 = { "feme.geometry.input_primitive"="points" "feme.geometry.invocations"="1" "feme.geometry.max_output_vertices"="1" "feme.geometry.output_primitive"="points" "feme.shader.stage"="geometry" "hlsl.shader"="geometry" }

    !1 = !{i32 30, i32 0}
    !2 = !{i32 36, i32 0}
    !3 = !{i32 37, i32 92}
    !4 = !{!1, !2, !3}
    !5 = !{i32 30, i32 4}
    !6 = !{!5, !2, !3}
    !7 = !{i32 35, i32 0}
    !8 = !{!7}
    !9 = !{i32 0, !8}
    !10 = !{i32 35, i32 12}
    !11 = !{!10}
    !12 = !{i32 1, !11}
    !13 = !{i32 35, i32 28}
    !14 = !{!13}
    !15 = !{i32 2, !14}
    !16 = !{!9, !12, !15}
    !17 = !{i32 35, i32 44}
    !18 = !{!17}
    !19 = !{i32 0, !18}
    !20 = !{!19}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  // No raw load/store survives against either global: every one of
  // `@spirv_var_3`'s (the genuinely-multi-member block) and
  // `@spirv_var_4`'s (this fix's own single-real-member, leading-pad
  // block) own stores must be rewritten into a `feme.stage.output.store`
  // call, or the global itself remains live and unresolved at JIT-link
  // time.
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<StoreInst>(&I) || isa<LoadInst>(&I));

  // `@spirv_var_4`'s matrix member gets its own distinct `ElementID`
  // (never colliding with `@spirv_var_3`'s three), and every one of its
  // two instances' three rows (columns 0-2 of each `mat3x4`) is captured
  // -- confirming the leading pad neither swallowed a row nor duplicated
  // one from the sibling block. Grouped per-`ElementID` (rather than
  // assumed to be the first float store seen) since `@spirv_var_3`'s own
  // `vec4` member is float-typed too -- only `@spirv_var_4`'s matrix
  // member spans more than one row.
  DenseMap<uint32_t, DenseSet<uint32_t>> RowsByElementID;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) ||
        Kind != StageOpKind::OutputStore)
      continue;
    if (auto *FTy = CI->getArgOperand(3)->getType(); !FTy->isFloatTy())
      continue;
    uint32_t ElementID = getStageOpConstantOperand(*CI, /*Offset=*/0)
                             .value_or(~0u);
    uint32_t Row =
        getStageOpConstantOperand(*CI, /*Offset=*/1).value_or(~0u);
    RowsByElementID[ElementID].insert(Row);
  }
  // Two instances * 3 rows (matrix columns) each = 6 distinct rows for
  // `@spirv_var_4`'s own `ElementID`; `@spirv_var_3`'s `vec4` member
  // (also float-typed) only ever sees row 0.
  uint32_t MaxRowCount = 0;
  for (const auto &KV : RowsByElementID)
    MaxRowCount = std::max(MaxRowCount, (uint32_t)KV.second.size());
  EXPECT_EQ(MaxRowCount, 6u);
}

/// (Roadmap L364) A *lone* (non-array-of-instances) single-real-member
/// global whose one real member -- itself a plain, non-matrix 2-level
/// array of vectors needing its own tight-vector ABI substitution (e.g.
/// `layout(xfb_buffer=0, xfb_offset=64) out vec3 var3[4][2];`,
/// `dEQP-VK.transform_feedback.fuzz.random_geometry.basic_arrays.1`'s own
/// exact shape, reduced here to a 2x2 array) -- gets the identical
/// LLVM-level leading `[Gap x i8]` pad field
/// `getEffectiveStageIOValueType`'s own comment already calls out as the
/// "(or lone-instance)" case, but which `resolveStageIOAccess`'s own
/// byte-offset remap never actually handled: unlike
/// `RewritesArrayOfBlockInstancesWithLeadingPadBeforeTightMatrixMember`'s
/// `@spirv_var_4` above (an *array* of these padded structs, one pad per
/// instance, `remapByteOffsetPastLeadingPad`'s own concern), \p GV's real
/// type here is a single padded struct, not an array of them -- so the
/// prior code's `isa<ArrayType>(GV->getValueType())` guard never fired,
/// leaving every GEP's own `ByteOffset` still `Gap` bytes too large by
/// the time `resolveRowComponent` walked the pad-stripped `EffectiveTy`.
/// `resolveRowComponent`'s self-discovering stride still "succeeded" at
/// dividing this inflated offset (since `Gap` here is itself a multiple
/// of the real per-row stride), silently landing two rows deeper than
/// row 0 for every store -- an out-of-bounds `StageStorage` write past
/// this element's own allocated bounds once the last (otherwise in-range)
/// store's own over-peeled row pushed past the end (`double free or
/// corruption`, root-caused via `valgrind` + env-var-guarded debug
/// instrumentation). Fixed by subtracting the pad's own constant `Gap`
/// once -- no per-instance stride division needed, since this is a lone
/// instance, not an array of them.
TEST(CanonicalizeStageTest,
    RewritesLoneLeadingPadBeforeTightArrayOfVectorsMember) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    %feme.tight_vector.f32x3 = type { [3 x float] }
    @var3 = external addrspace(8) global <{ [8 x i8], [2 x [2 x <3 x float>]] }>, !spirv.Decorations !4, !feme.spirv.MemberDecorations !8
    define void @main() #0 {
      store [2 x %feme.tight_vector.f32x3] [%feme.tight_vector.f32x3 { [3 x float] [float 1.0, float 2.0, float 3.0] }, %feme.tight_vector.f32x3 { [3 x float] [float 4.0, float 5.0, float 6.0] }], ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @var3, i64 8)
      store [2 x %feme.tight_vector.f32x3] [%feme.tight_vector.f32x3 { [3 x float] [float 7.0, float 8.0, float 9.0] }, %feme.tight_vector.f32x3 { [3 x float] [float 10.0, float 11.0, float 12.0] }], ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @var3, i64 32)
      ret void
    }
    attributes #0 = { "feme.shader.stage"="geometry" }
    !1 = !{i32 30, i32 0}
    !2 = !{i32 36, i32 0}
    !3 = !{i32 37, i32 64}
    !4 = !{!1, !2, !3}
    !5 = !{i32 35, i32 8}
    !6 = !{!5}
    !7 = !{i32 0, !6}
    !8 = !{!7}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);

  const SignatureElement &Elt = Sig->Elements[0];
  // 2 (outer) * 2 (inner) = 4 rows total, matching `buildStageStorage`'s
  // own sizing -- not inflated by the pad.
  EXPECT_EQ(Elt.RowCount, 4u);
  EXPECT_EQ(Elt.ComponentCount, 3u);

  // The first (`i64 8`, pad-adjusted residual 0) and second (`i64 32`,
  // pad-adjusted residual 24) stores must land on rows {0, 1} and
  // {2, 3} respectively -- never {2, 3}/{4, 5} (the pre-fix, pad-still-
  // included rows, each two too high and the second pair entirely out of
  // `RowCount`'s own 0-3 range).
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<StoreInst>(&I) || isa<LoadInst>(&I));

  std::set<uint64_t> SeenRows;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    std::optional<uint64_t> Row = getStageOpConstantOperand(*CI, 1);
    ASSERT_TRUE(Row.has_value());
    SeenRows.insert(*Row);
  }
  EXPECT_EQ(SeenRows, (std::set<uint64_t>{0, 1, 2, 3}));
}

/// (Roadmap L365) A lone (non-array-of-instances) single-real-member
/// struct with a leading `[N x i8]` pad (the same shape
/// `RewritesLoneLeadingPadBeforeTightArrayOfVectorsMember` above
/// exercises for `Row`/`Component` resolution) must not have its pad's
/// byte count folded into `SignatureElement::XfbOffset` *twice*: once via
/// `ParsedSPIRVDecorations::XfbOffset` (sourced from the member's own
/// `Offset` decoration, roadmap H101l), and again via
/// `addStageIOStructMembers`'s own `SL->getElementOffset` computation,
/// were `isGenuineMultiMemberNestedStruct` to (wrongly) treat the
/// pad-plus-real-member struct's 2 raw LLVM fields as 2 genuine GLSL
/// members and decompose it. `dEQP-VK.transform_feedback.fuzz.
/// random_geometry.basic_arrays.1`'s own 64-byte-padded shape hit exactly
/// this: a real `xfb_offset = 64` member's `XfbOffset` came out as 128
/// (64 counted twice), capturing one buffer slot too deep and reading
/// back as 0 instead of the authored value.
TEST(CanonicalizeStageTest,
    DoesNotDoubleCountLeadingPadInXfbOffsetForLoneStruct) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    %feme.tight_vector.f32x3 = type { [3 x float] }
    @var3 = external addrspace(8) global <{ [8 x i8], [2 x <3 x float>] }>, !spirv.Decorations !4, !feme.spirv.MemberDecorations !8
    define void @main() #0 {
      store [2 x <3 x float>] [<3 x float> <float 1.0, float 2.0, float 3.0>, <3 x float> <float 4.0, float 5.0, float 6.0>], ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @var3, i64 8)
      ret void
    }
    attributes #0 = { "feme.shader.stage"="geometry" }
    !1 = !{i32 30, i32 0}
    !2 = !{i32 36, i32 0}
    !3 = !{i32 37, i32 32}
    !4 = !{!1, !2, !3}
    !5 = !{i32 35, i32 8}
    !6 = !{!5}
    !7 = !{i32 0, !6}
    !8 = !{!7}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);

  const SignatureElement &Elt = Sig->Elements[0];
  EXPECT_EQ(Elt.RowCount, 2u);
  EXPECT_EQ(Elt.ComponentCount, 3u);
  ASSERT_TRUE(Elt.XfbBuffer.has_value());
  // The real member's own declared `Offset` decoration (8) must be used
  // exactly once -- never doubled (16) by also adding the pad-stripped
  // struct's own LLVM layout offset on top of it.
  EXPECT_EQ(Elt.XfbOffset, 8u);
}

/// (Roadmap H101l) A single-real-member array-of-block-instances global
/// (`addElements`' plain, non-`TakeBlockPath` path) whose block declares
/// a non-zero `xfb_offset` that glslang encodes *only* as the one real
/// member's own `Offset` decoration (SPIR-V decoration code 35, reused
/// for both a struct member's byte offset and a whole-variable's
/// `XfbOffset`) -- never repeating it at the whole-variable
/// `spirv.Decorations` level the way it always does for `XfbBuffer`/
/// `XfbStride` -- previously left `ParsedSPIRVDecorations::XfbOffset`
/// silently at `std::nullopt` (folded to 0 by `SignatureElement::XfbOffset
/// = D.XfbOffset.value_or(0)`), capturing this element at the wrong
/// (zero) byte offset within its shared `XfbBuffer` and colliding with a
/// sibling element genuinely captured at offset 0
/// (`random_geometry.all_instance_array.11`'s own `Mismatch at offset 0
/// expected -89 received 1096810496`, the received bit pattern being the
/// colliding sibling's own first captured float, `14.0f`). Fixed by
/// folding `PeekedMemberDecorations.lookup(0).XfbOffset` into `D` whenever
/// the whole-variable decoration itself lacks one, mirroring
/// `TakeBlockPath`'s own analogous per-member `XfbOffset` synthesis for
/// the genuinely-multi-member case.
TEST(CanonicalizeStageTest,
    FoldsMemberOffsetIntoXfbOffsetForArrayOfBlockInstances) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @spirv_var = external addrspace(8) global [2 x { <4 x float> }], !spirv.Decorations !0, !feme.spirv.MemberDecorations !4

    define void @main() #0 {
      store <4 x float> <float 1.400000e+01, float 8.300000e+01, float -1.170000e+02, float 7.500000e+01>, ptr addrspace(8) @spirv_var, align 4
      store <4 x float> <float 4.000000e+00, float -6.000000e+01, float 3.700000e+01, float 5.200000e+01>, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @spirv_var, i64 16), align 4
      ret void
    }

    attributes #0 = { "feme.shader.stage"="vertex" }

    !0 = !{!1, !2}
    !1 = !{i32 36, i32 0}
    !2 = !{i32 37, i32 32}
    !3 = !{i32 35, i32 44}
    !4 = !{!5}
    !5 = !{i32 0, !6}
    !6 = !{!3}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);

  const SignatureElement &Elt = Sig->Elements[0];
  ASSERT_TRUE(Elt.XfbBuffer.has_value());
  EXPECT_EQ(*Elt.XfbBuffer, 0u);
  // The whole-variable `spirv.Decorations` (!0) never carries an `Offset`
  // (code 35) entry -- only the member's own `MemberDecorations` (!3)
  // does -- so a correct fold-in is the only way this is 44, not 0.
  EXPECT_EQ(Elt.XfbOffset, 44u);
  EXPECT_EQ(Elt.XfbStride, 32u);
}

/// (Roadmap H101p) A genuinely multi-member interface block
/// (`dEQP-VK.transform_feedback.fuzz.all_unordered_and_instance_array`'s
/// own fuzzed member order) whose members are declared out of
/// ascending-`Offset` order -- here, a `mat4x2` declared *first* but
/// placed (per its own `Offset` decoration) at byte 12, and an `ivec3`
/// declared *second* but placed at byte 0 -- so `layOutStructIfOffsetsMatch`
/// (SPIRVToLLVMPatterns.cpp, once fixed to consult
/// `getOffsetSortedMemberIndices`) lays the LLVM struct out in *physical*
/// (ascending-offset) order: the `ivec3` (declared member 1) as LLVM
/// field 0, the `mat4x2` (declared member 0) as LLVM field 1 -- the
/// reverse of declaration order. Before this fix, `addElements`'s
/// `TakeBlockPath` loop assumed declared member index == physical LLVM
/// field index (`I` for the LLVM-field lookup), so it looked up the
/// wrong LLVM field/type for each member once the struct was reordered.
/// This test's own IR mirrors exactly what the real, now-fixed
/// `SPIRVToLLVMPatterns.cpp` pipeline emits for this shape (confirmed via
/// a standalone `feme-translate --import-spirv` / `feme-opt
/// --feme-convert-spirv-to-llvm` ground-truth repro of
/// `all_unordered_and_instance_array.40`'s own exact shape).
TEST(CanonicalizeStageTest,
    RewritesGenuinelyMultiMemberBlockWithOutOfOrderOffsets) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    %feme.tight_vector = type { [3 x i32] }
    %feme.tight_vector.1 = type { [2 x float] }

    @spirv_var_2 = external addrspace(8) global { %feme.tight_vector, [4 x %feme.tight_vector.1] }, !spirv.Decorations !0, !feme.spirv.MemberDecorations !4

    define void @main() #0 {
      store [4 x <2 x float>] [<2 x float> <float 1.000000e+00, float 1.000000e+00>, <2 x float> <float 1.000000e+00, float 1.000000e+00>, <2 x float> <float 1.000000e+00, float 1.000000e+00>, <2 x float> <float 1.000000e+00, float 1.000000e+00>], ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @spirv_var_2, i64 12), align 4
      store <3 x i32> <i32 1, i32 1, i32 1>, ptr addrspace(8) @spirv_var_2, align 4
      ret void
    }

    attributes #0 = { "feme.shader.stage"="vertex" }

    !0 = !{!1, !2, !3}
    !1 = !{i32 30, i32 0}
    !2 = !{i32 36, i32 0}
    !3 = !{i32 37, i32 28}
    !4 = !{!5, !8}
    !5 = !{i32 0, !6}
    !6 = !{!7}
    !7 = !{i32 35, i32 12}
    !8 = !{i32 1, !9}
    !9 = !{!10}
    !10 = !{i32 35, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  // No raw load/store survives against the reordered global -- both the
  // `mat4x2` (declared member 0, physical LLVM field 1) and `ivec3`
  // (declared member 1, physical LLVM field 0) stores must be rewritten
  // into `feme.stage.output.store` calls despite the mismatch between
  // declared and physical member order.
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<StoreInst>(&I) || isa<LoadInst>(&I));

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 2u);

  // GLSL's sequential `Location` assignment counts *declared* order, not
  // physical order: the `mat4x2` declared first (4 rows) gets `Location`
  // 0, and the `ivec3` declared second gets `Location` 4 -- confirming
  // `addElements`'s declared-order pass (computing `NextMemberLocation`)
  // was preserved even though the LLVM fields it reads are visited in
  // physical order.
  llvm::SmallVector<uint32_t, 2> Locations;
  for (const SignatureElement &Elt : Sig->Elements)
    Locations.push_back(Elt.Location.value_or(~0u));
  llvm::sort(Locations);
  EXPECT_EQ(Locations[0], 0u);
  EXPECT_EQ(Locations[1], 4u);

  // Each member's own `ElementID` must see exactly its own row count:
  // the `mat4x2` (4 columns) gets 4 rows captured, the `ivec3` (1 row of
  // 3 components) gets exactly 1 -- neither collapsed onto the other's
  // `ElementID` nor missing rows, which a physical/declared-index mix-up
  // would produce.
  DenseMap<uint32_t, DenseSet<uint32_t>> RowsByElementID;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    uint32_t ElementID =
        getStageOpConstantOperand(*CI, /*Offset=*/0).value_or(~0u);
    uint32_t Row = getStageOpConstantOperand(*CI, /*Offset=*/1).value_or(~0u);
    RowsByElementID[ElementID].insert(Row);
  }
  ASSERT_EQ(RowsByElementID.size(), 2u);
  llvm::SmallVector<uint32_t, 2> RowCounts;
  for (const auto &KV : RowsByElementID)
    RowCounts.push_back(KV.second.size());
  llvm::sort(RowCounts);
  EXPECT_EQ(RowCounts[0], 1u);
  EXPECT_EQ(RowCounts[1], 4u);
}

/// (Roadmap H101t) A genuinely multi-member nested-struct stage-IO member
/// -- `dEQP-VK.transform_feedback.fuzz.all_unordered_and_instance_array.2`'s
/// own exact shape, confirmed via a standalone `feme-translate
/// --spirv-to-llvmir` ground-truth repro of `!spirv.struct<(!spirv.struct<(
/// !spirv.matrix<3 x vector<3xf32>> [RelaxedPrecision], vector<4xsi32>)>
/// [36], vector<3xf32> [24, RelaxedPrecision]), Block>` -- used to crash
/// `PromoteMemToReg`'s own `isAllocaPromotable` assertion (H101s's own
/// closing note): `getStageIORowShape` had no representation for a nested
/// struct's own *two* real members (a `mat3x3` and a `vector4si32`, which
/// need two different scalar types -- `float` rows vs. a `sint32` row --
/// `SignatureElement`'s single `ComponentType`/`BitWidth` pair cannot
/// hold), so the whole nested struct became one bogus, under-sized
/// element instead. `addStageIOStructMembers` now decomposes it into one
/// `SignatureElement` per real member instead, mirroring how the outer
/// block's own top-level members are already decomposed, so the vector's
/// own store rewrites into `feme.stage.output.store` calls like any other
/// element rather than surviving as a raw, un-rewritten store against the
/// `PromoteMemToReg`-fed shadow alloca.
TEST(CanonicalizeStageTest,
    RewritesGenuineMultiMemberNestedStructBlockMember) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    %feme.tight_vector.2 = type { [3 x float] }
    %feme.tight_vector = type { [3 x float] }
    %feme.tight_vector.1 = type { [4 x i32] }

    @block = external addrspace(8) global { [24 x i8], %feme.tight_vector.2, { [3 x %feme.tight_vector], %feme.tight_vector.1 } }, !spirv.Decorations !2, !feme.spirv.MemberDecorations !9

    define void @main() #0 {
      store <4 x i32> <i32 1, i32 2, i32 3, i32 4>, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 72), align 4
      store <3 x float> splat (float 1.000000e+00), ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 24), align 4
      ret void
    }

    attributes #0 = { "feme.shader.stage"="vertex" }

    !0 = !{i32 36, i32 0}
    !1 = !{i32 37, i32 72}
    !2 = !{!0, !1}
    !3 = !{i32 35, i32 36}
    !4 = !{!3}
    !5 = !{i32 0, !4}
    !6 = !{i32 35, i32 24}
    !7 = !{!6}
    !8 = !{i32 1, !7}
    !9 = !{!5, !8}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  // No raw load/store survives against the nested-struct member's own
  // real members -- both the outer block's trailing `vector<3xf32>` and
  // the nested struct's own `vector<4xsi32>` member must be rewritten,
  // not just the former.
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<StoreInst>(&I) || isa<LoadInst>(&I));

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  // Three elements: the nested struct's own `mat3x3` (3 rows), the
  // nested struct's own `vector4si32` (1 row, 4 components), and the
  // outer block's trailing `vector3f32` (1 row, 3 components) -- not one
  // bogus element for the whole two-member nested struct.
  ASSERT_EQ(Sig->Elements.size(), 3u);

  DenseMap<uint32_t, DenseSet<uint32_t>> RowsByElementID;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    uint32_t ElementID =
        getStageOpConstantOperand(*CI, /*Offset=*/0).value_or(~0u);
    uint32_t Row = getStageOpConstantOperand(*CI, /*Offset=*/1).value_or(~0u);
    RowsByElementID[ElementID].insert(Row);
  }
  // Only 2 of the 3 elements are ever stored to in this test's own IR
  // (the `mat3x3` element has no store at all) -- both, distinctly, at
  // `Row` 0 (their own lanes become distinct `Component`s instead), each
  // its own `ElementID` rather than colliding onto one bogus shared
  // element.
  ASSERT_EQ(RowsByElementID.size(), 2u);

  // Both stored elements decompose their own lanes into distinct
  // `Component`s at a single `Row` 0 -- the `vector4si32` nested-struct
  // member and the outer block's own trailing `vector3f32` member -- so
  // each gets exactly one distinct `Row` value, confirming they landed
  // on two genuinely distinct `ElementID`s rather than one colliding
  // onto the other (the bug this test guards against: before the fix,
  // the whole two-member nested struct became one bogus element, so a
  // store into its second real member either silently mis-targeted the
  // first member's own storage or was left unrewritten entirely).
  llvm::SmallVector<uint32_t, 2> RowCounts;
  for (const auto &KV : RowsByElementID)
    RowCounts.push_back(KV.second.size());
  llvm::sort(RowCounts);
  EXPECT_EQ(RowCounts[0], 1u);
  EXPECT_EQ(RowCounts[1], 1u);
}

/// (Roadmap H101t) The real bug this milestone's own closing session
/// found underneath its first, synthetic-repro-verified fix above: that
/// fix alone (`addStageIOStructMembers`, decomposing a genuine
/// multi-member nested struct into multiple `SignatureElement`s at
/// *construction* time) still crashed against the real
/// `all_unordered_and_instance_array.2` case, because
/// `resolveOffsetWithinElement`'s own *access*-time struct-member
/// indexing (`IDs.slice(Member, 1)`, keyed by a plain physical field
/// index) still assumed exactly one `ElementID` per top-level physical
/// field -- an assumption `addStageIOStructMembers` had just broken, by
/// letting a single top-level field (a nested struct) now contribute
/// more than one `ElementID`. That mismatch made two logically distinct
/// accesses (a store into the nested struct's own second real member, in
/// this test's case) resolve to the *same* `(ElementID, Row, Component)`
/// key as a different access, silently reusing one wrong-typed shadow
/// alloca for both -- exactly the type-mismatched-store shape
/// `isAllocaPromotable` rejects. Unlike the test above (which never
/// stores into the nested struct's own first member, the `mat3x3`), this
/// test stores into *all three* real leaf members -- the nested struct's
/// own `mat3x3` *and* `vector4si32`, plus the outer block's own trailing
/// `vector3f32` -- so a correct fix must resolve all three to distinct,
/// non-colliding `ElementID`s.
TEST(CanonicalizeStageTest,
    ResolvesAllMembersOfGenuineMultiMemberNestedStructWithoutCollision) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    %feme.tight_vector.2 = type { [3 x float] }
    %feme.tight_vector = type { [3 x float] }
    %feme.tight_vector.1 = type { [4 x i32] }

    @block = external addrspace(8) global { [24 x i8], %feme.tight_vector.2, { [3 x %feme.tight_vector], %feme.tight_vector.1 } }, !spirv.Decorations !2, !feme.spirv.MemberDecorations !9

    define void @main() #0 {
      store [3 x %feme.tight_vector] [%feme.tight_vector { [3 x float] [float 1.0, float 0.0, float 0.0] }, %feme.tight_vector { [3 x float] [float 0.0, float 1.0, float 0.0] }, %feme.tight_vector { [3 x float] [float 0.0, float 0.0, float 1.0] }], ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 36), align 4
      store <4 x i32> <i32 1, i32 2, i32 3, i32 4>, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 72), align 4
      store <3 x float> splat (float 1.000000e+00), ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 24), align 4
      ret void
    }

    attributes #0 = { "feme.shader.stage"="vertex" }

    !0 = !{i32 36, i32 0}
    !1 = !{i32 37, i32 72}
    !2 = !{!0, !1}
    !3 = !{i32 35, i32 36}
    !4 = !{!3}
    !5 = !{i32 0, !4}
    !6 = !{i32 35, i32 24}
    !7 = !{!6}
    !8 = !{i32 1, !7}
    !9 = !{!5, !8}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  // No raw load/store survives against any of the three real members.
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<StoreInst>(&I) || isa<LoadInst>(&I));

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 3u);

  // Every one of the three real members is stored to in this test, so
  // each must land on its own distinct `ElementID` -- the collision bug
  // this test guards against would instead see the `mat3x3` store and
  // the `vector4si32` store resolve to the *same* `ElementID` (whichever
  // one `resolveOffsetWithinElement`'s old, leaf-count-unaware physical
  // indexing happened to pick for both), producing a shadow alloca with
  // two differently-typed stores that crashes `PromoteMemToReg`'s own
  // `isAllocaPromotable` assertion instead of legalizing cleanly.
  DenseSet<uint32_t> ElementIDs;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    ElementIDs.insert(
        getStageOpConstantOperand(*CI, /*Offset=*/0).value_or(~0u));
  }
  EXPECT_EQ(ElementIDs.size(), 3u);
}

/// (Roadmap H115) An *array* of a genuine multi-member nested struct
/// (e.g. `S blockSa[2];`, `S = {int x; vec4 y;}`) as a stage-IO block
/// member -- `dEQP-VK.tessellation.user_defined_io.per_patch_block`'s
/// own real `S blockSa[2];` shape, confirmed via a standalone
/// `feme-translate --spirv-to-llvmir` repro of that exact test's own
/// tessellation-control shader. Before this milestone's fix,
/// `isGenuineMultiMemberNestedStruct` only recognized a *lone* multi-
/// member nested struct instance, never one wrapped in an outer array
/// dimension: the array-of-struct member fell to `getStageIORowShape`
/// instead, which has no representation for a multi-member struct's own
/// leaves regardless of array wrapping, and silently collapsed the
/// *whole* two-instance array -- both instances' own `x` and `y`
/// members alike -- onto one shared, bogus `ElementID`, differing only
/// by `Row` (which array instance), mixing every leaf's own distinct
/// scalar type onto one shadow-alloca slot and tripping
/// `PromoteMemToReg`'s own `isAllocaPromotable` assertion. Fixed by
/// generalizing `isGenuineMultiMemberNestedStruct`,
/// `getStageIOFlattenedRowCount`, `getStageIOLeafElementCount`,
/// `addStageIOStructMembers` and `resolveOffsetWithinElement`'s own
/// nested-field resolution (`resolveNestedStageIOField`) to recurse
/// through any outer array dimension, folding each array instance's own
/// index into the eventual leaf's own `Row` (scaled by that leaf's own
/// per-instance `RowCount`) instead.
TEST(CanonicalizeStageTest,
    RewritesArrayOfGenuineMultiMemberNestedStructBlockMember) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @block = external addrspace(8) global { [2 x { i32, i32 }], float }, !spirv.Decorations !2, !feme.spirv.MemberDecorations !9

    define void @main() #0 {
      store i32 1, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 0), align 4
      store i32 2, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 4), align 4
      store i32 3, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 8), align 4
      store i32 4, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 12), align 4
      store float 5.000000e+00, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 16), align 4
      ret void
    }

    attributes #0 = { "feme.shader.stage"="vertex" }

    !0 = !{i32 36, i32 0}
    !1 = !{i32 37, i32 20}
    !2 = !{!0, !1}
    !3 = !{i32 35, i32 0}
    !4 = !{!3}
    !5 = !{i32 0, !4}
    !6 = !{i32 35, i32 16}
    !7 = !{!6}
    !8 = !{i32 1, !7}
    !9 = !{!5, !8}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  // No raw load/store survives against either the array-of-struct
  // member's own two real leaf members (`x`/`y`) or the trailing plain
  // `float` member.
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<StoreInst>(&I) || isa<LoadInst>(&I));

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  // Three elements: `blockSa`'s own `x` (RowCount 2, one row per array
  // instance) and `y` (RowCount 2), plus the trailing scalar `float`
  // (RowCount 1) -- not one bogus element for the whole array-of-struct
  // member.
  ASSERT_EQ(Sig->Elements.size(), 3u);

  // Collect (ElementID -> {Row: storedValue}) for every output store, so
  // this test can confirm both that the two array instances of the same
  // leaf member land on the *same* `ElementID` (differing only by `Row`,
  // per this member's own `RowCount=2`), and that the two distinct leaf
  // members (`x`/`y`) never collide onto that same shared `ElementID`
  // the way the pre-fix bug's single, bogus element did.
  DenseMap<uint32_t, DenseMap<uint32_t, uint64_t>> ValuesByElementIDAndRow;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    uint32_t ElementID =
        getStageOpConstantOperand(*CI, /*Offset=*/0).value_or(~0u);
    uint32_t Row = getStageOpConstantOperand(*CI, /*Offset=*/1).value_or(~0u);
    uint64_t Value = 0;
    if (auto *CInt = dyn_cast<ConstantInt>(CI->getArgOperand(3)))
      Value = CInt->getZExtValue();
    else if (auto *CFP = dyn_cast<ConstantFP>(CI->getArgOperand(3)))
      Value = static_cast<uint64_t>(CFP->getValueAPF().convertToFloat());
    ValuesByElementIDAndRow[ElementID][Row] = Value;
  }
  // Exactly 3 distinct `ElementID`s used, each with the right `Row` count
  // and stored values -- confirms `x`'s own two array instances (values 1
  // and 3) and `y`'s own two array instances (values 2 and 4) each landed
  // on their own distinct, non-colliding `ElementID`, and the trailing
  // scalar `float` (value 5) landed on a third.
  ASSERT_EQ(ValuesByElementIDAndRow.size(), 3u);
  SmallVector<SmallVector<uint64_t, 2>, 3> RowValuesByElement;
  for (const auto &KV : ValuesByElementIDAndRow) {
    SmallVector<uint64_t, 2> RowValues;
    for (const auto &RowKV : KV.second)
      RowValues.push_back(RowKV.second);
    llvm::sort(RowValues);
    RowValuesByElement.push_back(std::move(RowValues));
  }
  llvm::sort(RowValuesByElement);
  ASSERT_EQ(RowValuesByElement.size(), 3u);
  EXPECT_EQ(RowValuesByElement[0], (SmallVector<uint64_t, 2>{1, 3}));
  EXPECT_EQ(RowValuesByElement[1], (SmallVector<uint64_t, 2>{2, 4}));
  EXPECT_EQ(RowValuesByElement[2], (SmallVector<uint64_t, 2>{5}));
}

/// (Roadmap L94(i)) A single-member `Block` whose one real member is
/// itself an array of a genuine multi-member nested struct -- e.g.
/// `struct TestStruct { int x; int y; }; layout(location=0) out block {
/// TestStruct s[3]; } blk;`, `dEQP-VK.pipeline.pipeline_library.
/// interface_matching.vector_length.*member_of_array_of_structures_
/// in_block.*`'s own shape -- confirmed via a standalone
/// `feme-translate --spirv-to-llvmir` repro of that CTS family's own
/// fragment-consuming vertex shader. Unlike roadmap H115's own `S
/// blockSa[2]; float trailing;` (a *two*-member block, `TakeBlockPath`
/// true), a single-member block's one array-of-struct member never
/// reached `TakeBlockPath` at all (`PeekedMemberDecorations.size() ==
/// 1`, no `BuiltIn`): `addElements`' plain path called `addElement`
/// directly on the whole peeled `[3 x TestStruct]` member type, and
/// `getStageIORowShape` -- with no single-member wrapper or array level
/// left to peel once it reached `TestStruct` itself (2 real members, not
/// 1) -- silently treated it as one opaque scalar `ComponentCount=1`
/// leaf, undersizing the `SignatureElement` relative to what the
/// compiled stores actually write (`ValidateStage.cpp`'s own "component
/// N is out of range", or, past that, heap corruption in `StageStorage`
/// itself). Fixed by teaching `addElements`' plain path to recognize
/// this same `peelSingleMemberStruct`-recovered content is a genuine
/// multi-member nested struct (optionally array-wrapped) and route it
/// through the already-existing `addStageIOStructMembers` instead, and
/// teaching `resolveOffsetWithinElement`'s access-side dispatch to
/// recognize the resulting peeled `ElemTy` and resolve through
/// `resolveNestedStageIOField` directly (this shape has no block-array-
/// instance folding to undo first, unlike `AllowBlockArrayInstanceFold`'s
/// own `Patch`-array-of-whole-block-instances case).
TEST(CanonicalizeStageTest,
     RewritesSingleMemberBlockArrayOfGenuineMultiMemberNestedStruct) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @block = external addrspace(8) global { [3 x { i32, i32 }] }, !spirv.Decorations !2, !feme.spirv.MemberDecorations !6

    define void @main() #0 {
      store i32 10, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 0), align 4
      store i32 20, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 4), align 4
      store i32 11, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 8), align 4
      store i32 21, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 12), align 4
      store i32 12, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 16), align 4
      store i32 22, ptr addrspace(8) getelementptr inbounds nuw (i8, ptr addrspace(8) @block, i64 20), align 4
      ret void
    }

    attributes #0 = { "feme.shader.stage"="vertex" }

    !0 = !{i32 30, i32 0}
    !1 = !{!0}
    !2 = !{!0}
    !3 = !{i32 35, i32 0}
    !4 = !{!3}
    !5 = !{i32 0, !4}
    !6 = !{!5}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  // No raw load/store survives against the array-of-struct member's own
  // two real leaf members (`x`/`y`).
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<StoreInst>(&I) || isa<LoadInst>(&I));

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  // Two elements: `s`'s own `x` (RowCount 3, one row per array instance)
  // and `y` (RowCount 3) -- not one bogus, undersized element for the
  // whole array-of-struct member.
  ASSERT_EQ(Sig->Elements.size(), 2u);

  DenseMap<uint32_t, DenseMap<uint32_t, uint64_t>> ValuesByElementIDAndRow;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    uint32_t ElementID =
        getStageOpConstantOperand(*CI, /*Offset=*/0).value_or(~0u);
    uint32_t Row = getStageOpConstantOperand(*CI, /*Offset=*/1).value_or(~0u);
    uint64_t Value = 0;
    if (auto *CInt = dyn_cast<ConstantInt>(CI->getArgOperand(3)))
      Value = CInt->getZExtValue();
    ValuesByElementIDAndRow[ElementID][Row] = Value;
  }
  // Exactly 2 distinct `ElementID`s used -- confirms `x`'s own three
  // array instances (values 10, 11, 12) and `y`'s own three array
  // instances (values 20, 21, 22) each landed on their own distinct,
  // non-colliding `ElementID`, instead of the pre-fix bug's single,
  // undersized shared element.
  ASSERT_EQ(ValuesByElementIDAndRow.size(), 2u);
  SmallVector<SmallVector<uint64_t, 3>, 2> RowValuesByElement;
  for (const auto &KV : ValuesByElementIDAndRow) {
    SmallVector<uint64_t, 3> RowValues;
    for (const auto &RowKV : KV.second)
      RowValues.push_back(RowKV.second);
    llvm::sort(RowValues);
    RowValuesByElement.push_back(std::move(RowValues));
  }
  llvm::sort(RowValuesByElement);
  ASSERT_EQ(RowValuesByElement.size(), 2u);
  EXPECT_EQ(RowValuesByElement[0], (SmallVector<uint64_t, 3>{10, 11, 12}));
  EXPECT_EQ(RowValuesByElement[1], (SmallVector<uint64_t, 3>{20, 21, 22}));
}

/// (Roadmap L94(j)) A per-vertex-arrayed `Input` (`RowCountIsVertexArray`,
/// `isPerVertexArrayInputGlobal` true here since this is a Domain-stage
/// `Input`) wrapping a genuine multi-member nested struct's own inner
/// array -- e.g. a Domain-stage `in struct {float dummy; vec4 v;}
/// testStructArray[][3];` reading a Hull-stage per-control-point `Output`
/// of that same shape, `dEQP-VK.pipeline.pipeline_library.
/// interface_matching.vector_length.*member_of_array_of_structures_vert_
/// tesc_out_tese_in_frag`'s own consuming side. `StageIOGlobalVariable
/// Pattern` only peels *one* outer `ArrayType` level before checking for a
/// `StructType`, so this doubly-arrayed shape never gets `feme.spirv.
/// MemberDecorations` metadata attached at all (unlike `RewritesSingle
/// MemberBlockArrayOfGenuineMultiMemberNestedStruct`'s own singly-arrayed
/// shape, above) -- it falls to `addElements`' plain (non-block) path
/// instead, which already decomposed this same struct-array content via
/// `addStageIOStructMembers` (this milestone's own preceding session,
/// L94(i)) but deliberately excluded the `RowCountIsVertexArray` case
/// rather than risk an under-tested interaction, leaving it on a single,
/// opaque `addElement` call that undersized/mistyped the element (a
/// rendering mismatch, not a crash). Fixed by removing that exclusion and
/// forwarding `RowCountIsVertexArray` through to every leaf `addElement`
/// call `addStageIOStructMembers` makes, via a new `AddDecomposedElement`
/// wrapper lambda (`addStageIOStructMembers`'s own generic `AddElement`
/// callback signature has no room for this flag, silently defaulting it
/// to `false` otherwise).
TEST(CanonicalizeStageTest,
     ThreadsRowCountIsVertexArrayThroughPlainPathStructArrayDecomposition) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @testStructArray = external addrspace(7) global [1 x [3 x { float, <4 x float> }]], !spirv.Decorations !0
    define <4 x float> @main(i32 %i) #0 {
      %p = getelementptr inbounds [1 x [3 x { float, <4 x float> }]], ptr addrspace(7) @testStructArray, i32 0, i32 %i, i32 2, i32 1
      %v = load <4 x float>, ptr addrspace(7) %p
      ret <4 x float> %v
    }
    attributes #0 = { "feme.shader.stage"="domain" }
    !0 = !{!1}
    !1 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  // No raw load survives against either of `testStructArray`'s two real
  // leaf members (`dummy`/`variableInStruct`).
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<LoadInst>(&I));

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  // Two elements -- `dummy` and `variableInStruct` -- not one bogus,
  // undersized element for the whole array-of-struct member.
  ASSERT_EQ(Sig->Elements.size(), 2u);
  for (const SignatureElement &Elt : Sig->Elements) {
    // Each leaf's own inner array extent (3) is its real `RowCount`,
    // independent of the outer per-vertex dimension `%i` addresses.
    EXPECT_EQ(Elt.RowCount, 3u);
    // Both leaves inherit this element's own `RowCountIsVertexArray`,
    // not the wrapper lambda's silently-defaulted `false`.
    EXPECT_TRUE(Elt.RowCountIsVertexArray);
  }

  unsigned SeenLoads = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::InputLoad)
      continue;
    ++SeenLoads;
    // The inner array's own constant index (2) becomes `Row`; the outer
    // per-vertex dimension's own (here, dynamic) index threads through as
    // `Vertex` instead.
    EXPECT_EQ(getStageOpConstantOperand(*CI, /*Row=*/1), 2u);
    EXPECT_EQ(CI->getArgOperand(3), F->getArg(0));
  }
  EXPECT_EQ(SeenLoads, 4u);
}

/// (Roadmap L94(j)) An ordinary, non-`Block`, non-`Patch`
/// genuine multi-member nested struct array declared directly as a whole
/// stage-IO variable's own type -- e.g. a Fragment-stage `in flat struct
/// {float dummy; vec4 v;} testStructArray[3];`, `dEQP-VK.pipeline.
/// pipeline_library.interface_matching.vector_length.*member_of_array_of_
/// structures_vert_tesc_tese_out_frag_in`'s own consuming side. Unlike the
/// doubly-arrayed shape above, this shape's single array level *does* get
/// `feme.spirv.MemberDecorations` metadata attached (`StageIOGlobal
/// VariablePattern`'s own one-level peel exposes the `StructType`
/// directly), routing it through `TakeBlockPath` instead of the plain
/// path. `TakeBlockPath`'s `BlockArrayCount` fold previously applied only
/// to a `Patch`-qualified block array, leaving this shape's
/// `BlockArrayCount` at 0 -- undersizing every leaf's own `RowCount` to 1
/// regardless of the real array extent (3 here), surfaced as `Validate
/// Stage.cpp`'s own "row N is out of range for element M" once a load
/// indexed a non-zero array element. Fixed by also folding
/// `BlockArrayCount` for this shape, distinguished from a genuine
/// per-vertex/per-invocation dynamically-indexed array (which must stay
/// unfolded, see `ThreadsDynamicVertexIndexIntoInterfaceBlockArrayMember
/// Load`/`ThreadsInvocationIndexIntoMultiMemberHullPerInvocationOutput
/// Block`/`FoldsConstantVertexIndexIntoInterfaceBlockArrayMemberVertex
/// Operand`, all still passing unchanged) by combining `Stage`-based
/// per-vertex/per-invocation recognition with a scan of this global's own
/// actual accesses for a non-constant outer array index.
TEST(CanonicalizeStageTest,
     FoldsOrdinaryArrayOfGenuineMultiMemberNestedStructIntoBlockArrayCount) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @testStructArray = external addrspace(7) global [3 x { float, <4 x float> }], !feme.spirv.MemberDecorations !6

    define <4 x float> @main() #0 {
      %p = getelementptr inbounds [3 x { float, <4 x float> }], ptr addrspace(7) @testStructArray, i32 0, i32 2, i32 1
      %v = load <4 x float>, ptr addrspace(7) %p
      ret <4 x float> %v
    }

    attributes #0 = { "feme.shader.stage"="fragment" }

    !0 = !{i32 30, i32 0}
    !1 = !{!0}
    !2 = !{i32 0, !1}
    !3 = !{i32 30, i32 1}
    !4 = !{!3}
    !5 = !{i32 1, !4}
    !6 = !{!2, !5}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<LoadInst>(&I));

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 2u);
  for (const SignatureElement &Elt : Sig->Elements) {
    // Each leaf's own `RowCount` now reflects the real array extent (3),
    // not the pre-fix bug's undersized 1.
    EXPECT_EQ(Elt.RowCount, 3u);
    // This ordinary array isn't a per-vertex/per-invocation dynamic one,
    // so it's never marked as such.
    EXPECT_FALSE(Elt.RowCountIsVertexArray);
  }

  unsigned SeenLoads = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::InputLoad)
      continue;
    ++SeenLoads;
    // The array's own constant index (2) folds into `Row`, exactly the
    // way any other array member's own `RowCount`-widened index would --
    // not into a bogus `Vertex` operand this shape has no use for.
    EXPECT_EQ(getStageOpConstantOperand(*CI, /*Row=*/1), 2u);
  }
  EXPECT_EQ(SeenLoads, 4u);
}

/// (Roadmap L368) The real shape `dEQP-VK.transform_feedback.fuzz.
/// random_geometry.nested_structs_instance_arrays.{2,31}` exercises: a
/// genuine, non-`Patch`, *multi*-member XFB "array of block instances"
/// (`BlockArrayCount` = 2 here) whose second member (`y`, a `vec2 y[2]`
/// -- modeled with the "tight vector marker" wrapper struct
/// `%feme.tight_vector.f32x2` a real SPIR-V-to-LLVM import of this exact
/// shape produces) is stored as *one whole-aggregate* `store` for the
/// second block instance, rather than one store per row. Before this
/// fix, `resolveNestedStageIOField`'s array-of-struct-instance branch
/// pre-folded this instance index multiplicatively
/// (`Instance * Inner.RowCount + Inner.Row`) into a single final `Row`,
/// assuming no further row-decomposition would happen -- but
/// `storeStageIOValue`'s own generic `ArrayType` decomposition branch
/// (needed here regardless, to split this whole-aggregate store into
/// one `feme.stage.output.store.f32` call per row) performs *its own*,
/// separate `Row * RE + R` multiplication on top, squaring the instance
/// index's own contribution (`Instance * RowCount^2` instead of
/// `Instance * RowCount`) -- silently computing out-of-range `Row`
/// values consumed by unchecked, direct `inbounds` GEP arithmetic
/// downstream (`GeometryWrapper.cpp`'s `lowerGeometryOutputStore`),
/// corrupting the heap (`double free or corruption`) rather than
/// tripping any assertion. Fixed by `NestedStageIOField::DeferRowScale`:
/// a leaf whose value spans its whole declared type (same
/// `DL.getTypeAllocSize`, a size-based comparison rather than `Ty ==
/// ValueTy` pointer equality, since the tight-vector-marker wrapper is a
/// different, same-size `Type*`) defers its own instance-index scaling
/// to the one multiplication `storeStageIOValue` will still perform,
/// combining the outer instance index with this leaf's own (still-zero)
/// `Row` *additively* instead.
TEST(CanonicalizeStageTest,
     DefersRowScalingForWholeAggregateMemberOfXfbBlockArrayInstance) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    %feme.tight_vector.f32x2 = type { [2 x float] }

    @testBlockArray = external addrspace(8) global [2 x <{ i32, [2 x <2 x float>] }>], !spirv.Decorations !0, !feme.spirv.MemberDecorations !5

    define void @main() #0 {
      %px0 = getelementptr inbounds [2 x <{ i32, [2 x <2 x float>] }>], ptr addrspace(8) @testBlockArray, i32 0, i32 0, i32 0
      store i32 10, ptr addrspace(8) %px0
      %py1 = getelementptr inbounds [2 x <{ i32, [2 x <2 x float>] }>], ptr addrspace(8) @testBlockArray, i32 0, i32 1, i32 1
      store [2 x %feme.tight_vector.f32x2] [%feme.tight_vector.f32x2 { [2 x float] [float 1.000000e+00, float 2.000000e+00] }, %feme.tight_vector.f32x2 { [2 x float] [float 3.000000e+00, float 4.000000e+00] }], ptr addrspace(8) %py1
      ret void
    }

    attributes #0 = { "feme.shader.stage"="geometry" }

    !0 = !{!1, !2, !3}
    !1 = !{i32 30, i32 0}
    !2 = !{i32 36, i32 0}
    !3 = !{i32 37, i32 56}
    !4 = !{i32 35, i32 0}
    !5 = !{!6, !7}
    !6 = !{i32 0, !8}
    !8 = !{!4}
    !7 = !{i32 1, !9}
    !9 = !{!10}
    !10 = !{i32 35, i32 4}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  // No raw, un-canonicalized store survives -- `storeStageIOValue` fully
  // decomposes the whole-aggregate store into one call per row/
  // component instead of leaving it as a direct store to the still-
  // `external` SPIR-V global.
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<StoreInst>(&I));

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 2u);
  // `y`'s own `RowCount` is widened by `BlockArrayCount` (2) on top of
  // its own natural per-instance row count (2): 2 * 2 = 4 total rows,
  // not the squared bug's own even-larger (but coincidentally also
  // plausible-looking) value.
  EXPECT_EQ(Sig->Elements[1].RowCount, 4u);

  std::set<uint64_t> SeenRows;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    if (cast<ConstantInt>(CI->getArgOperand(0))->getZExtValue() != 1)
      continue;
    std::optional<uint64_t> Row = getStageOpConstantOperand(*CI, /*Row=*/1);
    ASSERT_TRUE(Row.has_value());
    SeenRows.insert(*Row);
  }
  // The second block instance's own two rows land at `Row` 2 and 3
  // (`Instance(1) * RowCount(2) + {0,1}`) -- not the pre-fix double-
  // scaling bug's squared `Row` 4 and 5 (`Instance(1) * RowCount(2)^2 +
  // {0,1}`), which would silently address past this element's own
  // sized storage.
  EXPECT_EQ(SeenRows, (std::set<uint64_t>{2u, 3u}));
}

/// Whether \p V transitively (through any chain of `zext`/`mul`/`add`)
/// uses \p Arg as one of its leaf operands -- used below to confirm
/// `combineDynamicRowTerms`'s own materialized `Row` value genuinely
/// combines *both* dynamic indices instead of silently dropping one.
static bool usesArgTransitively(Value *V, Argument *Arg) {
  if (V == Arg)
    return true;
  auto *I = dyn_cast<Instruction>(V);
  if (!I)
    return false;
  for (Value *Op : I->operands())
    if (usesArgTransitively(Op, Arg))
      return true;
  return false;
}

/// (Roadmap H115/H117/H118) The real shape a `dEQP-VK.tessellation.
/// user_defined_io.per_patch_block`/`per_patch_block_array`/
/// `per_vertex_block` tessellation-control shader's own per-invocation
/// array-of-struct member write takes -- confirmed against a real
/// `feme-translate`-imported CTS SPIR-V dump (`spirv_var_21`'s own GEP
/// shape: `getelementptr ..., i32 0, i32 2, i32 %dyn1, i32 2, i32 %dyn2`)
/// -- a genuine multi-member nested struct (`{ i32, i32, [2 x float] }`)
/// held in an array (`blockSa`, roadmap H115's own running example),
/// whose own array-typed member (`z`) is *itself* accessed through a
/// second, independently dynamic (loop-carried) index: `blockSa[i].z[j]`.
/// Before this fix, `getDynamicRowIndexedAccess` only ever recognized a
/// *single* trailing non-constant index with nothing after it (roadmap
/// H7w's own `gl_ClipDistance[i]` shape) -- neither a further constant
/// member-select following a dynamic array index, nor a second dynamic
/// index nested inside *that* member, so this whole access (and, when
/// the resulting dead `GetElementPtrInst` had no remaining load/store
/// consumer on some CTS-generated-but-never-taken control-flow path, even
/// some structurally similar but ultimately-unused ones) fell through to
/// an unrewritten raw store/dead address computation on the still-
/// `external` SPIR-V-derived global -- an unresolvable symbol at JIT-link
/// time (`LLJIT`'s own "Symbols not found: [ spirv_var_N ]"). Fixed by
/// `collectDynamicRowTerms`, which recursively walks the whole GEP index
/// sequence (mirroring `resolveNestedStageIOField`'s own compile-time
/// recursion) and accumulates one (index, multiplier) term per dynamic
/// index found, later combined by `combineDynamicRowTerms` into a single
/// flattened `Row` (`j * 1 + i * 2` here, since `z`'s own `RowCount` is 2
/// and `blockSa` has 2 instances).
TEST(CanonicalizeStageTest,
     ThreadsDoublyDynamicIndexIntoArrayOfNestedStructMemberOutputStore) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @block = external addrspace(8) global { [2 x { i32, i32, [2 x float] }], float }, !spirv.Decorations !2, !feme.spirv.MemberDecorations !9

    define void @main(i32 %i, i32 %j, float %v) #0 {
      %p = getelementptr inbounds { [2 x { i32, i32, [2 x float] }], float }, ptr addrspace(8) @block, i32 0, i32 0, i32 %i, i32 2, i32 %j
      store float %v, ptr addrspace(8) %p
      ret void
    }

    attributes #0 = { "feme.shader.stage"="vertex" }

    !0 = !{i32 36, i32 0}
    !1 = !{i32 37, i32 20}
    !2 = !{!0, !1}
    !3 = !{i32 35, i32 0}
    !4 = !{!3}
    !5 = !{i32 0, !4}
    !6 = !{i32 35, i32 32}
    !7 = !{!6}
    !8 = !{i32 1, !7}
    !9 = !{!5, !8}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  Argument *IArg = F->getArg(0);
  Argument *JArg = F->getArg(1);
  Argument *VArg = F->getArg(2);

  // No raw store against `@block` (nor any leftover dead `GEP` into it)
  // survives -- both this fix's dynamic-row-term combination and its
  // sibling dead-GEP cleanup sweep matter here. (A `StoreInst` into the
  // shadow value's own local alloca, roadmap H2e, legitimately remains;
  // what matters is that its pointer is not `@block` itself.)
  for (Instruction &I : instructions(F)) {
    if (auto *SI = dyn_cast<StoreInst>(&I))
      EXPECT_NE(SI->getPointerOperand()->stripPointerCasts(),
                M->getGlobalVariable("block"));
    if (auto *GEP = dyn_cast<GetElementPtrInst>(&I))
      EXPECT_NE(GEP->getPointerOperand()->stripPointerCasts(),
                M->getGlobalVariable("block"));
  }

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  // Four leaf elements: the array-of-struct member's own `x`/`y`/`z`
  // (RowCounts 1/1/4 -- `z`'s own inner `[2 x float]` folded together
  // with `block`'s own 2 array instances), plus the trailing scalar
  // `float` (RowCount 1).
  ASSERT_EQ(Sig->Elements.size(), 4u);
  EXPECT_EQ(Sig->Elements[2].RowCount, 4u);

  unsigned SeenStores = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    ++SeenStores;
    EXPECT_EQ(cast<ConstantInt>(CI->getArgOperand(0))->getZExtValue(),
              Sig->Elements[2].ElementID);
    // `Row` (operand 1) is neither argument directly -- it is
    // `combineDynamicRowTerms`'s own materialized `j + i * 2` (or an
    // equivalent commuted form) -- but it must still transitively use
    // *both* dynamic indices, not just one.
    Value *Row = CI->getArgOperand(1);
    EXPECT_FALSE(isa<Constant>(Row));
    EXPECT_TRUE(usesArgTransitively(Row, IArg));
    EXPECT_TRUE(usesArgTransitively(Row, JArg));
    EXPECT_EQ(CI->getArgOperand(3), VArg);
  }
  EXPECT_EQ(SeenStores, 1u);
}

/// (Roadmap L226) The real shape `ThreadsDoublyDynamicIndexIntoArrayOf
/// NestedStructMemberOutputStore` above missed: a `patch out` interface
/// block declared with one or more *preceding* real members before its
/// own array-of-genuine-multi-member-nested-struct one (e.g. `dEQP-VK.
/// tessellation.user_defined_io.per_patch_block`'s own `TheBlock { S
/// blockS; float blockFa[3]; S blockSa[2]; float blockF; } tcBlock;`,
/// confirmed against a real `feme-translate`-imported CTS SPIR-V dump),
/// forcing `layOutStructIfOffsetsMatch` to insert a synthetic `[N x i8]`
/// alignment-gap pad field (roadmap L105) between the preceding member
/// and `blockSa` to keep the LLVM struct's own natural layout matching
/// SPIR-V's explicit `Offset` decorations. Before this fix,
/// `collectDynamicRowTerms`'s own constant-index `StructType` branch
/// summed `getStageIOLeafElementCount` over *every* preceding member,
/// including any such synthetic pad field, unlike every other `IDStart`
/// accumulation loop in this file (`resolveOffsetWithinElement`,
/// `resolveNestedStageIOField`), which all skip a pad field via
/// `isStageIOPadField` first -- silently counting the pad as though it
/// contributed one real leaf `SignatureElement`, so `Dyn->Member` (the
/// flattened leaf index `collectDynamicRowTerms` reports) came out one
/// too high for every pad field preceding the selected member. This
/// pushed `Dyn->Member` out of `ElementIDs[GV]`'s real bounds whenever a
/// preceding pad was present, tripping `resolveStageIOAccess`'s own
/// bounds check (`Dyn->Member >= It->second.size()`) and leaving the
/// whole access unconverted -- an unresolvable `external` SPIR-V-derived
/// global at JIT-link time (`LLJIT`'s own "Symbols not found: [
/// spirv_var_N ]"), the `dEQP-VK.tessellation.user_defined_io.*` group's
/// own 27-case failure. Fixed by skipping `isStageIOPadField` members the
/// same way as every other `IDStart` loop in this file already does.
TEST(CanonicalizeStageTest,
     SkipsSyntheticPadFieldPrecedingArrayOfNestedStructMember) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @block = external addrspace(8) global <{ float, [4 x i8], [2 x { i32, i32, [2 x float] }], float }>, !spirv.Decorations !2, !feme.spirv.MemberDecorations !10

    define void @main(i32 %i, i32 %j, float %v) #0 {
      %p = getelementptr inbounds <{ float, [4 x i8], [2 x { i32, i32, [2 x float] }], float }>, ptr addrspace(8) @block, i32 0, i32 2, i32 %i, i32 2, i32 %j
      store float %v, ptr addrspace(8) %p
      ret void
    }

    attributes #0 = { "feme.shader.stage"="hull" }

    !0 = !{i32 36, i32 0}
    !1 = !{i32 37, i32 20}
    !2 = !{!0, !1}
    !3 = !{i32 35, i32 0}
    !4 = !{!3}
    !5 = !{i32 0, !4}
    !6 = !{i32 35, i32 16}
    !7 = !{!6}
    !8 = !{i32 1, !7}
    !9 = !{i32 35, i32 48}
    !10 = !{!5, !8, !9}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  Argument *IArg = F->getArg(0);
  Argument *JArg = F->getArg(1);
  Argument *VArg = F->getArg(2);

  // No raw store against `@block` (nor any leftover dead `GEP` into it)
  // survives.
  for (Instruction &I : instructions(F)) {
    if (auto *SI = dyn_cast<StoreInst>(&I))
      EXPECT_NE(SI->getPointerOperand()->stripPointerCasts(),
                M->getGlobalVariable("block"));
    if (auto *GEP = dyn_cast<GetElementPtrInst>(&I))
      EXPECT_NE(GEP->getPointerOperand()->stripPointerCasts(),
                M->getGlobalVariable("block"));
  }

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  // Five leaf elements: the leading scalar `float` (the pad field itself
  // contributes none), the array-of-struct member's own `x`/`y`/`z`, and
  // the trailing scalar `float`.
  ASSERT_EQ(Sig->Elements.size(), 5u);
  EXPECT_EQ(Sig->Elements[3].RowCount, 4u);

  unsigned SeenStores = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    ++SeenStores;
    // The pad-skip fix's whole point: without it, this `ElementID`
    // would have been one `SignatureElement` too high (colliding with
    // the trailing scalar `float`'s own ID, or out of bounds entirely),
    // rather than `z`'s own real ID.
    EXPECT_EQ(cast<ConstantInt>(CI->getArgOperand(0))->getZExtValue(),
              Sig->Elements[3].ElementID);
    Value *Row = CI->getArgOperand(1);
    EXPECT_FALSE(isa<Constant>(Row));
    EXPECT_TRUE(usesArgTransitively(Row, IArg));
    EXPECT_TRUE(usesArgTransitively(Row, JArg));
    EXPECT_EQ(CI->getArgOperand(3), VArg);
  }
  EXPECT_EQ(SeenStores, 1u);
}

/// (Roadmap H118) A Hull entry's own per-invocation `Output` interface
/// block (e.g. `dEQP-VK.tessellation.user_defined_io.per_vertex_block`'s
/// own `out PerVertexBlock { vec4 a; float b; } outBlock[];`, indexed by
/// `gl_InvocationID`, never `Patch`-decorated) is a genuine multi-member
/// nested struct (`TakeBlockPath` must run, decomposing it into one
/// `SignatureElement` per real member -- skipping this, this milestone's
/// own original mistake, silently collapsed every member onto one
/// shared, wrongly-typed shadow value and crashed
/// `PromoteMemToReg`/`isAllocaPromotable`'s own assertion) wrapped in an
/// outer array that is the dynamically-indexed per-invocation dimension
/// itself -- unlike H117's own `per_patch_block_array` (a `Patch`-
/// qualified block array, a genuine *static* array of independently
/// captured instances), this array must NOT fold into `RowCount`
/// (`BlockArrayCount` stays 0): each member's own `RowCount` stays 1, and
/// the dynamic invocation index threads through as this store's own
/// `Vertex` operand instead, exactly like `getDynamicVertexIndexedAccess`'s
/// own plain (non-block) counterpart already does for a single-member
/// per-vertex output.
TEST(CanonicalizeStageTest,
     ThreadsInvocationIndexIntoMultiMemberHullPerInvocationOutputBlock) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @out_block = external addrspace(8) global [4 x { <4 x float>, float }], !spirv.Decorations !0, !feme.spirv.MemberDecorations !7

    define void @main(i32 %invocation, <4 x float> %a, float %b) #0 {
      %pa = getelementptr inbounds [4 x { <4 x float>, float }], ptr addrspace(8) @out_block, i32 0, i32 %invocation, i32 0
      store <4 x float> %a, ptr addrspace(8) %pa
      %pb = getelementptr inbounds [4 x { <4 x float>, float }], ptr addrspace(8) @out_block, i32 0, i32 %invocation, i32 1
      store float %b, ptr addrspace(8) %pb
      ret void
    }

    attributes #0 = { "feme.shader.stage"="hull" }

    !0 = !{!1}
    !1 = !{i32 30, i32 0}
    !2 = !{i32 30, i32 0}
    !3 = !{!2}
    !4 = !{i32 0, !3}
    !5 = !{i32 30, i32 1}
    !6 = !{!5}
    !7 = !{!4, !8}
    !8 = !{i32 1, !6}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  Argument *InvocationArg = F->getArg(0);

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  // Two leaf elements, one per real member -- `TakeBlockPath`'s own
  // per-member decomposition ran despite the outer array, rather than
  // silently collapsing both members onto one shared shadow value.
  ASSERT_EQ(Sig->Elements.size(), 2u);
  // Neither member's own `RowCount` is widened by the outer per-
  // invocation array (`BlockArrayCount` must stay 0 for this non-`Patch`
  // shape): the invocation index is a dynamically-indexed `Vertex`
  // operand, never folded into `Row`.
  EXPECT_EQ(Sig->Elements[0].RowCount, 1u);
  EXPECT_EQ(Sig->Elements[1].RowCount, 1u);

  unsigned SeenStores = 0;
  std::set<uint64_t> SeenElementIDs;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    ++SeenStores;
    SeenElementIDs.insert(
        cast<ConstantInt>(CI->getArgOperand(0))->getZExtValue());
    Value *Row = CI->getArgOperand(1);
    Value *Vertex = CI->getArgOperand(4);
    // `Row` is this member's own constant 0 (not widened by the array),
    // and the invocation index threads through as `Vertex` instead.
    if (auto *RowConst = dyn_cast_or_null<ConstantInt>(Row))
      EXPECT_EQ(RowConst->getZExtValue(), 0u);
    else
      EXPECT_EQ(Row, nullptr);
    EXPECT_TRUE(usesArgTransitively(Vertex, InvocationArg));
  }
  // One store per real member (the `<4 x float>` member's own per-
  // component splitting still shares its own single `ElementID`).
  EXPECT_EQ(SeenElementIDs.size(), 2u);
  EXPECT_GE(SeenStores, 2u);
}

/// (Roadmap L111) `gl_SampleMask[i]` -- a fragment shader's own
/// multisample coverage-mask output, `BuiltIn` `SampleMask` (20) -- with a
/// non-constant (loop-carried) index `i`, the shape a real
/// `dEQP-VK.pipeline.pipeline_library.graphics_library.misc.other.
/// unusual_multisample_state` fragment shader's own
/// `for (i = 0; i < N; ++i) gl_SampleMask[i] = sampleMask & gl_SampleMaskIn[i];`
/// compiles into. Despite sharing `ThreadsDynamicVertexIndexIntoOutputStore`'s
/// exact structural shape (a plain `ArrayType` global in address space 8,
/// its outer array dimension indexed non-constantly), this is not a
/// per-vertex/per-primitive output array at all -- it is a single
/// fragment invocation's own multi-word coverage mask, with no
/// per-vertex/per-primitive dimension for a `Vertex` operand to occupy.
/// Before this fix, `isDynamicIndexedArrayGlobal` claimed this shape
/// unconditionally (it did not yet exclude `SampleMask`), threading the
/// sample index through as a bogus `Vertex` operand instead of `Row` --
/// rejected by `ValidateStagePass`'s `validateVertex` ("has a
/// non-constant vertex operand, illegal outside the geometry/mesh
/// stages").
TEST(CanonicalizeStageTest, ThreadsDynamicRowIndexIntoSampleMaskOutputStore) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_SampleMask = external addrspace(8) global [1 x i32], !spirv.Decorations !0
    define void @main(i32 %i, i32 %v) #0 {
      %p = getelementptr inbounds [1 x i32], ptr addrspace(8) @gl_SampleMask, i32 0, i32 %i
      store i32 %v, ptr addrspace(8) %p
      ret void
    }
    attributes #0 = { "feme.shader.stage"="fragment" }
    !0 = !{!1}
    !1 = !{i32 11, i32 20}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  Argument *IArg = F->getArg(0);
  Argument *VArg = F->getArg(1);

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);
  EXPECT_EQ(Sig->Elements[0].SystemValue, SignatureSystemValue::Coverage);

  unsigned SeenStores = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    ++SeenStores;
    EXPECT_EQ(cast<ConstantInt>(CI->getArgOperand(0))->getZExtValue(),
              Sig->Elements[0].ElementID);
    // `Row` (operand 1) is the non-constant loop index itself -- not the
    // bogus `Vertex` operand (operand 4) this shape was wrongly given
    // before this fix.
    EXPECT_EQ(CI->getArgOperand(1), IArg);
    EXPECT_FALSE(isa<Constant>(CI->getArgOperand(1)));
    EXPECT_EQ(CI->getArgOperand(3), VArg);
  }
  EXPECT_EQ(SeenStores, 1u);

  // No store targets `@gl_SampleMask` directly anymore.
  for (Instruction &I : instructions(F))
    if (auto *SI = dyn_cast<StoreInst>(&I))
      EXPECT_FALSE(isa<GlobalVariable>(SI->getPointerOperand()));
}

/// (Roadmap L134(c)) A single-real-member `Block`-decorated interface
/// block whose one member carries its own `Location`/interpolation-
/// qualifier decorations (rather than the whole variable itself, the
/// shape a `dEQP-VK.draw.renderpass.multiple_interpolation.structured.*`
/// CTS case's own per-interpolation-qualifier fragment input takes once
/// only one qualifier variant survives compile-time member folding) still
/// gets a real `Location` -- not left `std::nullopt`, the "fragment input
/// element N has no location to link against a vertex output"
/// `vkCreateGraphicsPipelines` rejection this milestone's own CTS sweep
/// isolated for this exact shape, before this fix.
TEST(CanonicalizeStageTest,
     PreservesLocationForSingleMemberBlockWithPerMemberDecoration) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @ifb = external addrspace(7) constant { <4 x float> }, !feme.spirv.MemberDecorations !10
    @out_color = external addrspace(8) global <4 x float>, !spirv.Decorations !3
    define void @main() #0 {
      %v = load { <4 x float> }, ptr addrspace(7) @ifb
      %e0 = extractvalue { <4 x float> } %v, 0
      store <4 x float> %e0, ptr addrspace(8) @out_color
      ret void
    }
    attributes #0 = { "feme.shader.stage"="fragment" }
    !3 = !{!4}
    !4 = !{i32 30, i32 0}
    !10 = !{!12}
    !12 = !{i32 0, !121}
    !121 = !{!122, !123}
    !122 = !{i32 17}
    !123 = !{i32 30, i32 3}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 2u);
  const SignatureElement *In = nullptr;
  for (const SignatureElement &E : Sig->Elements)
    if (E.Direction == SignatureDirection::Input)
      In = &E;
  ASSERT_TRUE(In);
  ASSERT_TRUE(In->Location.has_value());
  EXPECT_EQ(*In->Location, 3u);
  EXPECT_EQ(In->Interpolation, SignatureInterpolationMode::PerspectiveSample);
}

/// (Roadmap L136) A load whose pointer operand is a `select` between two
/// distinct stage-IO `Input` globals -- the shape LLVM folds a per-branch
/// "read a different varying" `if`/`else` into (`dEQP-VK.draw.renderpass.
/// output_location.shuffle.inputs-outputs`'s own fragment shader:
/// `frag_out0 = cond ? color_in0 : color_in1;`) -- is rewritten into a
/// value-level `select` between two independently-resolved
/// `feme.stage.input.load` calls, rather than left an unconverted load
/// through a raw pointer `select` that references both globals directly
/// (surviving, unresolved, all the way to JIT-link time as two undefined
/// external symbols before this fix).
TEST(CanonicalizeStageTest, RewritesLoadThroughSelectOfDistinctInputGlobals) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @color_in0 = external addrspace(7) constant float, !spirv.Decorations !0
    @color_in1 = external addrspace(7) constant float, !spirv.Decorations !1
    @frag_out0 = external addrspace(8) global float, !spirv.Decorations !2
    define void @main(i1 %cond) #0 {
      %p = select i1 %cond, ptr addrspace(7) @color_in0, ptr addrspace(7) @color_in1
      %v = load float, ptr addrspace(7) %p
      store float %v, ptr addrspace(8) @frag_out0
      ret void
    }
    attributes #0 = { "feme.shader.stage"="fragment" }
    !0 = !{!10}
    !10 = !{i32 30, i32 0}
    !1 = !{!11}
    !11 = !{i32 30, i32 1}
    !2 = !{!12}
    !12 = !{i32 30, i32 2}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  ASSERT_TRUE(F);
  Argument *Cond = F->getArg(0);

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 3u);
  const SignatureElement *In0 = nullptr, *In1 = nullptr, *Out = nullptr;
  for (const SignatureElement &E : Sig->Elements) {
    if (E.Direction == SignatureDirection::Output) {
      Out = &E;
      continue;
    }
    if (!In0)
      In0 = &E;
    else
      In1 = &E;
  }
  ASSERT_TRUE(In0 && In1 && Out);
  // Both inputs keep their own distinct `Location`, matched up below by
  // whichever one each `feme.stage.input.load` call actually reads.
  ASSERT_TRUE(In0->Location.has_value());
  ASSERT_TRUE(In1->Location.has_value());
  EXPECT_NE(*In0->Location, *In1->Location);

  // No load/store references either raw global directly anymore.
  for (Instruction &I : instructions(F)) {
    if (auto *LI = dyn_cast<LoadInst>(&I))
      EXPECT_FALSE(isa<GlobalVariable>(LI->getPointerOperand()));
    if (auto *SI = dyn_cast<StoreInst>(&I))
      EXPECT_FALSE(isa<GlobalVariable>(SI->getPointerOperand()));
  }

  // Exactly two `feme.stage.input.load` calls (one per selected global,
  // each independently resolved), value-selected on the original
  // condition, and exactly one `feme.stage.output.store` for the result.
  SmallVector<CallInst *, 2> InputLoads;
  CallInst *OutputStore = nullptr;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind))
      continue;
    if (Kind == StageOpKind::InputLoad)
      InputLoads.push_back(CI);
    else if (Kind == StageOpKind::OutputStore)
      OutputStore = CI;
  }
  ASSERT_EQ(InputLoads.size(), 2u);
  ASSERT_TRUE(OutputStore);
  EXPECT_NE(cast<ConstantInt>(InputLoads[0]->getArgOperand(0))->getZExtValue(),
            cast<ConstantInt>(InputLoads[1]->getArgOperand(0))->getZExtValue());

  // Operand 3 is `Val` -- see `storeStageIOValue`'s own
  // `createStageOutputStore(B, ElementID, Row, Component, StoredVal,
  // Zero)` call order.
  auto *Sel = dyn_cast<SelectInst>(OutputStore->getArgOperand(3));
  ASSERT_TRUE(Sel);
  EXPECT_EQ(Sel->getCondition(), Cond);
  EXPECT_TRUE(
      (Sel->getTrueValue() == InputLoads[0] &&
       Sel->getFalseValue() == InputLoads[1]) ||
      (Sel->getTrueValue() == InputLoads[1] &&
       Sel->getFalseValue() == InputLoads[0]));
}

/// (Roadmap L270) A fragment entry's `BuiltIn HelperInvocation` (code 23,
/// `gl_HelperInvocation`) load is rewritten directly into a
/// `feme.stage.is_helper` call (`createStageIsHelper`) -- the same op
/// DXIL's own `IsHelperLane` opcode (221) already raises to -- rather
/// than being misclassified as a plain, `Location`-less user varying
/// input (previously: `getSystemValueForBuiltIn` had no case for this
/// builtin at all, so it fell through to `SignatureSystemValue::None`,
/// which is exactly what `GraphicsPipeline.cpp`'s own
/// `validateStageInterfaces` rejects with `"fragment input element N has
/// no location to link against a vertex output"` --
/// `dEQP-VK.glsl.atomic_operations.*`'s own fragment-stage variants all
/// hit this, since glslang always guards a fragment shader's SSBO/image
/// read-modify-write with `if (!gl_HelperInvocation) { ... }`). Also
/// asserts the `HelperInvocation` global itself gets no `SignatureElement`
/// at all (it is deliberately excluded from the ordinary
/// `InputGlobals`/`addElement` path).
TEST(CanonicalizeStageTest, RewritesHelperInvocationBuiltinToIsHelperCall) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_HelperInvocation = external addrspace(8) global i1, !spirv.Decorations !0
    @gl_FragDepth = external addrspace(8) global float, !spirv.Decorations !1
    define void @main() #0 {
      %h = load i1, ptr addrspace(8) @gl_HelperInvocation
      %d = select i1 %h, float 0.0, float 1.0
      store float %d, ptr addrspace(8) @gl_FragDepth
      ret void
    }
    attributes #0 = { "feme.shader.stage"="fragment" }
    !0 = !{!2}
    !1 = !{!3}
    !2 = !{i32 11, i32 23}
    !3 = !{i32 11, i32 22}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  bool SawIsHelper = false;
  for (Instruction &I : instructions(F))
    if (auto *CI = dyn_cast<CallInst>(&I)) {
      StageOpKind Kind;
      if (isStageOpCall(*CI, &Kind) && Kind == StageOpKind::IsHelper) {
        SawIsHelper = true;
        EXPECT_TRUE(CI->getType()->isIntegerTy(1));
      }
    }
  EXPECT_TRUE(SawIsHelper);

  // `gl_HelperInvocation` itself must never have made it into the
  // signature -- it is routed entirely around `SignatureElement`.
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  for (const SignatureElement &Elt : Sig->Elements)
    EXPECT_NE(Elt.SystemValue, SignatureSystemValue::IsHelperLane);
}

/// (Roadmap L271) A vertex-stage `out` varying that is declared (has a
/// `Location` decoration) but never actually stored to anywhere in the
/// entry's body -- legal per the Vulkan spec, whose value is then simply
/// undefined for a later stage to read (exactly the shape
/// `dEQP-VK.glsl.atomic_operations.*_vertex`'s own `outData` output is:
/// `vktShaderExecutor.cpp`'s `ShaderExecutor` framework always declares
/// one `layout(location=N) out` variable per `ShaderSpec::outputs` entry
/// and links a later stage's own passthrough input against the same
/// location, whether or not the shader body actually assigns it) still
/// gets a `SignatureElement` at that `Location`, so a later stage's own
/// genuinely-matching input can still resolve against it
/// (`GraphicsPipeline.cpp`'s `validateStageInterfaces`, which previously
/// rejected this shape outright with `"fragment input location N has no
/// matching vertex stage output"`, since the ordinary load/store-walk
/// discovery loop has no instruction to discover an unwritten global
/// through).
TEST(CanonicalizeStageTest,
    RecordsDeclaredButNeverWrittenOutputAsSignatureElement) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_Position = external addrspace(8) global <4 x float>, !spirv.Decorations !0
    @out_data = external addrspace(8) global i32, !spirv.Decorations !1
    define void @main() #0 {
      store <4 x float> zeroinitializer, ptr addrspace(8) @gl_Position
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !0 = !{!2}
    !1 = !{!3}
    !2 = !{i32 11, i32 0}
    !3 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());

  const SignatureElement *OutData =
      findElementByLocation(*Sig, SignatureDirection::Output, 0);
  ASSERT_NE(OutData, nullptr);
}

/// (Roadmap L480) A declared-but-never-written `Output` global whose own
/// LLVM type is a single-member wrapper (`%DataOutput = OpTypeStruct
/// %Data`, no `Block`-level member decorations of its own, so
/// `!feme.spirv.MemberDecorations` is absent -- unlike a genuine XFB
/// `Block`) whose one real member (`%Data`) is itself a genuine
/// multi-member nested struct (a matrix, a `vec4`, and four scalar
/// `float`s) -- `dEQP-VK.spirv_assembly.instruction.graphics.
/// variable_init.output.struct`'s own exact shape. This case's
/// `HasRealInitializer` path above synthesizes a real whole-aggregate
/// `StoreInst` so the ordinary store-rewriting walk picks it up "exactly
/// like any other output write", per the SPIR-V spec's own "value from
/// the start of the invocation" semantics for an unwritten `Output`
/// variable with an initializer -- but that synthesized store's own
/// value type was, before this fix, left as the unpeeled, single-member
/// `%DataOutput` wrapper, disagreeing with `addElements`' own
/// construction-side decomposition of `%Data`'s six real members into
/// six separate `SignatureElement`s/`ElementID`s. The mismatch crashed
/// (an out-of-range `ExtractValueInst` member index, routed through the
/// same underlying type-indexing code -- and so the same assertion
/// text -- as an invalid `GetElementPtrInst`) rather than merely
/// mis-rendering, making this a regression test for a genuine compiler
/// abort, not just a numeric-correctness bug.
TEST(CanonicalizeStageTest,
    RewritesNeverWrittenSingleMemberWrappedNestedStructOutputInitializer) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    %Data = type { [2 x <4 x float>], <4 x float>, float, float, float, float }
    %DataOutput = type <{ %Data }>
    @gl_Position = external addrspace(8) global <4 x float>, !spirv.Decorations !0
    @spirv_var = addrspace(8) global %DataOutput <{ %Data { [2 x <4 x float>] [<4 x float> <float 1.0, float 2.0, float 3.0, float 4.0>, <4 x float> <float 5.0, float 6.0, float 7.0, float 8.0>], <4 x float> <float 9.0, float 10.0, float 11.0, float 12.0>, float 13.0, float 14.0, float 15.0, float 16.0 } }>, !spirv.Decorations !1
    define void @main() #0 {
      store <4 x float> zeroinitializer, ptr addrspace(8) @gl_Position
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !0 = !{!2}
    !1 = !{!3}
    !2 = !{i32 11, i32 0}
    !3 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());

  // No raw load/store survives against `@spirv_var`: every one of
  // `%Data`'s six real members must be rewritten into its own
  // `feme.stage.output.store` call, or the global itself remains live
  // and unresolved at JIT-link time.
  for (Instruction &I : instructions(F))
    EXPECT_FALSE(isa<StoreInst>(&I) || isa<LoadInst>(&I));

  // Collect every synthesized output-store's own `ElementID`, confirming
  // all six of `%Data`'s real members (two matrix columns, one `vec4`,
  // and four scalar `float`s) each reach their own distinct
  // `feme.stage.output.store` call rather than being dropped or
  // collapsed onto the wrong `ElementID`.
  std::set<uint32_t> ElementIDs;
  unsigned FloatStoreCount = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    Type *ValTy = CI->getArgOperand(3)->getType();
    if (!ValTy->isFloatTy() && !ValTy->isVectorTy())
      continue;
    uint32_t ElementID =
        getStageOpConstantOperand(*CI, /*Offset=*/0).value_or(~0u);
    ElementIDs.insert(ElementID);
    ++FloatStoreCount;
  }
  // `%Data`'s six real members plus `@gl_Position`'s own `vec4` store
  // (also float-vector-typed, included by the same filter above) -- seven
  // distinct `ElementID`s total, with at least one store reaching each.
  EXPECT_EQ(ElementIDs.size(), 7u);
  EXPECT_GE(FloatStoreCount, 7u);
}

/// (Roadmap L271) Running `CanonicalizeStagePass` a *second* time over an
/// already-canonicalized entry (mirroring `GraphicsPipeline.cpp`'s own
/// two invocations -- once directly, once again, meant as a no-op repeat,
/// inside `feme::cpu::CompiledStage::create`'s later `runPipeline` --
/// see that file's own comment) must not append a spurious duplicate
/// `SignatureElement` for the same declared-but-never-written output the
/// previous test covers: by the second pass, the original `store` has
/// already been rewritten into a `feme.stage.output.store` call, so the
/// underlying `GlobalVariable` has no remaining load/store instruction
/// for the discovery walk to find it through at all -- only this fix's
/// own additional module-globals walk could rediscover it, and must not,
/// once a signature already exists for `F`. (Regression test for the
/// `dEQP-VK.glsl.atomic_operations.add_signed_geometry` crash this
/// exact double-run shape caused before this guard existed.)
TEST(CanonicalizeStageTest,
    SecondCanonicalizePassDoesNotDuplicateUnwrittenOutputElement) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @gl_Position = external addrspace(8) global <4 x float>, !spirv.Decorations !0
    @out_data = external addrspace(8) global i32, !spirv.Decorations !1
    define void @main() #0 {
      store <4 x float> zeroinitializer, ptr addrspace(8) @gl_Position
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !0 = !{!2}
    !1 = !{!3}
    !2 = !{i32 11, i32 0}
    !3 = !{i32 30, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  // A second run over the now-already-canonicalized module: previously
  // this appended a duplicate `SignatureElement`; must now be a genuine
  // no-op (`PreservedAnalyses::areAllPreserved()` -- nothing left to
  // rewrite).
  EXPECT_FALSE(run(*M));

  Function *F = M->getFunction("main");
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());

  unsigned OutDataCount = 0;
  for (const SignatureElement &Elt : Sig->Elements)
    if (Elt.Direction == SignatureDirection::Output && Elt.Location == 0u)
      ++OutDataCount;
  EXPECT_EQ(OutDataCount, 1u);
}

/// Evaluates \p V (a pure integer arithmetic DAG of `add`/`mul`/`udiv`/
/// `zext`/`ConstantInt` built from `combineDynamicRowTerms`/
/// `unscaleDynamicRowForValueTy`) with \p Arg substituted for \p ArgVal --
/// used below to confirm a self-indexed dynamic array store's own
/// materialized `Row` stays within its element's real `RowCount` for
/// every invocation index, not just structurally "uses `Arg`" the way
/// `usesArgTransitively` above only checks.
static uint64_t evalConstIntExpr(Value *V, Argument *Arg, uint64_t ArgVal) {
  if (V == Arg)
    return ArgVal;
  if (auto *CI = dyn_cast<ConstantInt>(V))
    return CI->getZExtValue();
  auto *I = cast<Instruction>(V);
  switch (I->getOpcode()) {
  case Instruction::ZExt:
  case Instruction::Trunc:
    return evalConstIntExpr(I->getOperand(0), Arg, ArgVal);
  case Instruction::Add:
    return evalConstIntExpr(I->getOperand(0), Arg, ArgVal) +
          evalConstIntExpr(I->getOperand(1), Arg, ArgVal);
  case Instruction::Mul:
    return evalConstIntExpr(I->getOperand(0), Arg, ArgVal) *
          evalConstIntExpr(I->getOperand(1), Arg, ArgVal);
  case Instruction::UDiv:
    return evalConstIntExpr(I->getOperand(0), Arg, ArgVal) /
          evalConstIntExpr(I->getOperand(1), Arg, ArgVal);
  default:
    ADD_FAILURE() << "unexpected opcode in Row expression: "
                  << I->getOpcodeName();
    return 0;
  }
}

/// (Roadmap L345) The real shape `dEQP-VK.tessellation.shader_input_
/// output.cross_invocation_per_patch_mat4x3`'s own tessellation-control
/// shader store takes: a `patch`-frequency array whose element type is
/// itself still an array/matrix (`in_te_data0[gl_InvocationID] =
/// someMat4x3`, i.e. `[3 x [4 x <3 x float>]]` self-indexed by just one
/// dynamic index, storing the *whole* inner `[4 x <3 x float>]` value in
/// one store). Before this fix, `collectDynamicRowTerms`'s own `It == End`
/// base case folded the remaining `[4 x <3 x float>]` type's own
/// `RowCount` (4) into the dynamic index's multiplier (`Row = inv * 4`),
/// and `storeStageIOValue`'s own recursion through that same remaining
/// type then multiplied by that same `RowCount` *again* while decomposing
/// its own 4 matrix columns, double-scaling the materialized `Row` to
/// `inv * 16` -- overrunning the element's real storage (`RowCount ==
/// 12`, `3 invocations * 4 columns`) for every `inv > 0`. Fixed by
/// `unscaleDynamicRowForValueTy`, which divides the combined `Row` back
/// down by the stored value's own `RowCount` before it reaches
/// `storeStageIOValue`.
TEST(CanonicalizeStageTest,
     DoesNotDoubleScaleDynamicRowForSelfIndexedMatrixArrayStore) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @in_te_data0 = external addrspace(8) global [3 x [4 x <3 x float>]], !spirv.Decorations !0

    define void @main(i32 %inv, [4 x <3 x float>] %v) #0 {
      %p = getelementptr inbounds [3 x [4 x <3 x float>]], ptr addrspace(8) @in_te_data0, i32 0, i32 %inv
      store [4 x <3 x float>] %v, ptr addrspace(8) %p
      ret void
    }
    attributes #0 = { "feme.shader.stage"="hull" }
    !0 = !{!1, !2}
    !1 = !{i32 35, i32 32}
    !2 = !{i32 15}
  )");
  // (Roadmap L345) `!2`'s `Patch` decoration (code 15) is essential here,
  // not incidental: without it, `addElements`' own `PerInvocationOutputArray`
  // peel (a *different*, unrelated code path -- see its own comment) fires
  // for this plain `Hull`/`AddrSpace == 8` global instead, sidestepping
  // `getDynamicRowIndexedAccess`/`collectDynamicRowTerms` entirely. Real
  // `in_te_data0`/`in_te_data1` globals are always genuinely `patch
  // out`-qualified (hence always `Patch`-decorated in real SPIR-V), so this
  // matches the actual bug's own shape precisely.
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  // This entry point has no barrier at all and writes only a
  // `Patch`-frequency output, so `classifyTessControlOutputs`'s own
  // auto-classification (roadmap H9c) treats its whole body as the
  // patch-constant phase, moving it into a separate `main.patchconstant`
  // function (leaving `main` itself an empty passthrough) -- query that
  // split function's own signature/body, not `main`'s.
  Function *F = M->getFunction("main.patchconstant");
  ASSERT_TRUE(F);
  Argument *IArg = F->getArg(0);

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);
  EXPECT_EQ(Sig->Elements[0].RowCount, 12u);
  EXPECT_EQ(Sig->Elements[0].ComponentCount, 3u);

  unsigned SeenStores = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    ++SeenStores;
    Value *Row = CI->getArgOperand(1);
    EXPECT_FALSE(isa<Constant>(Row));
    // For every real invocation index (0, 1, 2), the materialized `Row`
    // must stay within `RowCount` (12) -- `inv * 16` (the pre-fix bug)
    // would read `32` for `inv == 2`, well out of bounds.
    for (uint64_t Inv = 0; Inv != 3; ++Inv) {
      uint64_t RowVal = evalConstIntExpr(Row, IArg, Inv);
      EXPECT_LT(RowVal, Sig->Elements[0].RowCount)
          << "inv=" << Inv << " row-expr=" << *Row;
    }
  }
  // 4 matrix columns, each fully scalar-decomposed into its own 3
  // components (one `OutputStore` call per scalar).
  EXPECT_EQ(SeenStores, 12u);
}

/// (Roadmap L345) The real shape `dEQP-VK.tessellation.shader_input_
/// output.cross_invocation_per_patch_mat4x3`'s own TCS local `d` (`d =
/// mat4x3(...); in_te_data0[gl_InvocationID] = d; barrier(); ... = d +
/// in_te_data0[...]`) takes once optimized: a plain, matrix-typed SSA
/// value computed before the one group-sync barrier, read back again
/// after it, with no further array indexing of its own at the capture
/// site -- forcing `canonicalizeSPIRVHullStage`'s "capture the value
/// through a synthetic global" mechanism (`patchconst.capture.N`) to
/// thread it across the control-point/patch-constant split. Before this
/// fix, `addElements`' own `PerInvocationOutputArray` peel (meant for a
/// genuine per-control-point output array like `gl_out[].gl_Position`)
/// wrongly also fired for this synthetic capture global -- it is
/// `Hull`/`AddrSpace == 8`/un-`Patch`-decorated, exactly like a real
/// per-invocation array, purely by coincidence of its own matrix type
/// *structurally* looking like one -- peeling its outer (matrix-column)
/// array dimension away entirely and collapsing its `RowCount` from the
/// correct `4` down to `1`. That undersized `buildStageStorage`'s
/// allocation for it, and JIT-emitted stores for columns 1-3 overran the
/// allocated block (observed as glibc heap corruption for this exact CTS
/// case).
TEST(CanonicalizeStageTest,
     DoesNotPeelArrayDimensionFromACapturedMatrixValue) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @patch_out = external addrspace(8) global [4 x <3 x float>], !spirv.Decorations !0

    define void @main([4 x <3 x float>] %mat) #0 {
      %d = freeze [4 x <3 x float>] %mat
      call void @llvm.spv.group.memory.barrier.with.group.sync()
      store [4 x <3 x float>] %d, ptr addrspace(8) @patch_out
      ret void
    }
    declare void @llvm.spv.group.memory.barrier.with.group.sync()
    attributes #0 = { "feme.shader.stage"="hull" }
    !0 = !{!1, !2}
    !1 = !{i32 35, i32 0}
    !2 = !{i32 15}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));

  // The control-point phase (`main`) now carries the synthetic capture
  // global's own `Output` write -- its `RowCount`/`ComponentCount` must
  // match the captured value's real matrix shape (one row per column, 3
  // components per row), not the degenerate `RowCount == 1` the
  // `PerInvocationOutputArray` peel wrongly produced before this fix.
  Function *ControlPoint = M->getFunction("main");
  ASSERT_TRUE(ControlPoint);
  std::optional<EntrySignature> CPSig = dxil::getEntrySignature(*ControlPoint);
  ASSERT_TRUE(CPSig.has_value());
  ASSERT_EQ(CPSig->Elements.size(), 1u);
  EXPECT_EQ(CPSig->Elements[0].RowCount, 4u);
  EXPECT_EQ(CPSig->Elements[0].ComponentCount, 3u);

  // The patch-constant phase reads the same capture global back (its own
  // `Input` element) with the identical shape, plus the real `patch_out`
  // write.
  Function *PatchConstant = M->getFunction("main.patchconstant");
  ASSERT_TRUE(PatchConstant);
  std::optional<EntrySignature> PCSig =
      dxil::getEntrySignature(*PatchConstant);
  ASSERT_TRUE(PCSig.has_value());
  ASSERT_EQ(PCSig->Elements.size(), 2u);
  EXPECT_EQ(PCSig->Elements[0].Direction, SignatureDirection::Input);
  EXPECT_EQ(PCSig->Elements[0].RowCount, 4u);
  EXPECT_EQ(PCSig->Elements[0].ComponentCount, 3u);
}

/// (Roadmap L345) `SPIRVToLLVMPatterns.cpp` may substitute a matrix
/// column/array-of-vectors element's own type with a "tight vector
/// marker" struct (`getTightVectorMarkerInnerType`) whenever a tightly-
/// packed `array<M x Scalar>` is needed in place of the ordinarily-
/// aligned `vector<M x Scalar>` to reproduce its real declared offset.
/// Before this fix, a store/load of a *whole* marker-typed value (e.g. a
/// `mat4x3[4]` array's own per-row column, read/written in one piece
/// rather than component-by-component) fell through
/// `storeStageIOValue`/`loadStageIOValue`'s generic single-member-struct
/// peel into the plain `ArrayType` branch, decomposing the marker's own
/// inner `[3 x float]` one *row* at a time (`Row = Row * 3 + R`) instead
/// of one *component* at a time -- mismatching `getStageIORowShape`'s own
/// `ComponentCount == 3, RowCount == 4` split for this same element, and
/// addressing `Row` values well outside its real `RowCount`.
TEST(CanonicalizeStageTest,
     DecomposesTightVectorMarkerStoreByComponentNotByRow) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    %"feme.tight_vector.3xfloat" = type { [3 x float] }
    @mat_arr = external addrspace(8) global [4 x %"feme.tight_vector.3xfloat"], !spirv.Decorations !0

    define void @main(%"feme.tight_vector.3xfloat" %v) #0 {
      %p = getelementptr inbounds [4 x %"feme.tight_vector.3xfloat"], ptr addrspace(8) @mat_arr, i32 0, i32 2
      store %"feme.tight_vector.3xfloat" %v, ptr addrspace(8) %p
      ret void
    }
    attributes #0 = { "feme.shader.stage"="vertex" }
    !0 = !{!1}
    !1 = !{i32 35, i32 0}
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));
  Function *F = M->getFunction("main");

  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*F);
  ASSERT_TRUE(Sig.has_value());
  ASSERT_EQ(Sig->Elements.size(), 1u);
  EXPECT_EQ(Sig->Elements[0].RowCount, 4u);
  EXPECT_EQ(Sig->Elements[0].ComponentCount, 3u);

  unsigned SeenStores = 0;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    ++SeenStores;
    // Every one of the marker's 3 components lands at the *same* row
    // (2, the constant array index), each with its own distinct
    // `Component` (0, 1, 2) -- never `Row == 2 * 3 + Component` (6, 7, 8),
    // the pre-fix "one row per inner array element" misclassification.
    EXPECT_EQ(cast<ConstantInt>(CI->getArgOperand(1))->getZExtValue(), 2u);
  }
  EXPECT_EQ(SeenStores, 3u);

  DenseSet<uint64_t> SeenComponents;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    StageOpKind Kind;
    if (!CI || !isStageOpCall(*CI, &Kind) || Kind != StageOpKind::OutputStore)
      continue;
    SeenComponents.insert(cast<ConstantInt>(CI->getArgOperand(2))->getZExtValue());
  }
  EXPECT_EQ(SeenComponents.size(), 3u);
  for (uint64_t C = 0; C != 3; ++C)
    EXPECT_TRUE(SeenComponents.contains(C));
}

/// (Roadmap L484) `CanonicalizeStagePass::run` canonicalizes every
/// recognized-stage entry point in a module in turn, vertex before
/// fragment here. Once `@main`'s (vertex) own canonicalization rewrites
/// its real `load`/`store` on `@vert_in`/`@vert_out` into `feme.stage.*`
/// calls, both globals go `use_empty()` -- indistinguishable, from a
/// *live* re-query alone, from a genuinely never-touched varying
/// (`@frag_in` here, which `@main_1` truly never loads). Before this
/// row's own fix, `@main_1`'s (fragment) own "never-read/never-written
/// varying" fallback scanned every stage-IO global in the *module*, not
/// just its own, and so incorrectly adopted vertex's now-orphaned-by-
/// rewrite `@vert_in`/`@vert_out` as if they were fragment's own
/// never-touched varyings -- corrupting fragment's signature with two
/// spurious elements at `@vert_in`/`@vert_out`'s own `Location`s (7/5),
/// which `GraphicsPipeline.cpp`'s `validateStageInterfaces` then reported
/// as colliding/unmatched varyings (confirmed against the real
/// `dEQP-VK.spirv_assembly.instruction.graphics.module.same_module` CTS
/// case, whose single combined SPIR-V module names every stage's entry
/// point "main" -- `vktSpvAsmGraphicsShaderTestUtil.cpp`'s
/// `createCombinedModule`). A frozen, pre-rewrite `use_empty()` snapshot
/// (`OriginallyUnusedGlobals`) fixes this: `@vert_in`/`@vert_out` are
/// excluded from it (both have real uses at the very start, before any
/// rewrite), while `@frag_in` (genuinely dead from the start) is still
/// correctly included.
TEST(CanonicalizeStageTest,
    DoesNotLeakOrphanedSiblingEntryGlobalsIntoLaterEntrySignature) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @vert_in = external addrspace(7) constant <4 x float>, !spirv.Decorations !0
    @vert_out = external addrspace(8) global <4 x float>, !spirv.Decorations !1
    @frag_in = external addrspace(7) constant float, !spirv.Decorations !2
    @frag_out = external addrspace(8) global <4 x float>, !spirv.Decorations !3

    define void @main() #0 {
      %v = load <4 x float>, ptr addrspace(7) @vert_in
      store <4 x float> %v, ptr addrspace(8) @vert_out
      ret void
    }

    define void @main_1() #1 {
      %f = insertelement <4 x float> poison, float 1.0, i32 0
      store <4 x float> %f, ptr addrspace(8) @frag_out
      ret void
    }

    attributes #0 = { "feme.shader.stage"="vertex" }
    attributes #1 = { "feme.shader.stage"="fragment" }
    !0 = !{!4}
    !1 = !{!5}
    !2 = !{!6}
    !3 = !{!7}
    !4 = !{i32 30, i32 7} ; Location 7
    !5 = !{i32 30, i32 5} ; Location 5
    !6 = !{i32 30, i32 1} ; Location 1
    !7 = !{i32 30, i32 0} ; Location 0
  )");
  ASSERT_TRUE(M);
  EXPECT_TRUE(run(*M));

  Function *Fragment = M->getFunction("main_1");
  ASSERT_TRUE(Fragment);
  std::optional<EntrySignature> Sig = dxil::getEntrySignature(*Fragment);
  ASSERT_TRUE(Sig.has_value());

  // Exactly fragment's own two varyings (`@frag_in`@Loc1 and
  // `@frag_out`@Loc0) -- never vertex's own `@vert_in`@Loc7/`@vert_out`@
  // Loc5.
  ASSERT_EQ(Sig->Elements.size(), 2u);
  for (const SignatureElement &Elt : Sig->Elements) {
    ASSERT_TRUE(Elt.Location.has_value());
    EXPECT_NE(*Elt.Location, 7u);
    EXPECT_NE(*Elt.Location, 5u);
  }
  EXPECT_TRUE(llvm::any_of(Sig->Elements, [](const SignatureElement &Elt) {
    return Elt.Direction == SignatureDirection::Input &&
          Elt.Location == 1u;
  }));
  EXPECT_TRUE(llvm::any_of(Sig->Elements, [](const SignatureElement &Elt) {
    return Elt.Direction == SignatureDirection::Output &&
          Elt.Location == 0u;
  }));
}

} // namespace

