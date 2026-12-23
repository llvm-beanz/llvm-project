//===- CompiledStage.cpp - FeMe CPU target compiled-code object ---------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Target/CPU/CompiledStage.h"

#include "feme/Core/Context.h"
#include "feme/Core/Module.h"
#include "feme/Core/ShaderStage.h"
#include "feme/Core/Signature.h"
#include "feme/Optimizer/OptimizerPipeline.h"
#include "feme/Target/CPU/JITEngine.h"
#include "feme/Target/CPU/RuntimeCPU.h"
#include "feme/Target/CPU/WaveSize.h"
#include "feme/Transforms/CPU/BoundResourceNormalization.h"
#include "feme/Transforms/CPU/EntryWrapper.h"
#include "feme/Transforms/CPU/LinAlgLowering.h"
#include "feme/Transforms/CPU/Prepare.h"
#include "feme/Transforms/CPU/RayLowering.h"
#include "feme/Transforms/CPU/ReferenceEntryWrapper.h"
#include "feme/Transforms/CPU/ReferenceLowering.h"
#include "feme/Transforms/CPU/ResourceLowering.h"
#include "feme/Transforms/CPU/RootConstantLowering.h"
#include "feme/Transforms/CPU/SPIRVPushConstantLowering.h"
#include "feme/Transforms/CPU/SPIRVResourceLowering.h"
#include "feme/Transforms/CPU/SPIRVSubpassLowering.h"
#include "feme/Transforms/CPU/UnsupportedOps.h"
#include "feme/Transforms/DXIL/IntrinsicExpansion.h"
#include "feme/Transforms/DXIL/SignatureImport.h"

#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/ExecutionEngine/Orc/Debugging/ELFDebugObjectPlugin.h"
#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/ExecutionEngine/Orc/ObjectLinkingLayer.h"
#include "llvm/ExecutionEngine/Orc/RTDyldObjectLinkingLayer.h"
#include "llvm/ExecutionEngine/Orc/ThreadSafeModule.h"
#include "llvm/ExecutionEngine/RTDyldMemoryManager.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Linker/Linker.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/SmallVectorMemoryBuffer.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <array>
#include <cstdlib>

using namespace llvm;
using namespace feme;
using namespace feme::cpu;

namespace {

class ExecutorSymbolGenerator final : public orc::DefinitionGenerator {
  COFFSymbolLookup Lookup;

public:
  explicit ExecutorSymbolGenerator(COFFSymbolLookup Lookup)
      : Lookup(std::move(Lookup)) {}

  Error tryToGenerate(orc::LookupState &, orc::LookupKind, orc::JITDylib &JD,
                      orc::JITDylibLookupFlags,
                      const orc::SymbolLookupSet &Symbols) override {
    orc::SymbolMap Resolved;
    for (const auto &Symbol : Symbols) {
      auto Address = Lookup(*Symbol.first);
      if (!Address)
        return Address.takeError();
      if (*Address)
        Resolved[Symbol.first] = {orc::ExecutorAddr(*Address),
                                  JITSymbolFlags::Exported};
    }
    if (Resolved.empty())
      return Error::success();
    return JD.define(orc::absoluteSymbols(std::move(Resolved)));
  }
};

Expected<std::unique_ptr<llvm::Module>> cloneIntoContext(llvm::Module &M,
                                                         LLVMContext &NewCtx) {
  SmallVector<char, 0> Buffer;
  raw_svector_ostream OS(Buffer);
  WriteBitcodeToFile(M, OS);
  auto MemBuf =
      std::make_unique<SmallVectorMemoryBuffer>(std::move(Buffer), "clone");
  return parseBitcodeFile(MemBuf->getMemBufferRef(), NewCtx);
}

/// (Roadmap H97) Whether the JIT's ELF debug-object plugin (the GDB
/// JIT-registration interface, `RequireDebugSections=false` -- this
/// compiler does not carry DWARF line info through its own CPU pipeline,
/// so this only ever exposes raw function symbols, not source lines) is
/// requested for the JIT engine's own `ObjectLinkingLayer`. Opt-in and
/// off by default (checked once, since a real driver run compiles many
/// wave functions and this plugin's own per-object bookkeeping is not
/// free) because every crash this project has ever hit inside JIT'd
/// code (roadmap H97-H101's own "bare `SIGSEGV`, no diagnostic" bucket)
/// left `gdb` unable to resolve the crashing frame to any symbol at
/// all -- the JIT never registered its own generated code with the
/// debugger. Enable with `FEME_CPU_JIT_DEBUG_SUPPORT=1` for any crash
/// triage session that needs a real backtrace out of `gdb` instead of
/// `?? ()`.
bool wantsJITDebugSupport() {
  const char *Env = std::getenv("FEME_CPU_JIT_DEBUG_SUPPORT");
  return Env && StringRef(Env) != "0";
}

constexpr unsigned DefaultHostVectorBits = 128;

std::optional<ShaderWaveSizeRequirement>
getShaderWaveSizeRequirement(const llvm::Module &M) {
  for (const Function &F : M)
    if (F.hasFnAttribute("hlsl.wavesize"))
      if (std::optional<ShaderWaveSizeRequirement> Req =
              parseShaderWaveSizeAttr(
                  F.getFnAttribute("hlsl.wavesize").getValueAsString()))
        return Req;
  return std::nullopt;
}

Expected<Function *> selectEntryPoint(llvm::Module &M, StringRef EntryPoint,
                                      ShaderStage Stage) {
  auto isStage = [Stage](const Function &F) {
    return feme::getShaderStage(F) == Stage;
  };

  if (!EntryPoint.empty()) {
    Function *F = feme::findFunctionByEntryPointName(M, EntryPoint, Stage);
    // `EntryPoint` is matched against each function's own entry
    // point name (see `feme::getEntryPointName`'s comment), not
    // necessarily its bare LLVM symbol, since the two may differ.
    if (!F || !isStage(*F))
      return createStringError(
          inconvertibleErrorCode(), "no %s entry point named '%s'",
          getShaderStageName(Stage).str().c_str(), EntryPoint.str().c_str());
    return F;
  }

  Function *Found = nullptr;
  for (Function &F : M) {
    if (!isStage(F))
      continue;
    if (Found)
      return createStringError(
          inconvertibleErrorCode(),
          "module has more than one %s entry point; select one",
          getShaderStageName(Stage).str().c_str());
    Found = &F;
  }
  if (!Found)
    return createStringError(inconvertibleErrorCode(),
                             "module has no %s entry point",
                             getShaderStageName(Stage).str().c_str());
  return Found;
}

// Greedy register allocation is superlinear in function size, so a huge
// (e.g. validation-instrumented) shader can take minutes to compile. Past
// this many IR instructions, codegen uses the fast register allocator.
constexpr size_t LargeFunctionCodeGenThreshold = 20000;

llvm::OptimizationLevel toOptimizationLevel(CodeGenOptLevel Level) {
  switch (Level) {
  case CodeGenOptLevel::None:
    return llvm::OptimizationLevel::O0;
  case CodeGenOptLevel::Less:
    return llvm::OptimizationLevel::O1;
  case CodeGenOptLevel::Default:
    return llvm::OptimizationLevel::O2;
  case CodeGenOptLevel::Aggressive:
    return llvm::OptimizationLevel::O3;
  }
  llvm_unreachable("unknown CodeGenOptLevel");
}

Expected<std::unique_ptr<CompiledStage>> createStage(
    Context &Ctx, feme::Module M, ShaderStage Stage, StringRef EntryPoint,
    unsigned RequestedWaveSize, CodeGenOptLevel OptLevel, bool Reference,
    bool UseRootSignatureForConstants, bool PromoteInferredRootConstants,
    COFFMemoryManagerFactory CreateMemoryManager, bool EmitUnwindTables,
    COFFObjectLoadedCallback NotifyLoaded, COFFSymbolLookup LookupSymbol) {
  if ((NotifyLoaded || EmitUnwindTables || LookupSymbol) &&
      !CreateMemoryManager)
    return createStringError(inconvertibleErrorCode(),
                             "COFF linking hooks require a memory manager");
  static llvm::once_flag InitFlag;
  llvm::call_once(InitFlag, [] {
    InitializeNativeTarget();
    InitializeNativeTargetAsmPrinter();
  });

  if (M.getKind() != feme::Module::Kind::LLVMIR)
    return createStringError(
        inconvertibleErrorCode(),
        "CompiledStage::create expects an already-translated llvm::Module");

  orc::ThreadSafeContext TSCtx(std::make_unique<LLVMContext>());
  Expected<std::unique_ptr<llvm::Module>> Cloned =
      TSCtx.withContextDo([&](LLVMContext *NewCtx) {
        return cloneIntoContext(M.getLLVMModule(), *NewCtx);
      });
  if (!Cloned)
    return Cloned.takeError();

  llvm::Module &Mod = **Cloned;
  auto *GuardFlag = Mod.getModuleFlag("feme.cpu.cooperative_execution");
  auto *GuardEnabled = mdconst::dyn_extract_or_null<ConstantInt>(GuardFlag);
  if (GuardFlag &&
      (!GuardEnabled || GuardEnabled->getValue().getActiveBits() > 1))
    return createStringError(inconvertibleErrorCode(),
                             "invalid cooperative-execution module flag");
  bool Cooperative = GuardEnabled && !GuardEnabled->isZero();
  if (Cooperative && (Reference || Stage != ShaderStage::Compute))
    return createStringError(
        inconvertibleErrorCode(),
        "cooperative execution requires a non-reference compute stage");
  auto *BindingFlag = Mod.getModuleFlag("feme.cpu.unbounded_bindings");
  auto *BindingsEnabled =
      mdconst::dyn_extract_or_null<ConstantInt>(BindingFlag);
  if (BindingFlag &&
      (!BindingsEnabled || BindingsEnabled->getValue().getActiveBits() > 1))
    return createStringError(inconvertibleErrorCode(),
                             "invalid runtime-binding module flag");
  bool RuntimeBindings = BindingsEnabled && !BindingsEnabled->isZero();
  // Compute reads the range table from FemeDispatchArgs and the graphics
  // stages from FemeShaderResources; mesh and task stages have neither.
  bool RuntimeBindingStage =
      Stage == ShaderStage::Compute || Stage == ShaderStage::Vertex ||
      Stage == ShaderStage::Hull || Stage == ShaderStage::Domain ||
      Stage == ShaderStage::Geometry || Stage == ShaderStage::Fragment;
  if (RuntimeBindings && (Reference || !RuntimeBindingStage))
    return createStringError(
        inconvertibleErrorCode(),
        "runtime bindings require a non-reference compute or graphics stage");
  Expected<Function *> Entry = selectEntryPoint(Mod, EntryPoint, Stage);
  if (!Entry)
    return Entry.takeError();
  std::string EntryName = (*Entry)->getName().str();

  // `Mod`'s `DataLayout` here is still the SPIR-V-translation-time one (the
  // non-`Reference` path below needs it left untouched for
  // `CanonicalizeStagePass`, run inside `runPipeline`, roadmap H82) -- not
  // the real host ABI layout `computeGroupSharedLayout`'s
  // `getPreferredAlign`/`getTypeAllocSize` must agree with, since the same
  // `groupshared` globals get their real, host-`DataLayout`-based layout
  // recomputed again downstream (`SIMDizePass`/`EntryWrapperPass`, both
  // after `runPipeline`'s own host-`DataLayout` substitution). A mismatch
  // here would size/align this stage's host-side scratch allocation
  // (`Artifact.GroupSharedSize`/`GroupSharedAlign`, used before the JIT'd
  // function ever runs) against the wrong layout. Substitute the real host
  // layout just for this one query, then restore the original immediately,
  // so nothing downstream of this call is affected.
  DataLayout OriginalDL = Mod.getDataLayout();
  if (Expected<DataLayout> HostDL = getHostDataLayout())
    Mod.setDataLayout(*HostDL);
  else
    consumeError(HostDL.takeError());
  GroupSharedRequirements GroupSharedReqs = getGroupSharedRequirements(Mod);
  Mod.setDataLayout(OriginalDL);
  uint32_t SideEffectFlags = computeSideEffectFlags(**Entry);
  // (Roadmap H4g) An entry point with no `!feme.signature` metadata at all
  // (e.g. a genuine SPIR-V entry with no stage-IO varyings of its own,
  // `dEQP-VK.tessellation.winding.*`'s own empty `void main (void) {}`
  // vertex shader, or `splitTessellationControlEntry`'s synthesized
  // trivial control-point phase for an `OutputVertices == 1` no-barrier
  // tessellation-control entry) is treated identically to one carrying an
  // explicitly empty `EntrySignature`, matching
  // `CanonicalizeStagePass::run`'s own "an absent signature is treated as
  // an empty one" rewriting convention -- so `getStageSignature`
  // (GraphicsPipeline.cpp) always finds *some* serialized reflection to
  // parse, rather than erroring out with "compiled stage carries no
  // signature reflection" for a stage that legitimately declares zero
  // elements.
  EntrySignature Sig =
      feme::dxil::getEntrySignature(**Entry).value_or(EntrySignature{});
  std::vector<uint8_t> Signature = serializeSignature(Sig);

  // Read before running the pipeline, not after: `hlsl.numthreads` is a
  // stable function attribute set at SPIR-V-translation time, entirely
  // unaffected by anything the pipeline itself does downstream, exactly
  // like `SideEffectFlags`/`Signature` above -- unlike those, this used to
  // be (incorrectly) read from a post-pipeline `Mod.getFunction(EntryName)`
  // lookup instead, which silently assumed a function literally named
  // `EntryName` (e.g. "main") always survives the pipeline. That
  // assumption only holds for `feme::cpu::EntryWrapperPass`'s no-barrier
  // and straight-line-barrier paths (which happen to reuse the original
  // `Function`'s identity for their own final region); its loop-shape and
  // branch-shape paths (`buildWrapperForLoop`/`buildWrapperForBranch`)
  // unconditionally erase the original function once wrapped, since none
  // of their own outlined regions are obligated to keep its name. Reading
  // this here instead avoids that dependency entirely.
  std::array<uint32_t, 3> GroupSize = getDeclaredGroupSize(**Entry);
  if (Reference && UseRootSignatureForConstants)
    if (Error E = selectRootSignatureConstants(**Entry, Stage))
      return std::move(E);

  // A ray-tracing stage is always one scalar invocation per call, and has
  // no separate reference form: `runPipeline` compiles it the same way.
  bool IsRayStage = isRayTracingStage(Stage);
  unsigned WaveSize = 1;
  if (!Reference && !IsRayStage) {
    Expected<unsigned> ResolvedWaveSize = resolveWaveSize(
        RequestedWaveSize ? std::optional<unsigned>(RequestedWaveSize)
                          : std::nullopt,
        getShaderWaveSizeRequirement(Mod), DefaultHostVectorBits);
    if (!ResolvedWaveSize)
      return ResolvedWaveSize.takeError();
    WaveSize = *ResolvedWaveSize;
    (*Entry)->addFnAttr("feme.cpu.wavesize", std::to_string(WaveSize));
  }

  std::string WrapperName;
  if (Reference && !IsRayStage) {
    PassBuilder PB(Mod.getContext());
    LoopAnalysisManager LAM;
    FunctionAnalysisManager FAM;
    CGSCCAnalysisManager CGAM;
    ModuleAnalysisManager MAM;
    PB.registerModuleAnalyses(MAM);
    PB.registerCGSCCAnalyses(CGAM);
    PB.registerFunctionAnalyses(FAM);
    PB.registerLoopAnalyses(LAM);
    PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);

    ModulePassManager Normalize;
    Normalize.addPass(PreparePass(EntryPoint, Stage));
    Normalize.addPass(dxil::IntrinsicExpansionPass());
    Normalize.addPass(
        BoundResourceNormalizationPass(PromoteInferredRootConstants));
    // (Roadmap L319) `BoundResourceNormalizationPass` above only matches
    // `llvm.dx.resource.handlefrombinding` (DXIL): a SPIR-V-sourced
    // module's own `llvm.spv.resource.handlefrombinding` calls survive it
    // completely untouched. `runPipeline`'s non-`Reference` pipeline
    // (Pipeline.cpp) normalizes those through this same quartet of passes,
    // in this same order, before its own `checkSupportedRaisedOps` call;
    // this `Reference` path had never run any of them, so every
    // SPIR-V-sourced shader that binds a sampled image/sampler/root
    // constant/push constant/subpass input failed `checkSupportedRaisedOps`
    // below with a "cannot normalize" diagnostic in `--reference` mode
    // specifically, even though the identical module ran correctly through
    // the normal (non-`Reference`) JIT path.
    Normalize.addPass(RootConstantLoweringPass());
    Normalize.addPass(SPIRVResourceLoweringPass());
    Normalize.addPass(SPIRVPushConstantLoweringPass());
    Normalize.addPass(SPIRVSubpassLoweringPass());
    Normalize.run(Mod, MAM);

    if (Error E = checkSupportedRaisedOps(Mod))
      return std::move(E);

    ModulePassManager MPM;
    MPM.addPass(ResourceLoweringPass());
    MPM.addPass(RayLoweringPass());
    MPM.addPass(LinAlgLoweringPass(1, /*DirectCalls=*/true));
    MPM.addPass(ReferenceLoweringPass());
    MPM.addPass(ReferenceEntryWrapperPass());
    MPM.run(Mod, MAM);

    WrapperName = getEntrySymbolName(EntryName);
    if (!Mod.getFunction(WrapperName))
      return createStringError(
          inconvertibleErrorCode(),
          "feme-cpu-wrap-reference-entry did not produce '%s'",
          WrapperName.c_str());

    // Loaded lazily (roadmap H99, mirroring `feme::cpu::runPipeline`'s own
    // identical fix in Pipeline.cpp): only the runtime helpers this
    // reference-entry path actually calls get their function bodies
    // parsed, not the whole ~2.9MB `libFeMeRuntimeCPU` bitcode.
    Expected<std::unique_ptr<llvm::Module>> RuntimeMod =
        getLazyBitcodeModule(getRuntimeCPUBitcode(), Mod.getContext());
    if (!RuntimeMod)
      return RuntimeMod.takeError();
    feme::cpu::detail::stripAsmLabelManglingEscape(**RuntimeMod);
    feme::cpu::detail::alignRuntimeModuleTriple(**RuntimeMod, Mod);
    Linker L(Mod);
    if (L.linkInModule(std::move(*RuntimeMod), Linker::Flags::LinkOnlyNeeded))
      return createStringError(inconvertibleErrorCode(),
                               "failed to link libFeMeRuntimeCPU");
  } else {
    StageCompileOptions PipeOpts;
    PipeOpts.Stage = Stage;
    PipeOpts.EntryPoint = EntryPoint;
    PipeOpts.WaveSize = WaveSize;
    PipeOpts.OptLevel = OptLevel;
    PipeOpts.UseRootSignatureForConstants = UseRootSignatureForConstants;
    PipeOpts.PromoteInferredRootConstants = PromoteInferredRootConstants;
    Expected<PipelineResult> Result = runPipeline(Mod, PipeOpts);
    if (!Result)
      return Result.takeError();
    WrapperName = std::move(Result->WrapperName);
  }

  // Verify the actual JIT target (`WrapperName`, looked up below) exists,
  // not `EntryName` -- see the `GroupSize` comment above: a function
  // literally named `EntryName` is not guaranteed to survive a successful
  // wrap at all (`feme::cpu::EntryWrapperPass`'s loop-shape and
  // branch-shape paths always consume/erase it), so checking for it here
  // would reject some legitimately-wrapped modules. `runPipeline`/the
  // `Reference` path above already return an `Error` for every diagnosed
  // failure mode; this is a defensive check for the (not otherwise
  // expected) case where neither path errored but also didn't produce the
  // wrapper it claims to have.
  if (!Mod.getFunction(WrapperName))
    return createStringError(
        inconvertibleErrorCode(),
        "feme-cpu pipeline did not produce wrapper '%s' for entry point '%s'",
        WrapperName.c_str(), EntryName.c_str());
  addEntryWrapperGroupScratch(Mod, GroupSharedReqs);

  std::optional<ResourceInfo> Info = ResourceInfo::fromModule(Mod, EntryName);
  ResourceInfo ResolvedInfo = Info.value_or([&] {
    ResourceInfo Default;
    Default.EntryName = EntryName;
    return Default;
  }());

  auto JTMB = orc::JITTargetMachineBuilder::detectHost();
  if (!JTMB)
    return JTMB.takeError();
  if (CreateMemoryManager && !JTMB->getTargetTriple().isOSBinFormatCOFF())
    return createStringError(inconvertibleErrorCode(),
                             "COFF memory manager requires a COFF target");
  // Runtime libcall selection uses the module triple even when the JIT's
  // target machine is native. Do not retain the imported shader triple.
  Mod.setTargetTriple(JTMB->getTargetTriple());

  // Debug aid: with `FEME_DUMP_IR_PREOPT`/`FEME_DUMP_IR_POSTOPT` set in the
  // environment, print the module immediately before/after
  // `feme::OptimizerPipeline` runs -- the module here already has
  // `libFeMeRuntimeCPU`'s own runtime-helper definitions linked in (see
  // `runPipeline`'s own `Linker::linkInModule` call, `Pipeline.cpp`), so
  // this is the first point any of `FEME_DUMP_IR*`'s earlier snapshots
  // (all of which predate that link) can show whether a runtime helper
  // actually got inlined the way its own `alwaysinline` attribute
  // requests, and what the fully-optimized, about-to-be-JIT-compiled
  // form of a call into one looks like.
  if (::getenv("FEME_DUMP_IR_PREOPT"))
    Mod.print(errs(), nullptr);
  OptimizerPipeline().run(Mod, OptimizerOptions{toOptimizationLevel(OptLevel)});
  if (EmitUnwindTables)
    for (Function &F : Mod)
      if (!F.isDeclaration()) {
        F.setUWTableKind(UWTableKind::Async);
        // Win64 emits no function table entry for a frameless leaf, so a
        // trivial entry point (e.g. a hull phase that only copies its
        // inputs) gets a frame to stay discoverable by the unwinder.
        if (F.hasExternalLinkage())
          F.addFnAttr("frame-pointer", "all");
      }
  if (::getenv("FEME_DUMP_IR_POSTOPT"))
    Mod.print(errs(), nullptr);
  if (verifyModule(Mod, &errs()))
    return createStringError(inconvertibleErrorCode(),
                             "JIT module failed verification");

  size_t LargestFunction = 0;
  for (Function &F : Mod)
    LargestFunction =
        std::max<size_t>(LargestFunction, F.getInstructionCount());
  if (LargestFunction > LargeFunctionCodeGenThreshold)
    JTMB->setCodeGenOptLevel(CodeGenOptLevel::None);

  orc::LLJITBuilder Builder;
  Builder.setJITTargetMachineBuilder(std::move(*JTMB));
  if (LookupSymbol)
    Builder.setProcessSymbolsJITDylibSetup(
        [LookupSymbol = std::move(LookupSymbol)](
            orc::LLJIT &J) -> Expected<orc::JITDylibSP> {
          auto &JD =
              J.getExecutionSession().createBareJITDylib("<Executor Symbols>");
          JD.addGenerator(
              std::make_unique<ExecutorSymbolGenerator>(LookupSymbol));
          return &JD;
        });
  if (CreateMemoryManager) {
    Builder.setObjectLinkingLayerCreator(
        [CreateMemoryManager = std::move(CreateMemoryManager),
         NotifyLoaded = std::move(NotifyLoaded)](
            orc::ExecutionSession &ES, jitlink::JITLinkMemoryManager &)
            -> Expected<std::unique_ptr<orc::ObjectLayer>> {
          auto Layer = std::make_unique<orc::RTDyldObjectLinkingLayer>(
              ES, [CreateMemoryManager](const MemoryBuffer &Object) {
                return CreateMemoryManager(Object);
              });
          Layer->setOverrideObjectFlagsWithResponsibilityFlags(true);
          Layer->setAutoClaimResponsibilityForObjectSymbols(true);
          if (NotifyLoaded)
            Layer->setNotifyLoaded(
                [NotifyLoaded = std::move(NotifyLoaded)](
                    orc::MaterializationResponsibility &,
                    const object::ObjectFile &Object,
                    const RuntimeDyld::LoadedObjectInfo &Info) {
                  NotifyLoaded(Object, Info);
                });
          return std::unique_ptr<orc::ObjectLayer>(std::move(Layer));
        });
  }
  auto JITOrErr = Builder.create();
  if (!JITOrErr)
    return JITOrErr.takeError();
  auto JIT = std::move(*JITOrErr);
  if (wantsJITDebugSupport()) {
    if (auto *ObjLinkingLayer =
            dyn_cast<orc::ObjectLinkingLayer>(&JIT->getObjLinkingLayer())) {
      Error DebugSupportErr = Error::success();
      auto Plugin = std::make_unique<orc::ELFDebugObjectPlugin>(
          JIT->getExecutionSession(), /*RequireDebugSections=*/false,
          DebugSupportErr);
      if (DebugSupportErr)
        return std::move(DebugSupportErr);
      ObjLinkingLayer->addPlugin(std::move(Plugin));
    }
  }
  orc::ThreadSafeModule TSM(std::move(*Cloned), TSCtx);
  if (Error E = JIT->addIRModule(std::move(TSM)))
    return std::move(E);

  Expected<orc::ExecutorAddr> EntryAddr = JIT->lookup(WrapperName);
  if (!EntryAddr)
    return EntryAddr.takeError();

  return std::unique_ptr<CompiledStage>(
      new CompiledStage(std::move(JIT), EntryAddr->toPtr<void *>(), Stage,
                        std::move(ResolvedInfo), WaveSize, GroupSize,
                        GroupSharedReqs, SideEffectFlags, std::move(Signature),
                        Cooperative, RuntimeBindings, Reference));
}

} // namespace

namespace feme::cpu::detail {

void stripAsmLabelManglingEscape(llvm::Module &M) {
  for (GlobalValue &GV : M.global_values()) {
    StringRef Name = GV.getName();
    if (Name.starts_with('\1'))
      GV.setName(Name.drop_front());
  }
}

void alignRuntimeModuleTriple(llvm::Module &RuntimeMod, const llvm::Module &M) {
  RuntimeMod.setTargetTriple(M.getTargetTriple());
}

} // namespace feme::cpu::detail

CompiledStage::CompiledStage(
    std::unique_ptr<orc::LLJIT> JIT, void *EntryFn, ShaderStage Stage,
    ResourceInfo Info, unsigned WaveSize, std::array<uint32_t, 3> GroupSize,
    GroupSharedRequirements GroupSharedReqs, uint32_t SideEffectFlags,
    std::vector<uint8_t> Signature, bool SupportsExecutionGuard,
    bool SupportsRuntimeBindings, bool Reference)
    : ExecutableStage({nullptr, nullptr}, EntryFn, Stage, {}, WaveSize,
                      GroupSize, GroupSharedReqs, SideEffectFlags, {},
                      SupportsExecutionGuard, SupportsRuntimeBindings),
      JIT(std::move(JIT)), Info(std::move(Info)),
      Signature(std::move(Signature)) {
  setReflection(this->Info, this->Signature);
  if (Reference)
    ReferenceInvocationMutex = std::make_unique<std::mutex>();
}

CompiledStage::~CompiledStage() = default;
CompiledStage::CompiledStage(CompiledStage &&Other) noexcept
    : ExecutableStage(std::move(Other)), JIT(std::move(Other.JIT)),
      Info(std::move(Other.Info)), Signature(std::move(Other.Signature)) {
  setReflection(Info, Signature);
}

CompiledStage &CompiledStage::operator=(CompiledStage &&Other) noexcept {
  if (this != &Other) {
    JIT = std::move(Other.JIT);
    Info = std::move(Other.Info);
    Signature = std::move(Other.Signature);
    ExecutableStage::operator=(std::move(Other));
    setReflection(Info, Signature);
  }
  return *this;
}

Expected<std::unique_ptr<CompiledStage>>
CompiledStage::create(Context &Ctx, feme::Module M, const JITOptions &Opts,
                      COFFMemoryManagerFactory CreateMemoryManager) {
  if (Opts.Reference)
    return createStage(Ctx, std::move(M), ShaderStage::Compute, Opts.EntryPoint,
                       /*RequestedWaveSize=*/0, Opts.OptLevel,
                       /*Reference=*/true, Opts.UseRootSignatureForConstants,
                       /*PromoteInferredRootConstants=*/true,
                       std::move(CreateMemoryManager), false, {}, {});

  return createStage(Ctx, std::move(M), ShaderStage::Compute, Opts.EntryPoint,
                     Opts.WaveSize, Opts.OptLevel, /*Reference=*/false,
                     Opts.UseRootSignatureForConstants,
                     /*PromoteInferredRootConstants=*/true,
                     std::move(CreateMemoryManager), false, {}, {});
}

Expected<std::unique_ptr<CompiledStage>> CompiledStage::create(
    Context &Ctx, feme::Module M, const StageCompileOptions &Opts,
    COFFMemoryManagerFactory CreateMemoryManager, bool EmitUnwindTables,
    COFFObjectLoadedCallback NotifyLoaded, COFFSymbolLookup LookupSymbol) {
  return createStage(
      Ctx, std::move(M), Opts.Stage, Opts.EntryPoint, Opts.WaveSize,
      Opts.OptLevel, /*Reference=*/false, Opts.UseRootSignatureForConstants,
      Opts.PromoteInferredRootConstants, std::move(CreateMemoryManager),
      EmitUnwindTables, std::move(NotifyLoaded), std::move(LookupSymbol));
}
