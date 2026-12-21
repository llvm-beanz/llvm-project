//===- CanonicalizeStage.cpp - Canonicalize vertex/fragment stage IR ----===//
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
#include "feme/Graphics/Patch.h"
#include "feme/Transforms/DXIL/SignatureImport.h"
#include "feme/Transforms/Graphics/StageIOGlobal.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/PostDominators.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/CycleInfo.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GetElementPtrTypeIterator.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/IntrinsicsDirectX.h"
#include "llvm/IR/IntrinsicsSPIRV.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/ReplaceConstant.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include "llvm/Transforms/Utils/Local.h"
#include "llvm/Transforms/Utils/PromoteMemToReg.h"

using namespace llvm;
using namespace feme;
using namespace feme::graphics;

namespace {

/// `feme::dxil::convertEntrySignature` numbers each of DXIL's input, output
/// and patch-constant lists from 0 upward, in the same order the source
/// list's rows appear (see SignatureImport.cpp's `convertSignature`), so
/// the Nth `Sig.Elements` entry (0-based) with direction \p Dir is exactly
/// what DXIL's own per-list signature ID N names. This reconstructs that
/// per-direction-index -> combined `ElementID` table so a `loadInput`/
/// `storeOutput` call's signature-ID operand (DXIL's own per-list ID, not
/// feme's combined one) can be resolved back through it.
SmallVector<uint32_t> collectElementIDsByDirection(const EntrySignature &Sig,
                                                   SignatureDirection Dir) {
  SmallVector<uint32_t> IDs;
  for (const SignatureElement &Elt : Sig.Elements)
    if (Elt.Direction == Dir)
      IDs.push_back(Elt.ElementID);
  return IDs;
}

std::optional<uint32_t> resolveElementID(ArrayRef<uint32_t> IDsByDirection,
                                         uint64_t DXILID) {
  if (DXILID >= IDsByDirection.size())
    return std::nullopt;
  return IDsByDirection[DXILID];
}

/// DXIL's column operand is relative to its element's start column, while a
/// `feme.stage.*` component operand is absolute within the register (the
/// range ValidateStage.cpp's `validateComponent` checks), so this adds
/// \p ElementID's `FirstComponent` to \p Col.
Value *absoluteColumn(IRBuilderBase &B, Value *Col, const EntrySignature &Sig,
                      uint32_t ElementID) {
  for (const SignatureElement &Elt : Sig.Elements)
    if (Elt.ElementID == ElementID)
      return Elt.FirstComponent
                 ? B.CreateAdd(Col, B.getInt32(Elt.FirstComponent))
                 : Col;
  return Col;
}

std::optional<uint64_t> getConstInt(const Value *V) {
  if (const auto *CI = dyn_cast<ConstantInt>(V))
    return CI->getZExtValue();
  return std::nullopt;
}

/// Calls \p Raise on every `CallInst` that calls a `dx.op.*` function whose
/// opcode operand (its first argument) is \p Opcode, snapshotting each
/// function's user list first so \p Raise may erase/replace calls freely.
bool forEachDXOpCall(Function &F, unsigned Opcode,
                     function_ref<bool(CallInst &)> Raise) {
  bool Changed = false;
  Module &M = *F.getParent();
  for (Function &Callee : llvm::make_early_inc_range(M.functions())) {
    if (!Callee.isDeclaration() || !Callee.getName().starts_with("dx.op."))
      continue;
    for (User *U : llvm::make_early_inc_range(Callee.users())) {
      auto *CI = dyn_cast<CallInst>(U);
      if (!CI || CI->getFunction() != &F || CI->getCalledFunction() != &Callee)
        continue;
      if (CI->arg_size() == 0 || getConstInt(CI->getArgOperand(0)) != Opcode)
        continue;
      Changed |= Raise(*CI);
    }
  }
  return Changed;
}

/// Calls \p Raise on every `CallInst` in \p F calling the LLVM intrinsic
/// \p ID (already raised out of DXIL's `dx.op.*`/SPIR-V's `llvm.spv.*`
/// calling convention, by `feme::dxil::OpRaisingPass` or MLIR's SPIR-V ->
/// LLVM conversion respectively).
bool forEachIntrinsicCall(Function &F, Intrinsic::ID ID,
                          function_ref<bool(CallInst &)> Raise) {
  bool Changed = false;
  Module &M = *F.getParent();
  for (Function &Callee : llvm::make_early_inc_range(M.functions())) {
    if (Callee.getIntrinsicID() != ID)
      continue;
    for (User *U : llvm::make_early_inc_range(Callee.users())) {
      auto *CI = dyn_cast<CallInst>(U);
      if (!CI || CI->getFunction() != &F)
        continue;
      Changed |= Raise(*CI);
    }
  }
  return Changed;
}

/// Casts \p V to `i32` if it is not already, for the `i8` column operand
/// `dx.op.loadInput`/`storeOutput`/the pull-model interpolation family use,
/// so every `feme.stage.*` builder can uniformly take `i32` row/component
/// operands (see StageOps.h).
Value *toI32(IRBuilderBase &B, Value *V) {
  if (V->getType()->isIntegerTy(32))
    return V;
  return B.CreateZExt(V, B.getInt32Ty());
}

/// Renames DXIL's raised `llvm.dx.dd{x,y}.{fine,coarse}` into the
/// `feme.stage.derivative.*` family. Separate from `canonicalizeDXILStage`
/// because Shader Model 6.6 compute shaders use derivatives too.
bool canonicalizeDXILDerivatives(Function &F) {
  static const std::pair<Intrinsic::ID, StageOpKind> DerivativeMappings[] = {
      {Intrinsic::dx_ddx_fine, StageOpKind::DerivativeXFine},
      {Intrinsic::dx_ddy_fine, StageOpKind::DerivativeYFine},
      {Intrinsic::dx_ddx_coarse, StageOpKind::DerivativeXCoarse},
      {Intrinsic::dx_ddy_coarse, StageOpKind::DerivativeYCoarse},
  };
  bool Changed = false;
  for (const auto &Mapping : DerivativeMappings) {
    Intrinsic::ID ID = Mapping.first;
    StageOpKind Kind = Mapping.second;
    Changed |= forEachIntrinsicCall(F, ID, [&](CallInst &CI) {
      IRBuilder<> B(&CI);
      CallInst *New = createStageDerivative(B, Kind, CI.getArgOperand(0));
      CI.replaceAllUsesWith(New);
      CI.eraseFromParent();
      return true;
    });
  }
  return Changed;
}

/// Renames DXIL's raised `llvm.dx.quad.read.across.*` into
/// `feme.stage.quad.read`. Like the derivatives, Shader Model 6.6 compute
/// shaders read across quads too.
bool canonicalizeDXILQuadReads(Function &F) {
  static const std::pair<Intrinsic::ID, uint8_t> QuadReadMappings[] = {
      {Intrinsic::dx_quad_read_across_x, 0},
      {Intrinsic::dx_quad_read_across_y, 1},
      {Intrinsic::dx_quad_read_across_diagonal, 2},
  };
  bool Changed = false;
  for (const auto &Mapping : QuadReadMappings) {
    Intrinsic::ID ID = Mapping.first;
    uint8_t Direction = Mapping.second;
    Changed |= forEachIntrinsicCall(F, ID, [&](CallInst &CI) {
      IRBuilder<> B(&CI);
      CallInst *New = createStageQuadRead(B, CI.getArgOperand(0), Direction);
      CI.replaceAllUsesWith(New);
      CI.eraseFromParent();
      return true;
    });
  }
  return Changed;
}

/// Rewrites \p F's `dx.op.loadInput`/`storeOutput` calls (opcodes 4 and 5;
/// unraised by `feme::dxil::OpRaisingPass`, since they need signature
/// context that pass does not have) into `feme.stage.input.load`/
/// `output.store`, and its already-raised `llvm.dx.discard`/derivative/
/// quad-read intrinsic calls into their `feme.stage.*` peers. Also raises
/// `IsHelperLane` (221) and the pull-model interpolation family
/// (`EvalCentroid`/`EvalSampleIndex`/`EvalSnapped`, opcodes 89/88/87)
/// directly, since neither has an LLVM intrinsic form to raise through
/// first.
bool canonicalizeDXILStage(Function &F, const EntrySignature &Sig,
                           ShaderStage Stage) {
  bool Changed = false;
  // A hull shader's patch-constant function reads the input patch through
  // LoadInput and the completed output patch through LoadOutputControlPoint,
  // and writes the patch-constant rows through StorePatchConstant; its
  // signature lists the input-patch inputs (FromInputPatch), then the
  // output-patch inputs, then the patch outputs, each in DXIL row order.
  bool PatchConstantPhase =
      Stage == ShaderStage::Hull &&
      llvm::any_of(Sig.Elements, [](const SignatureElement &E) {
        return E.Direction == SignatureDirection::PatchOutput;
      });
  SmallVector<uint32_t> InputIDs, OutputPatchIDs;
  for (const SignatureElement &E : Sig.Elements)
    if (E.Direction == SignatureDirection::Input)
      (!PatchConstantPhase || E.FromInputPatch ? InputIDs : OutputPatchIDs)
          .push_back(E.ElementID);
  SmallVector<uint32_t> OutputIDs = collectElementIDsByDirection(
      Sig, PatchConstantPhase ? SignatureDirection::PatchOutput
                              : SignatureDirection::Output);
  SmallVector<uint32_t> PatchInputIDs =
      collectElementIDsByDirection(Sig, SignatureDirection::PatchInput);

  Changed |= forEachDXOpCall(F, 4, [&](CallInst &CI) { // LoadInput
    if (CI.arg_size() != 5)
      return false;
    std::optional<uint64_t> DXILID = getConstInt(CI.getArgOperand(1));
    if (!DXILID)
      return false;
    std::optional<uint32_t> ElementID = resolveElementID(InputIDs, *DXILID);
    if (!ElementID)
      return false;
    IRBuilder<> B(&CI);
    Value *Row = toI32(B, CI.getArgOperand(2));
    Value *Col =
        absoluteColumn(B, toI32(B, CI.getArgOperand(3)), Sig, *ElementID);
    // DXIL leaves this ignored VS/PS operand undefined; our stage ABI uses 0.
    Value *Vertex = isa<UndefValue>(CI.getArgOperand(4))
                        ? B.getInt32(0)
                        : toI32(B, CI.getArgOperand(4));
    CallInst *New = createStageInputLoad(B, CI.getType(), *ElementID, Row, Col,
                                         Vertex, CI.getName());
    CI.replaceAllUsesWith(New);
    CI.eraseFromParent();
    return true;
  });

  // GetAttributeAtVertex(sigId, row, col, vertex): a per-vertex fetch of a
  // nointerpolation input, encoded as a stage input load with vertex
  // operand `vertex + 1` (0 stays the ordinary interpolated read).
  Changed |= forEachDXOpCall(F, 137, [&](CallInst &CI) { // AttributeAtVertex
    if (CI.arg_size() != 5)
      return false;
    std::optional<uint64_t> DXILID = getConstInt(CI.getArgOperand(1));
    std::optional<uint64_t> VertexID = getConstInt(CI.getArgOperand(4));
    if (!DXILID || !VertexID || *VertexID > 2)
      return false;
    std::optional<uint32_t> ElementID = resolveElementID(InputIDs, *DXILID);
    if (!ElementID)
      return false;
    IRBuilder<> B(&CI);
    Value *Row = toI32(B, CI.getArgOperand(2));
    Value *Col =
        absoluteColumn(B, toI32(B, CI.getArgOperand(3)), Sig, *ElementID);
    CallInst *New =
        createStageInputLoad(B, CI.getType(), *ElementID, Row, Col,
                             B.getInt32(*VertexID + 1), CI.getName());
    CI.replaceAllUsesWith(New);
    CI.eraseFromParent();
    return true;
  });

  auto raiseStoreOutput = [&](CallInst &CI) {
    if (CI.arg_size() != 5)
      return false;
    std::optional<uint64_t> DXILID = getConstInt(CI.getArgOperand(1));
    if (!DXILID)
      return false;
    std::optional<uint32_t> ElementID = resolveElementID(OutputIDs, *DXILID);
    if (!ElementID)
      return false;
    IRBuilder<> B(&CI);
    Value *Row = toI32(B, CI.getArgOperand(2));
    Value *Col =
        absoluteColumn(B, toI32(B, CI.getArgOperand(3)), Sig, *ElementID);
    Value *Val = CI.getArgOperand(4);
    Value *Vertex = B.getInt32(0);
    createStageOutputStore(B, *ElementID, Row, Col, Val, Vertex);
    CI.eraseFromParent();
    return true;
  };
  Changed |= forEachDXOpCall(F, 5, raiseStoreOutput);   // StoreOutput
  Changed |= forEachDXOpCall(F, 106, raiseStoreOutput); // StorePatchConstant

  // LoadOutputControlPoint reads the completed output patch in a hull
  // shader's patch-constant function; LoadPatchConstant reads a domain
  // shader's patch constants.
  auto raiseLoad = [&](CallInst &CI, ArrayRef<uint32_t> IDs, bool Indexed) {
    if (CI.arg_size() != (Indexed ? 5u : 4u))
      return false;
    std::optional<uint64_t> DXILID = getConstInt(CI.getArgOperand(1));
    std::optional<uint32_t> ElementID =
        DXILID ? resolveElementID(IDs, *DXILID) : std::nullopt;
    if (!ElementID)
      return false;
    IRBuilder<> B(&CI);
    Value *Row = toI32(B, CI.getArgOperand(2));
    Value *Col =
        absoluteColumn(B, toI32(B, CI.getArgOperand(3)), Sig, *ElementID);
    Value *Vertex = Indexed ? toI32(B, CI.getArgOperand(4)) : B.getInt32(0);
    CallInst *New = createStageInputLoad(B, CI.getType(), *ElementID, Row, Col,
                                         Vertex, CI.getName());
    CI.replaceAllUsesWith(New);
    CI.eraseFromParent();
    return true;
  };
  Changed |= forEachDXOpCall(F, 103, [&](CallInst &CI) {
    return raiseLoad(CI, OutputPatchIDs, /*Indexed=*/true);
  });
  Changed |= forEachDXOpCall(F, 104, [&](CallInst &CI) {
    return raiseLoad(CI, PatchInputIDs, /*Indexed=*/false);
  });

  // SV_SampleIndex and input SV_Coverage have no packed register, so DXIL
  // reads them through dedicated ops rather than LoadInput; route both to
  // their (unpacked) signature element.
  auto raiseSystemValueInput = [&](CallInst &CI, SignatureSystemValue SV) {
    const SignatureElement *Elt = nullptr;
    for (const SignatureElement &E : Sig.Elements)
      if (E.Direction == SignatureDirection::Input && E.SystemValue == SV)
        Elt = &E;
    if (!Elt)
      return false;
    IRBuilder<> B(&CI);
    CallInst *New = createStageInputLoad(
        B, CI.getType(), Elt->ElementID, B.getInt32(0),
        B.getInt32(Elt->FirstComponent), B.getInt32(0), CI.getName());
    CI.replaceAllUsesWith(New);
    CI.eraseFromParent();
    return true;
  };
  Changed |= forEachDXOpCall(F, 90, [&](CallInst &CI) { // SampleIndex
    return raiseSystemValueInput(CI, SignatureSystemValue::SampleIndex);
  });
  Changed |= forEachDXOpCall(F, 91, [&](CallInst &CI) { // Coverage
    return raiseSystemValueInput(CI, SignatureSystemValue::Coverage);
  });
  Changed |= forEachDXOpCall(F, 92, [&](CallInst &CI) { // InnerCoverage
    return raiseSystemValueInput(CI, SignatureSystemValue::InnerCoverage);
  });
  // MetadataRaising appended an unpacked SV_ViewID input for the op.
  Changed |= forEachDXOpCall(F, 138, [&](CallInst &CI) { // ViewID
    return raiseSystemValueInput(CI, SignatureSystemValue::ViewIndex);
  });
  // ... and unpacked SM 6.8 SV_StartVertexLocation/SV_StartInstanceLocation
  // inputs.
  Changed |= forEachDXOpCall(F, 256, [&](CallInst &CI) { // StartVertexLocation
    return raiseSystemValueInput(CI, SignatureSystemValue::BaseVertex);
  });
  Changed |=
      forEachDXOpCall(F, 257, [&](CallInst &CI) { // StartInstanceLocation
        return raiseSystemValueInput(CI, SignatureSystemValue::BaseInstance);
      });

  // Mesh outputs: DXIL numbers the per-vertex and per-primitive lists
  // independently, and EmitIndices writes the unpacked index element
  // MetadataRaising appended.
  if (Stage == ShaderStage::Mesh) {
    SmallVector<uint32_t> VertexIDs, PrimitiveIDs;
    const SignatureElement *Indices = nullptr;
    for (const SignatureElement &E : Sig.Elements) {
      if (E.Direction != SignatureDirection::Output)
        continue;
      if (E.SystemValue == SignatureSystemValue::PrimitiveIndices)
        Indices = &E;
      else
        (E.Frequency == SignatureFrequency::PerPrimitive ? PrimitiveIDs
                                                         : VertexIDs)
            .push_back(E.ElementID);
    }
    auto raiseMeshStore = [&](CallInst &CI, ArrayRef<uint32_t> IDs) {
      if (CI.arg_size() != 6)
        return false;
      std::optional<uint64_t> DXILID = getConstInt(CI.getArgOperand(1));
      std::optional<uint32_t> ElementID =
          DXILID ? resolveElementID(IDs, *DXILID) : std::nullopt;
      if (!ElementID)
        return false;
      IRBuilder<> B(&CI);
      Value *Row = toI32(B, CI.getArgOperand(2));
      Value *Col =
          absoluteColumn(B, toI32(B, CI.getArgOperand(3)), Sig, *ElementID);
      createStageOutputStore(B, *ElementID, Row, Col, CI.getArgOperand(4),
                             toI32(B, CI.getArgOperand(5)));
      CI.eraseFromParent();
      return true;
    };
    Changed |= forEachDXOpCall(F, 171, [&](CallInst &CI) { // StoreVertexOutput
      return raiseMeshStore(CI, VertexIDs);
    });
    Changed |= forEachDXOpCall(F, 172, [&](CallInst &CI) { // StorePrimitiveOut
      return raiseMeshStore(CI, PrimitiveIDs);
    });
    Changed |= forEachDXOpCall(F, 168, [&](CallInst &CI) { // SetMeshOutCounts
      if (CI.arg_size() != 3)
        return false;
      IRBuilder<> B(&CI);
      createStageSetMeshOutputs(B, toI32(B, CI.getArgOperand(1)),
                                toI32(B, CI.getArgOperand(2)));
      CI.eraseFromParent();
      return true;
    });
    Changed |= forEachDXOpCall(F, 169, [&](CallInst &CI) { // EmitIndices
      if (CI.arg_size() != 5 || !Indices)
        return false;
      IRBuilder<> B(&CI);
      Value *Primitive = toI32(B, CI.getArgOperand(1));
      for (unsigned K = 0; K != Indices->ComponentCount; ++K)
        createStageOutputStore(B, Indices->ElementID, B.getInt32(0),
                               B.getInt32(K), toI32(B, CI.getArgOperand(2 + K)),
                               Primitive);
      CI.eraseFromParent();
      return true;
    });
  }
  if (Stage == ShaderStage::Amplification)
    Changed |= forEachDXOpCall(F, 173, [&](CallInst &CI) { // DispatchMesh
      if (CI.arg_size() != 5)
        return false;
      Value *Payload = CI.getArgOperand(4)->stripPointerCasts();
      IRBuilder<> B(&CI);
      createStageEmitMeshTasks(B, toI32(B, CI.getArgOperand(1)),
                               toI32(B, CI.getArgOperand(2)),
                               toI32(B, CI.getArgOperand(3)));
      CI.eraseFromParent();
      if (auto *GV = dyn_cast<GlobalVariable>(Payload)) {
        GV->removeDeadConstantUsers();
        if (GV->use_empty())
          GV->eraseFromParent();
      }
      return true;
    });
  // Geometry-stage system values and stream operations. MetadataRaising
  // appended unpacked SV_PrimitiveID/SV_GSInstanceID inputs for the ops.
  Changed |= forEachDXOpCall(F, 108, [&](CallInst &CI) { // PrimitiveID
    return raiseSystemValueInput(CI, SignatureSystemValue::PrimitiveID);
  });
  Changed |= forEachDXOpCall(F, 100, [&](CallInst &CI) { // GSInstanceID
    return raiseSystemValueInput(CI, SignatureSystemValue::InvocationID);
  });
  Changed |= forEachDXOpCall(F, 107, [&](CallInst &CI) { // OutputControlPointID
    return raiseSystemValueInput(CI,
                                 SignatureSystemValue::OutputControlPointID);
  });
  Changed |= forEachDXOpCall(F, 105, [&](CallInst &CI) { // DomainLocation
    const SignatureElement *Elt = nullptr;
    for (const SignatureElement &E : Sig.Elements)
      if (E.Direction == SignatureDirection::Input &&
          E.SystemValue == SignatureSystemValue::DomainLocation)
        Elt = &E;
    std::optional<uint64_t> Component =
        CI.arg_size() == 2 ? getConstInt(CI.getArgOperand(1)) : std::nullopt;
    if (!Elt || !Component)
      return false;
    IRBuilder<> B(&CI);
    CallInst *New =
        createStageInputLoad(B, CI.getType(), Elt->ElementID, B.getInt32(0),
                             B.getInt32(static_cast<uint32_t>(*Component)),
                             B.getInt32(0), CI.getName());
    CI.replaceAllUsesWith(New);
    CI.eraseFromParent();
    return true;
  });
  auto raiseStreamOp = [](CallInst &CI, bool Emit, bool Cut) {
    if (CI.arg_size() != 2)
      return false;
    std::optional<uint64_t> Stream = getConstInt(CI.getArgOperand(1));
    if (!Stream)
      return false;
    IRBuilder<> B(&CI);
    if (Emit)
      createStageStreamEmit(B, static_cast<uint32_t>(*Stream));
    if (Cut)
      createStageStreamCut(B, static_cast<uint32_t>(*Stream));
    CI.eraseFromParent();
    return true;
  };
  Changed |= forEachDXOpCall(F, 97, [&](CallInst &CI) { // EmitStream
    return raiseStreamOp(CI, /*Emit=*/true, /*Cut=*/false);
  });
  Changed |= forEachDXOpCall(F, 98, [&](CallInst &CI) { // CutStream
    return raiseStreamOp(CI, /*Emit=*/false, /*Cut=*/true);
  });
  Changed |= forEachDXOpCall(F, 99, [&](CallInst &CI) { // EmitThenCutStream
    return raiseStreamOp(CI, /*Emit=*/true, /*Cut=*/true);
  });

  Changed |= forEachDXOpCall(F, 221, [](CallInst &CI) { // IsHelperLane
    IRBuilder<> B(&CI);
    CallInst *New = createStageIsHelper(B);
    CI.replaceAllUsesWith(New);
    CI.eraseFromParent();
    return true;
  });
  Changed |=
      forEachDXOpCall(F, 76, [](CallInst &CI) { // RenderTargetGetSamplePosition
        if (CI.arg_size() != 2)
          return false;
        SmallVector<ExtractValueInst *, 2> Extracts;
        for (User *U : CI.users()) {
          auto *EV = dyn_cast<ExtractValueInst>(U);
          if (!EV || EV->getNumIndices() != 1 || EV->getIndices()[0] > 1)
            return false;
          Extracts.push_back(EV);
        }
        IRBuilder<> B(&CI);
        Value *Sample = toI32(B, CI.getArgOperand(1));
        for (ExtractValueInst *EV : Extracts) {
          EV->replaceAllUsesWith(
              createStageTargetSamplePosition(B, Sample, EV->getIndices()[0]));
          EV->eraseFromParent();
        }
        CI.eraseFromParent();
        return true;
      });
  Changed |=
      forEachDXOpCall(F, 77, [](CallInst &CI) { // RenderTargetGetSampleCount
        IRBuilder<> B(&CI);
        CI.replaceAllUsesWith(createStageTargetSampleCount(B));
        CI.eraseFromParent();
        return true;
      });
  auto raiseEval = [&](CallInst &CI, StageOpKind Kind, unsigned ExpectedArgs) {
    if (CI.arg_size() != ExpectedArgs)
      return false;
    std::optional<uint64_t> DXILID = getConstInt(CI.getArgOperand(1));
    if (!DXILID)
      return false;
    std::optional<uint32_t> ElementID = resolveElementID(InputIDs, *DXILID);
    if (!ElementID)
      return false;
    IRBuilder<> B(&CI);
    // Operand 2 (row) always selects the same row an ordinary input load
    // of this element would -- now threaded through as its own `Row`
    // operand (roadmap L138) rather than silently dropped: the pull
    // model still evaluates one signature element, just at a different
    // location than its declared interpolation, but an array/matrix
    // element still needs its row selected the same way an ordinary load
    // does.
    Value *Row = toI32(B, CI.getArgOperand(2));
    Value *Col =
        absoluteColumn(B, toI32(B, CI.getArgOperand(3)), Sig, *ElementID);
    CallInst *New = nullptr;
    switch (Kind) {
    case StageOpKind::InterpolateAtCentroid:
      New = createStageInterpolateAtCentroid(B, CI.getType(), *ElementID, Row,
                                             Col);
      break;
    case StageOpKind::InterpolateAtSample:
      New = createStageInterpolateAtSample(B, CI.getType(), *ElementID, Row,
                                           Col, toI32(B, CI.getArgOperand(4)));
      break;
    case StageOpKind::InterpolateAtOffset:
      New = createStageInterpolateAtOffset(B, CI.getType(), *ElementID, Row,
                                           Col, toI32(B, CI.getArgOperand(4)),
                                           toI32(B, CI.getArgOperand(5)));
      break;
    default:
      llvm_unreachable("not an interpolate-at StageOpKind");
    }
    CI.replaceAllUsesWith(New);
    CI.eraseFromParent();
    return true;
  };
  Changed |= forEachDXOpCall(F, 89, [&](CallInst &CI) { // EvalCentroid
    return raiseEval(CI, StageOpKind::InterpolateAtCentroid, 4);
  });
  Changed |= forEachDXOpCall(F, 88, [&](CallInst &CI) { // EvalSampleIndex
    return raiseEval(CI, StageOpKind::InterpolateAtSample, 5);
  });
  Changed |= forEachDXOpCall(F, 87, [&](CallInst &CI) { // EvalSnapped
    return raiseEval(CI, StageOpKind::InterpolateAtOffset, 6);
  });

  // The remaining ops are already raised to generic `llvm.dx.*` intrinsics
  // by `feme::dxil::OpRaisingPass` (context-free, so it does not need to
  // know this is a fragment entry point); this pass only needs to rename
  // them into the `feme.stage.*` family, since they're already legal LLVM
  // IR shaped exactly like their `feme.stage.*` peer.
  Changed |= forEachIntrinsicCall(F, Intrinsic::dx_discard, [](CallInst &CI) {
    IRBuilder<> B(&CI);
    createStageDiscard(B, CI.getArgOperand(0));
    CI.eraseFromParent();
    return true;
  });
  Changed |= canonicalizeDXILDerivatives(F);
  Changed |= canonicalizeDXILQuadReads(F);
  return Changed;
}

/// The SPIR-V decoration codes `feme::spirv::attachStageIODecorations`
/// writes into a stage-IO global's `!spirv.Decorations` metadata (see
/// `buildStageIODecorationsAttr` in
/// feme/lib/Conversion/SPIRVToLLVM/SPIRVToLLVMPatterns.cpp, the writer side
/// of this same encoding).
enum SPIRVDecorationCode : uint32_t {
  SPIRVDecorationBuiltIn = 11,
  SPIRVDecorationNoPerspective = 13,
  SPIRVDecorationFlat = 14,
  SPIRVDecorationPatch = 15,
  SPIRVDecorationCentroid = 16,
  SPIRVDecorationSample = 17,
  SPIRVDecorationOffset = 35,
  SPIRVDecorationXfbBuffer = 36,
  SPIRVDecorationXfbStride = 37,
  SPIRVDecorationLocation = 30,
  SPIRVDecorationComponent = 31,
  SPIRVDecorationIndex = 32,
  SPIRVDecorationPerPrimitiveEXT = 5271,
  SPIRVDecorationStream = 29,
};

std::optional<uint64_t> getConstMDInt(const Metadata *MD) {
  const auto *CAM = dyn_cast_or_null<ConstantAsMetadata>(MD);
  if (!CAM)
    return std::nullopt;
  const auto *CI = dyn_cast<ConstantInt>(CAM->getValue());
  if (!CI)
    return std::nullopt;
  return CI->getZExtValue();
}

/// A stage-IO global's decorations, parsed out of its `!spirv.Decorations`
/// metadata (see `SPIRVDecorationCode`).
struct ParsedSPIRVDecorations {
  std::optional<uint32_t> BuiltIn;
  std::optional<uint32_t> Location;
  std::optional<uint32_t> Component;
  /// The `Index` decoration's operand (Vulkan's dual-source-blend model,
  /// SPIR-V/GLSL's `Index` layout qualifier): 0 if absent, matching
  /// `SignatureElement::Index`'s own "0 for every ordinary output"
  /// default.
  uint32_t Index = 0;
  bool NoPerspective = false;
  bool Flat = false;
  bool Patch = false;
  bool Centroid = false;
  bool Sample = false;
  bool PerPrimitive = false;
  /// (Roadmap H21a) `VK_EXT_transform_feedback`'s own three per-variable
  /// decorations, feeding `SignatureElement::XfbBuffer`/`XfbOffset`/
  /// `XfbStride` (see `buildStageIODecorationsAttr` in
  /// SPIRVToLLVMPatterns.cpp, the writer side of this same encoding, and
  /// `feme::SignatureElement`'s own field-level documentation for what
  /// each means).
  std::optional<uint32_t> XfbBuffer;
  std::optional<uint32_t> XfbOffset;
  std::optional<uint32_t> XfbStride;
  /// `SignatureElement::XfbInstanceRows`/`XfbInstanceStride`, set by
  /// `addStageIOStructMembers` for a leaf of an array of structs.
  uint32_t XfbInstanceRows = 0;
  uint32_t XfbInstanceStride = 0;
  /// (Roadmap H173) The `Stream` decoration -- a geometry entry point's
  /// own per-output-variable stream assignment (`SignatureElement::
  /// Stream`, "always 0 for every non-geometry stage" default when
  /// absent), fed by `spirv.EmitStreamVertex`/`spirv.EndStreamPrimitive`
  /// (roadmap H39)'s own paired output-variable decoration.
  std::optional<uint32_t> Stream;
};

ParsedSPIRVDecorations parseSPIRVDecorations(const MDNode *MD) {
  ParsedSPIRVDecorations Result;
  if (!MD)
    return Result;
  for (const MDOperand &Op : MD->operands()) {
    const auto *Entry = dyn_cast_or_null<MDNode>(Op.get());
    if (!Entry || Entry->getNumOperands() == 0)
      continue;
    std::optional<uint64_t> Code = getConstMDInt(Entry->getOperand(0));
    if (!Code)
      continue;
    std::optional<uint64_t> Arg = Entry->getNumOperands() > 1
                                      ? getConstMDInt(Entry->getOperand(1))
                                      : std::nullopt;
    switch (*Code) {
    case SPIRVDecorationBuiltIn:
      if (Arg)
        Result.BuiltIn = static_cast<uint32_t>(*Arg);
      break;
    case SPIRVDecorationLocation:
      if (Arg)
        Result.Location = static_cast<uint32_t>(*Arg);
      break;
    case SPIRVDecorationComponent:
      if (Arg)
        Result.Component = static_cast<uint32_t>(*Arg);
      break;
    case SPIRVDecorationIndex:
      if (Arg)
        Result.Index = static_cast<uint32_t>(*Arg);
      break;
    case SPIRVDecorationOffset:
      if (Arg)
        Result.XfbOffset = static_cast<uint32_t>(*Arg);
      break;
    case SPIRVDecorationXfbBuffer:
      if (Arg)
        Result.XfbBuffer = static_cast<uint32_t>(*Arg);
      break;
    case SPIRVDecorationXfbStride:
      if (Arg)
        Result.XfbStride = static_cast<uint32_t>(*Arg);
      break;
    case SPIRVDecorationStream:
      if (Arg)
        Result.Stream = static_cast<uint32_t>(*Arg);
      break;
    case SPIRVDecorationNoPerspective:
      Result.NoPerspective = true;
      break;
    case SPIRVDecorationFlat:
      Result.Flat = true;
      break;
    case SPIRVDecorationPatch:
      Result.Patch = true;
      break;
    case SPIRVDecorationCentroid:
      Result.Centroid = true;
      break;
    case SPIRVDecorationSample:
      Result.Sample = true;
      break;
    case SPIRVDecorationPerPrimitiveEXT:
      Result.PerPrimitive = true;
      break;
    default:
      // Any decoration this milestone does not model yet (e.g. a future
      // array-of-blocks per-vertex/per-primitive shape) is preserved on
      // the global itself and simply not reflected into
      // `feme::SignatureElement`, which has no field for it yet.
      break;
    }
  }
  return Result;
}

/// (Roadmap H2d) Parses a builtin interface block's (e.g. `gl_PerVertex`)
/// own `feme.spirv.MemberDecorations` metadata --
/// `feme::spirv::attachStageIOMemberDecorations`'s
/// `!{!{i32 memberIndex, !{decoration...}}, ...}` shape (see
/// StageIODecorations.cpp) -- into a per-struct-member-index table of
/// `ParsedSPIRVDecorations`, reusing `parseSPIRVDecorations` for each
/// member's own decoration list (the same shape `!spirv.Decorations`
/// itself uses). A member with no entry (this milestone's own filtering,
/// or simply an undecorated member) is absent from the result, and
/// `DenseMap::lookup` then yields a default-constructed
/// `ParsedSPIRVDecorations` (an ordinary, unlinkable varying) for it.
DenseMap<unsigned, ParsedSPIRVDecorations>
parseSPIRVMemberDecorations(const MDNode *MD) {
  DenseMap<unsigned, ParsedSPIRVDecorations> Result;
  if (!MD)
    return Result;
  for (const MDOperand &Op : MD->operands()) {
    const auto *Entry = dyn_cast_or_null<MDNode>(Op.get());
    if (!Entry || Entry->getNumOperands() != 2)
      continue;
    std::optional<uint64_t> Index = getConstMDInt(Entry->getOperand(0));
    if (!Index)
      continue;
    Result[static_cast<unsigned>(*Index)] =
        parseSPIRVDecorations(dyn_cast_or_null<MDNode>(Entry->getOperand(1)));
  }
  return Result;
}

/// The `feme::SignatureSystemValue` a SPIR-V `BuiltIn` decoration's value
/// names, or `None` for a builtin FeMe's signature model has no
/// representation for yet (`PointCoord`, `DeviceIndex`, ...), which is
/// then treated as an
/// ordinary -- and, having no `Location` either, unlinkable -- varying and
/// diagnosed by `feme::graphics::ValidateStagePass`/the executor rather
/// than silently mapped onto an unrelated system value. Numbering is the
/// SPIR-V specification's own `BuiltIn` enumeration; see
/// `buildStageIODecorationsAttr` in
/// feme/lib/Conversion/SPIRVToLLVM/SPIRVToLLVMPatterns.cpp, the writer side
/// of this encoding.
///
/// `FragCoord` maps to `Position` because both APIs' fragment stages spell
/// the rasterizer-supplied window-space position that way (SV_Position in
/// Direct3D, `gl_FragCoord` in SPIR-V), and the CPU stage ABI sources it
/// from the fragment invocation record under that one identity. The two
/// vertex-index spellings likewise collapse: `VertexId`/`InstanceId` are
/// the OpenGL-flavored, non-base-relative forms of `VertexIndex`/
/// `InstanceIndex`, and Vulkan only ever produces the latter pair.
///
/// (Roadmap H2) `ViewIndex` (`gl_ViewIndex`, multiview's own builtin) now
/// maps to `SignatureSystemValue::ViewIndex` -- the "multiview ... family"
/// this comment used to list as unrepresented is down to just the device-
/// index one (`DeviceIndex`, `VK_KHR_device_group`, still unimplemented).
///
/// (Roadmap H7h) `ClipDistance`/`CullDistance` (`gl_ClipDistance`/
/// `gl_CullDistance`) now map to `SignatureSystemValue::ClipDistance`/
/// `CullDistance`: `Executor.cpp`'s `clipTriangle`/`RasterizePrimitives`
/// consume each as a real per-vertex `[8 x float]`-shaped output
/// (`SignatureElement::RowCount` gives how many of the up to
/// `maxClipDistances`/`maxCullDistances` (8) planes the shader actually
/// declared), lowering `shaderClipDistance`/`shaderCullDistance`
/// (`PhysicalDeviceInfo.cpp`) to `VK_TRUE`. Before this milestone these two
/// SPIR-V `BuiltIn`s were unreachable in practice -- GLSL/SPIR-V never
/// declares either as a standalone variable, only as `gl_PerVertex`
/// interface-block members (H2a/H2c), which this function never saw until
/// H2d's own per-member decomposition -- so mapping them here is a change
/// in *what* gets produced, not in any previously-observable behavior.
///
/// (Roadmap H7e) `PointSize` (`gl_PointSize`) maps to
/// `SignatureSystemValue::PointSize`: the last pre-rasterization stage's
/// own vertex output the executor's point-topology quad expansion reads
/// to derive a point primitive's screen-space size (`largePoints`).
///
/// (Roadmap H29r) The three `VK_EXT_mesh_shader` primitive-index builtins
/// (`PrimitiveTriangleIndicesEXT`/`PrimitiveLineIndicesEXT`/
/// `PrimitivePointIndicesEXT`) all map to
/// `SignatureSystemValue::PrimitiveIndices`, which the topology already
/// disambiguates (`FemeMeshArgs::OutputTopology`) -- a mesh entry declares
/// exactly one of the three, matching its own `OutputTriangles`/
/// `OutputLinesEXT`/`OutputPoints` execution mode. Before this row these
/// mapped to `None`, making a real `gl_PrimitiveTriangleIndicesEXT[i] =
/// uvec3(...)` write an ordinary, `Location`-less output element that
/// `MeshOutputWrapperPass` then stored into the per-vertex attribute
/// block instead of `FemeMeshArgs::PrimitiveIndices` -- leaving every
/// meshlet's real index list at its zero-initialized default, so every
/// emitted primitive degenerated to "all three vertices are vertex 0" and
/// never rasterized.
///
/// (Roadmap H106) `CullPrimitiveEXT` (`gl_CullPrimitiveEXT`) now maps to
/// `SignatureSystemValue::CullPrimitive`: `Executor.cpp`'s
/// `resolvePrimitiveState` reads a mesh entry's own authored value back
/// (when present) and skips rasterizing that one primitive outright,
/// mirroring `PrimitiveID`'s already-existing authored-value path. Before
/// this row it mapped to `None`, making a real `gl_CullPrimitiveEXT =
/// true` write an ordinary, unlinkable output that
/// `ValidateStagePass`/the executor simply ignored -- every primitive
/// rasterized regardless of the shader's own culling intent.
///
/// (Roadmap L114) `SamplePosition` (`gl_SamplePosition`) now maps to
/// `SignatureSystemValue::SamplePosition`: `Executor.cpp` reads back the
/// current pass's own `SamplePositions[PassSample]` offset (the same
/// value already used to place `gl_FragCoord`/the per-sample coverage
/// test), and forces per-sample shading when this input is present,
/// exactly like `SampleIndex`. Before this row it mapped to `None`,
/// making a real `gl_SamplePosition` read an ordinary, `Location`-less
/// output that was always rejected outright at pipeline-creation time
/// (`"fragment input element N has no location to link against a vertex
/// output"`) rather than executing.
///
/// (Roadmap L280) `PointCoord` (`gl_PointCoord`) now maps to
/// `SignatureSystemValue::PointCoord`: `Executor.cpp`'s `emitPointQuad`
/// synthesizes a distinct `(s, t)` value per quad corner and
/// barycentric-interpolates it into each covered fragment, exactly like
/// `SamplePosition` above reads back a real, rasterizer-computed value
/// instead of the "deterministic zero" a producer-less ordinary varying
/// gets. Before this row it mapped to `None`, making a real
/// `gl_PointCoord` read hit the identical "no location to link" rejection
/// `SamplePosition` used to (`dEQP-VK.glsl.builtin_var.simple.
/// pointcoord*`).
SignatureSystemValue getSystemValueForBuiltIn(uint32_t BuiltIn) {
  switch (BuiltIn) {
  case 0:  // Position
  case 15: // FragCoord
    return SignatureSystemValue::Position;
  case 1: // PointSize
    return SignatureSystemValue::PointSize;
  case 3: // ClipDistance
    return SignatureSystemValue::ClipDistance;
  case 4: // CullDistance
    return SignatureSystemValue::CullDistance;
  case 5:  // VertexId
  case 42: // VertexIndex
    return SignatureSystemValue::VertexID;
  case 6:  // InstanceId
  case 43: // InstanceIndex
    return SignatureSystemValue::InstanceID;
  case 7: // PrimitiveId
    return SignatureSystemValue::PrimitiveID;
  case 9: // Layer
    return SignatureSystemValue::RenderTargetArrayIndex;
  case 10: // ViewportIndex
    return SignatureSystemValue::ViewportArrayIndex;
  case 17: // FrontFacing
    return SignatureSystemValue::IsFrontFace;
  case 18: // SampleId
    return SignatureSystemValue::SampleIndex;
  case 20: // SampleMask
    return SignatureSystemValue::Coverage;
  case 22: // FragDepth
    return SignatureSystemValue::Depth;
  case 8: // InvocationId
    return SignatureSystemValue::InvocationID;
  case 11: // TessLevelOuter
    return SignatureSystemValue::TessLevelOuter;
  case 12: // TessLevelInner
    return SignatureSystemValue::TessLevelInner;
  case 13: // TessCoord
    return SignatureSystemValue::TessCoord;
  case 14: // PatchVertices
    return SignatureSystemValue::PatchVertices;
  case 4424: // BaseVertex
    return SignatureSystemValue::BaseVertex;
  case 4425: // BaseInstance
    return SignatureSystemValue::BaseInstance;
  case 4426: // DrawIndex
    return SignatureSystemValue::DrawID;
  case 5014: // FragStencilRefEXT
    return SignatureSystemValue::StencilRef;
  case 4440: // ViewIndex
    return SignatureSystemValue::ViewIndex;
  case 5294: // PrimitiveTriangleIndicesEXT
  case 5295: // PrimitiveLineIndicesEXT
  case 5296: // PrimitivePointIndicesEXT
    return SignatureSystemValue::PrimitiveIndices;
  case 5299: // CullPrimitiveEXT
    return SignatureSystemValue::CullPrimitive;
  case 19: // SamplePosition
    return SignatureSystemValue::SamplePosition;
  case 16: // PointCoord
    return SignatureSystemValue::PointCoord;
  default:
    return SignatureSystemValue::None;
  }
}

/// The interpolation-mode pairing "InterpolationMode" in
/// feme/docs/FeMeGraphicsDesign.md documents, from a stage-IO variable's
/// parsed boolean qualifiers -- mirrors `getInterpolationMode` in
/// feme/lib/Transforms/DXIL/SignatureImport.cpp, whose DXIL `InterpMode`
/// input this is the SPIR-V-decoration-shaped equivalent of.
SignatureInterpolationMode
getInterpolationMode(const ParsedSPIRVDecorations &D) {
  if (D.Flat)
    return SignatureInterpolationMode::Flat;
  if (D.NoPerspective) {
    if (D.Centroid)
      return SignatureInterpolationMode::NoPerspectiveCentroid;
    if (D.Sample)
      return SignatureInterpolationMode::NoPerspectiveSample;
    return SignatureInterpolationMode::NoPerspective;
  }
  if (D.Centroid)
    return SignatureInterpolationMode::PerspectiveCentroid;
  if (D.Sample)
    return SignatureInterpolationMode::PerspectiveSample;
  return SignatureInterpolationMode::Perspective;
}

/// The `(ComponentType, BitWidth)` pair a stage-IO global's scalar element
/// type corresponds to, mirroring `getComponentType` in SignatureImport.cpp
/// (DXIL's equivalent, from its own `DXIL::ComponentType` instead of an
/// LLVM `Type`).
std::pair<SignatureComponentType, uint32_t> getComponentType(Type *Scalar) {
  if (Scalar->isFloatTy())
    return {SignatureComponentType::Float, 32};
  if (Scalar->isDoubleTy())
    return {SignatureComponentType::Float, 64};
  if (Scalar->isHalfTy())
    return {SignatureComponentType::Float, 16};
  // (Roadmap H6m) SPIR-V's `OpTypeBool` (LLVM `i1`) -- e.g.
  // `gl_CullPrimitiveEXT`, `VK_EXT_mesh_shader`'s per-primitive cull
  // builtin -- canonicalizes to an ordinary 32-bit element here rather
  // than surviving through to `StageStorage::buildStageStorage` at its
  // true 1-bit width, which that host-owned structure-of-arrays layout
  // has no addressable representation for (its per-element strides are
  // all hard-coded to a 4-byte scalar). This mirrors how a real GPU
  // driver typically represents a shader-visible `bool` as a 32-bit
  // value in memory; `loadStageIOValue`/`storeStageIOValue` below widen/
  // narrow the actual value at the same boundary.
  if (Scalar->isIntegerTy(1))
    return {SignatureComponentType::Bool, 32};
  // (Roadmap L201(a)) A 16-bit integer (SPIR-V's `OpTypeInt 16`, LLVM
  // `i16`) canonicalizes to an ordinary 32-bit element here, exactly
  // like the `i1` case just above -- `StageStorage::buildStageStorage`
  // has no addressable representation for anything but a 4-byte scalar
  // (aside from the pre-existing, narrower 16-bit-*float* widened case
  // below, which stays genuinely 16-bit through the signature and is
  // widened by the wrapper itself instead, see its own comment). Unlike
  // that float case, there is no existing wrapper-side widening for a
  // 16-bit integer stage-IO value, so `loadStageIOValue`/
  // `storeStageIOValue` below widen/narrow it at this same boundary
  // instead, mirroring `i1`'s own round-trip exactly (a bit-preserving
  // `zext`/`trunc` pair, not a numeric conversion): a 16-bit integer
  // stage-IO element's own SPIR-V-declared signedness (`OpTypeInt 16 0`
  // vs. `OpTypeInt 16 1`) is deliberately irrelevant to this round-trip
  // (see `vktSpvAsm16bitStorageTests.cpp`'s own
  // `addGraphics16BitStorageInputOutputInt16To16Group`, whose own
  // "sint"-named cases still require *bit-exact*, not numeric, pass-
  // through -- an earlier version of this fix tried `sext` here to match
  // `SInt`, which broke the sibling `scalar_uint*`/`vector_uint*` cases
  // instead), so `zext`'s bit-preserving pad and the load side's own
  // `trunc` are correct here exactly as for `i1`.
  if (auto *IntTy = dyn_cast<IntegerType>(Scalar); IntTy && IntTy->getBitWidth() == 16)
    return {SignatureComponentType::SInt, 32};
  if (auto *IntTy = dyn_cast<IntegerType>(Scalar))
    return {SignatureComponentType::SInt, IntTy->getBitWidth()};
  // FeMe's model has no representation for anything else (aggregates,
  // pointers, ...) yet; default to a plain `f32` rather than crashing, for
  // `feme::graphics::ValidateStagePass` to flag as a mismatch instead.
  return {SignatureComponentType::Float, 32};
}

Type *getPackedScalarStageIOType(Type *Ty, ArrayRef<uint32_t> ElementIDs,
                                 const EntrySignature &Sig) {
  if (!isa<FixedVectorType>(Ty) || ElementIDs.size() != 1)
    return Ty;
  for (const SignatureElement &Elt : Sig.Elements) {
    if (Elt.ElementID != ElementIDs[0])
      continue;
    if (Elt.ComponentCount != 1 || Ty->getPrimitiveSizeInBits() != Elt.BitWidth)
      return Ty;
    // A folded bitcast may store/load a packed vector through one scalar
    // interface slot; preserve that slot's type and bits, not its lanes.
    if (Elt.ComponentType == SignatureComponentType::SInt ||
        Elt.ComponentType == SignatureComponentType::UInt)
      return IntegerType::get(Ty->getContext(), Elt.BitWidth);
    if (Elt.ComponentType == SignatureComponentType::Float) {
      if (Elt.BitWidth == 16)
        return Type::getHalfTy(Ty->getContext());
      if (Elt.BitWidth == 32)
        return Type::getFloatTy(Ty->getContext());
      if (Elt.BitWidth == 64)
        return Type::getDoubleTy(Ty->getContext());
    }
    break;
  }
  return Ty;
}

/// (Roadmap H101j) Name prefix `SPIRVToLLVMPatterns.cpp`'s own
/// `getTightVectorArrayType` wraps its tight-substituted-vector marker
/// struct in (mirrored there as `kTightVectorMarkerName`) -- kept as a
/// single shared literal (duplicated, not included from a common header,
/// since these two files belong to different, independently-linked
/// components with no existing shared-header precedent for this small a
/// constant) so a rename of one side is caught by the other's own tests
/// failing to recognize the marker at all, rather than silently
/// mismatching.
constexpr StringLiteral TightVectorMarkerName = "feme.tight_vector";

/// If \p Ty is one of `SPIRVToLLVMPatterns.cpp`'s own tight-vector marker
/// structs -- wrapping a matrix column, or an array-of-vectors element,
/// that member's own declared offset could only be reproduced by
/// substituting a tightly-packed `array<M x Scalar>` for what would
/// otherwise be a `vector<M x Scalar>` -- returns that inner array;
/// otherwise returns null. Bit-for-bit, a tight-substituted
/// `array<M x Scalar>` is indistinguishable from a genuinely-declared,
/// directly-authored multi-dimensional scalar array (e.g.
/// `dEQP-VK.transform_feedback.fuzz.2_level_array.float`'s own `float
/// xs[2][2]`, which needs the *opposite* row/component classification --
/// each dimension its own row, never a component axis) -- `DataLayout`
/// reports identical size/alignment for both, so this marker is the only
/// positive, unambiguous signal available to tell the two apart.
///
/// (Roadmap L290) `SPIRVToLLVMPatterns.cpp`'s own
/// `getOrCreateTightVectorMarkerStruct` may bake a second, always-ignored
/// trailing `array<N x i8>` padding member into the struct's own body
/// (used for an array-of-vectors element whose declared `ArrayStride` is
/// wider than the vector's own tight natural size) -- member 0 is always
/// the real tight array in either shape, so this accepts a one- or
/// two-member body, always returning member 0.
Type *getTightVectorMarkerInnerType(Type *Ty) {
  auto *ST = dyn_cast<StructType>(Ty);
  if (!ST || ST->getNumElements() == 0 || ST->getNumElements() > 2 ||
      !ST->hasName() || !ST->getName().starts_with(TightVectorMarkerName))
    return nullptr;
  return ST->getElementType(0);
}

/// Peels a single-member `StructType` down to its one member's own type,
/// repeatedly. glslang wraps a `varying`-block *member* -- even a single
/// scalar/vector/matrix one -- in an outer one-member struct at the SPIR-V
/// level (`dEQP-VK.glsl.linkage.varying.struct.*`'s own shape: `{ [4 x <2 x
/// float>] }` for a `mat4x2` member, confirmed by inspecting the imported
/// global's LLVM type directly), the same "aggregate" half of this
/// milestone's "matrix/aggregate stage IO" bucket the plain-matrix
/// (`ArrayType`) handling above does not by itself cover. A struct with
/// more than one member has no single well-defined row/component shape and
/// is left alone (returned as-is, to fail exactly as before this change).
///
/// (Roadmap H101j) Deliberately does *not* peel through a tight-vector
/// marker struct (see `getTightVectorMarkerInnerType` above) the same
/// generic way: unlike an ordinary single-member wrapper, a marker's own
/// member needs special (component-axis, not row-axis) handling by this
/// function's own callers, which must be able to tell "the type I have
/// left is a marker" apart from "the type I have left is some other
/// single-member struct" -- impossible if this already silently unwrapped
/// it first.
Type *peelSingleMemberStruct(Type *Ty) {
  while (auto *ST = dyn_cast<StructType>(Ty)) {
    if (ST->getNumElements() != 1 || getTightVectorMarkerInnerType(ST))
      break;
    Ty = ST->getElementType(0);
  }
  return Ty;
}

/// The per-row (a matrix's per-column, or a plain scalar/vector's own)
/// shape of a stage-IO variable's value type: its scalar element type and
/// how many of them make up one row. A plain scalar or `FixedVectorType`
/// has exactly one row (\p RowCount left at 1); an `ArrayType` -- the shape
/// SPIRVToLLVM's `spirv.MatrixType` conversion produces (see
/// SPIRVToLLVMPatterns.cpp's "MLIR upstream has no `spirv.MatrixType`"
/// comment: a matrix becomes `!llvm.array<Columns x VectorType>|scalar>`)
/// -- has one row per array element, each row itself a scalar or vector.
/// (Roadmap H101b) Single-member struct and array wrappers are peeled off
/// in alternation, multiplying \p RowCount at each array level, until a
/// genuine scalar/vector leaf is reached -- not just once each, as before
/// this milestone. This matters for a genuine *array-of-block-instances*
/// whose one member is itself a matrix (e.g. `layout(...) out Block {
/// mat4 var; } block[3];`, GLSL's syntax for 3 independently-captured XFB
/// streams): its LLVM shape is `[3 x { [4 x <4 x float>] }]`, an
/// `ArrayType` of a single-member `StructType` of *another* `ArrayType` --
/// peeling only one of each level left the inner matrix's own `[4 x <4 x
/// float>]` unresolved (returned as a bogus, unrepresentable "scalar"
/// type with `ComponentCount=1`), silently under-sizing this element's
/// storage relative to what the compiled stores it decomposes into
/// actually write -- a `double free or corruption` heap-overflow this
/// milestone's own regression sweep newly exposed. Treating the 3
/// instances and the matrix's own 4 columns as one flat, 12-row element
/// (rather than a nested 3-of-4 shape) matches the back-to-back row-
/// packing already assumed by `resolveOffsetWithinElement`'s own byte-
/// offset arithmetic and `captureTransformFeedback`'s row loop.
struct StageIORowShape {
  Type *Scalar;
  unsigned ComponentCount;
  unsigned RowCount;
};

StageIORowShape getStageIORowShape(Type *ValueTy) {
  uint64_t RowCount = 1;
  Type *PerRowTy = ValueTy;
  while (true) {
    Type *Peeled = peelSingleMemberStruct(PerRowTy);
    // (Roadmap H101j) `SPIRVToLLVMPatterns.cpp`'s
    // `convertOffsetStructTypeIgnoringDecorations` may substitute a
    // struct member's own matrix-column or array-of-vectors element with
    // a "tight" `array<M x Scalar>` in place of the ordinary
    // `vector<M x Scalar>` (see its own "tight vector" retry comment),
    // whenever the ABI-aligned real vector's own placement can't
    // reproduce the member's real, tightly-packed declared offset -- e.g.
    // a `mat3x4` member becomes `[3 x Marker<[4 x float]>]` rather than
    // `[3 x <4 x float>]`. `getTightVectorMarkerInnerType` recognizes this
    // positively (rather than guessing from a bare `[4 x float]`'s own
    // position, which cannot be told apart from a genuinely-declared,
    // directly-authored multi-dimensional scalar array -- see that
    // function's own comment) -- treat the marked inner array's own
    // element count as this row's component axis, exactly like a
    // `FixedVectorType` below.
    if (Type *Inner = getTightVectorMarkerInnerType(Peeled)) {
      auto *ArrTy = cast<ArrayType>(Inner);
      return {ArrTy->getElementType(),
              static_cast<unsigned>(ArrTy->getNumElements()),
              static_cast<unsigned>(RowCount)};
    }
    if (auto *ArrTy = dyn_cast<ArrayType>(Peeled)) {
      RowCount *= ArrTy->getNumElements();
      PerRowTy = ArrTy->getElementType();
      continue;
    }
    PerRowTy = Peeled;
    break;
  }
  if (auto *VecTy = dyn_cast<FixedVectorType>(PerRowTy))
    return {VecTy->getElementType(), VecTy->getNumElements(),
            static_cast<unsigned>(RowCount)};
  return {PerRowTy, /*ComponentCount=*/1, static_cast<unsigned>(RowCount)};
}

/// (Roadmap H101t) Whether \p Ty is a genuine multi-member nested struct
/// -- one whose own real members (e.g. `all_unordered_and_instance_array
/// .2`'s own `!spirv.struct<(mat3x3 [RelaxedPrecision], vector<4xsi32>)>`
/// nested-struct member, which H101s's own `getTightNestedStructType`
/// legalizes to a genuine two-member LLVM struct) `getStageIORowShape`
/// cannot represent as one `SignatureElement`: unlike a matrix/array's
/// own single, uniformly-typed row axis, two distinct real members can
/// have two distinct scalar types (here, a matrix's own `float` rows
/// alongside a vector's own `sint32` row), which `SignatureElement`'s
/// single `ComponentType`/`BitWidth` pair has no room for. Excludes a
/// single-member wrapper (already peeled transparently by
/// `peelSingleMemberStruct`) and a tight-vector marker struct (which
/// `getStageIORowShape` already recognizes positively as a row's own
/// component axis, not a genuine aggregate of independent members).
/// (Roadmap H115) Recurses through any outer `ArrayType` wrapping (e.g.
/// `S blockSa[2];`, an *array* of a genuine multi-member nested struct --
/// as opposed to a lone instance) so this array-of-struct shape is
/// recognized exactly like a lone instance is, everywhere this function
/// already gates "does this member need per-leaf `SignatureElement`
/// expansion instead of one flat, opaque row": `getStageIORowShape`
/// cannot represent a multi-member struct's own leaves as one row
/// regardless of how many array dimensions wrap it, and previously
/// silently mis-collapsed it into one bogus row (mixing every leaf's own
/// distinct scalar type and every array element's own store onto one
/// shared `ElementID`) instead of ever reaching the per-leaf expansion
/// path below.
bool isGenuineMultiMemberNestedStruct(Type *Ty) {
  if (auto *ArrTy = dyn_cast<ArrayType>(Ty))
    return isGenuineMultiMemberNestedStruct(ArrTy->getElementType());
  auto *ST = dyn_cast<StructType>(Ty);
  return ST && ST->getNumElements() > 1 && !getTightVectorMarkerInnerType(ST);
}

/// (Roadmap H101t) The total number of `Location`-consuming rows \p Ty
/// occupies, recursing into any genuine multi-member nested struct (see
/// `isGenuineMultiMemberNestedStruct` above) to sum each of its own real
/// members' own row counts, rather than `getStageIORowShape`'s own
/// single-element answer of 1 (which silently treats the whole nested
/// struct as if it were one opaque, un-decomposed scalar row) -- the
/// same per-member `Location` bookkeeping `addStageIOStructMembers`
/// below performs when it actually emits one `SignatureElement` per
/// leaf, kept in its own function so the first (declared-order,
/// `Location`-computing) `addElements` pass can call it before any
/// `SignatureElement` actually exists yet.
/// (Roadmap L105) Whether \p FieldTy is a synthetic byte-array padding
/// field `layOutStructIfOffsetsMatch` (SPIRVToLLVMPatterns.cpp) may
/// insert between (or before) a non-`Offset`-decorated stage-IO struct's
/// own real, SPIR-V-declared members, to materialize a natural-alignment
/// gap explicitly (see L103's own closing writeup) -- recognized by
/// shape (`[N x i8]`, an array of 8-bit integers) exactly like the
/// original, leading-pad-only special case this generalizes: a real
/// stage-IO member's own GLSL/HLSL-visible type (a scalar, vector,
/// matrix, or struct thereof) is never itself a raw byte array, so this
/// shape unambiguously identifies a synthetic pad rather than a real
/// declared member.
bool isStageIOPadField(Type *FieldTy) {
  auto *ArrTy = dyn_cast<ArrayType>(FieldTy);
  return ArrTy && ArrTy->getElementType()->isIntegerTy(8);
}

uint32_t getStageIOFlattenedRowCount(Type *Ty) {
  if (!isGenuineMultiMemberNestedStruct(Ty))
    return getStageIORowShape(Ty).RowCount;
  // (Roadmap H115) An array of a genuine multi-member nested struct
  // folds its own array dimension into the total the same way an
  // ordinary scalar/vector member's own outer array dimension already
  // does (see `getStageIORowShape`'s own array-peeling loop): each of
  // the \p Ty array's own instances contributes its element type's own
  // (recursively computed) flattened row count.
  if (auto *ArrTy = dyn_cast<ArrayType>(Ty))
    return static_cast<uint32_t>(ArrTy->getNumElements()) *
           getStageIOFlattenedRowCount(ArrTy->getElementType());
  uint32_t Total = 0;
  for (Type *FieldTy : cast<StructType>(Ty)->elements()) {
    // (Roadmap L105) Skip a synthetic alignment-gap pad field the same
    // way `addStageIOStructMembers` does -- a genuine multi-member
    // nested struct's own natural-alignment gap needs the identical
    // treatment as a top-level block's.
    if (isStageIOPadField(FieldTy))
      continue;
    Total += getStageIOFlattenedRowCount(FieldTy);
  }
  return Total;
}

/// (Roadmap H101t) The number of leaf `SignatureElement`s (and thus the
/// number of consecutive `ElementIDs[GV]` entries) \p Ty contributes as a
/// stage-IO block member, recursing into any genuine multi-member nested
/// struct (see `isGenuineMultiMemberNestedStruct` above) to sum each of
/// its own real members' own leaf counts, rather than the always-1 answer
/// every other member shape has. `resolveOffsetWithinElement` uses this
/// to walk a block's own physical fields and find the right starting
/// index into its `IDs` for a given physical field, now that a genuine
/// multi-member nested-struct field can contribute more than one
/// `ElementID` (unlike every other field, which still contributes
/// exactly one).
uint32_t getStageIOLeafElementCount(Type *Ty) {
  if (!isGenuineMultiMemberNestedStruct(Ty))
    return 1;
  // (Roadmap H115) An array of a genuine multi-member nested struct
  // contributes exactly as many leaf `SignatureElement`s as a lone
  // instance would -- the array dimension is folded into each leaf's
  // own `RowCount` (see `getStageIOFlattenedRowCount` above), not
  // multiplied into the leaf *count*.
  if (auto *ArrTy = dyn_cast<ArrayType>(Ty))
    return getStageIOLeafElementCount(ArrTy->getElementType());
  uint32_t Total = 0;
  for (Type *FieldTy : cast<StructType>(Ty)->elements()) {
    // (Roadmap L105) See `getStageIOFlattenedRowCount`'s own identical
    // pad-skip above.
    if (isStageIOPadField(FieldTy))
      continue;
    Total += getStageIOLeafElementCount(FieldTy);
  }
  return Total;
}

/// (Roadmap H101t) Decomposes a genuine multi-member nested-struct
/// stage-IO member (see `isGenuineMultiMemberNestedStruct` above) into
/// one `AddElement` call per leaf field, recursing into any
/// further-nested genuine multi-member struct. Mirrors GLSL's own
/// implicit block layout rule for a nested struct member that carries no
/// `Offset` decoration of its own (case `.2`'s own repro shape has
/// none): each real member gets the next sequential `Location` (one per
/// row, exactly like `TakeBlockPath`'s own top-level per-member loop
/// already computes via `RowCount`), and its own `XfbOffset` is
/// \p BaseD's own `XfbOffset` plus this field's byte offset within
/// \p ST, read from \p DL since there is no explicit per-member `Offset`
/// decoration to read instead -- exactly the byte position H101s's own
/// tight-vector substitution inside \p ST was designed to make match a
/// real SPIR-V-declared layout. \p NextLocation is threaded through (not
/// recomputed locally) so a struct with more than one genuine
/// multi-member nested-struct field in a row still assigns strictly
/// increasing `Location`s across all of them.
///
/// (Roadmap H115) \p Ty may also be an *array* of a genuine multi-member
/// nested struct (e.g. `S blockSa[2];`) rather than a lone instance: each
/// leaf field emitted for one array instance is re-wrapped in the same
/// outer array dimension before being handed to \p AddElement, so
/// `addElement`'s own `getStageIORowShape` call folds this array
/// dimension into that leaf's `RowCount` the same way it already folds
/// an ordinary scalar/vector member's own outer array dimension --
/// rather than the whole array-of-struct collapsing onto one bogus,
/// opaque row (mixing every leaf's own distinct type and every array
/// instance's own store onto a single shared `ElementID`).
/// \p NextLocation is corrected for the array multiplier once the
/// single-instance recursive pass completes, so a following sibling
/// member still gets a `Location` past every row this array-of-struct
/// member actually spans.
void addStageIOStructMembers(
    function_ref<void(GlobalVariable *, unsigned,
                      const ParsedSPIRVDecorations &, Type *)>
        AddElement,
    GlobalVariable *GV, unsigned AddrSpace,
    const ParsedSPIRVDecorations &BaseD, Type *Ty,
    const DataLayout &DL, uint32_t &NextLocation) {
  if (auto *ArrTy = dyn_cast<ArrayType>(Ty)) {
    uint32_t LocationBeforeInstance = NextLocation;
    auto WrappedAddElement = [&](GlobalVariable *WrappedGV,
                                 unsigned WrappedAddrSpace,
                                 const ParsedSPIRVDecorations &WrappedD,
                                 Type *FieldTy) {
      // The innermost array of structs fixes the per-instance layout;
      // every outer level is contiguous multiples of the same struct.
      ParsedSPIRVDecorations InstanceD = WrappedD;
      if (InstanceD.XfbOffset && InstanceD.XfbInstanceRows == 0) {
        InstanceD.XfbInstanceRows = getStageIOFlattenedRowCount(FieldTy);
        InstanceD.XfbInstanceStride = static_cast<uint32_t>(
            DL.getTypeAllocSize(ArrTy->getElementType()).getFixedValue());
      }
      AddElement(WrappedGV, WrappedAddrSpace, InstanceD,
                ArrayType::get(FieldTy, ArrTy->getNumElements()));
    };
    addStageIOStructMembers(WrappedAddElement, GV, AddrSpace, BaseD,
                            ArrTy->getElementType(), DL, NextLocation);
    uint32_t PerInstanceLocationSpan = NextLocation - LocationBeforeInstance;
    NextLocation = LocationBeforeInstance +
                   PerInstanceLocationSpan *
                       static_cast<uint32_t>(ArrTy->getNumElements());
    return;
  }
  auto *ST = cast<StructType>(Ty);
  const StructLayout *SL = DL.getStructLayout(ST);
  for (unsigned I = 0, E = ST->getNumElements(); I != E; ++I) {
    Type *FieldTy = ST->getElementType(I);
    // (Roadmap L105) Skip any synthetic `[N x i8]` pad field
    // `layOutStructIfOffsetsMatch` (SPIRVToLLVMPatterns.cpp) may have
    // inserted to materialize a natural-alignment gap -- this loop walks
    // \p ST's own *physical* LLVM fields directly (a loose, non-`Block`-
    // decorated struct-typed stage-IO variable carries no per-member
    // `feme.spirv.MemberDecorations` metadata to cross-check against, so
    // there is no declared-member-count to detect a pad by comparison,
    // unlike `TakeBlockPath`'s own `NonPadPhysicalIndices`), so a pad
    // left unskipped here becomes its own spurious `SignatureElement`
    // (this function's identical-root-cause sibling to L105's own
    // `TakeBlockPath`/`resolveOffsetWithinElement` fixes).
    if (isStageIOPadField(FieldTy))
      continue;
    if (isGenuineMultiMemberNestedStruct(FieldTy)) {
      addStageIOStructMembers(AddElement, GV, AddrSpace, BaseD, FieldTy, DL,
                              NextLocation);
      continue;
    }
    ParsedSPIRVDecorations FieldD = BaseD;
    FieldD.Location = NextLocation;
    FieldD.XfbOffset =
        BaseD.XfbOffset.value_or(0) + SL->getElementOffset(I);
    AddElement(GV, AddrSpace, FieldD, FieldTy);
    NextLocation += getStageIOFlattenedRowCount(FieldTy);
  }
}

/// (Roadmap H6i) Whether \p GV is a task entry's own bounded payload
/// variable: address space 14, the FeMe-only convention
/// `TaskPayloadGlobalVariablePattern`
/// (feme/lib/Conversion/SPIRVToLLVM/SPIRVToLLVMPatterns.cpp) converts a
/// `TaskPayloadWorkgroupEXT`-storage-class `spirv.GlobalVariable` to
/// (roadmap H6h) -- unlike `isSPIRVStageIOGlobal`'s `Input`/`Output`
/// globals, this carries no `!spirv.Decorations`/
/// `!feme.spirv.MemberDecorations` metadata of its own (it is raw,
/// task-defined memory, not a signature element), so address space alone
/// identifies it.
bool isTaskPayloadGlobal(const GlobalVariable *GV) {
  return GV && GV->getAddressSpace() == 14;
}

/// (Roadmap L39) The load-side mirror of `storeTaskPayloadValue` just
/// below: decomposes a task-payload read's own \p Ty into one scalar
/// `feme.stage.task.payload.load` per (struct member, array index, vector
/// lane), rebuilt with `insertvalue`/`insertelement` -- the same shape
/// `loadStageIOValue` already decomposes an ordinary stage-IO element
/// into, but addressed by a plain byte \p Offset (via \p DL) rather than
/// (ElementID, Row, Component), since a task payload carries no signature
/// element of its own. A task-payload load's/store's value previously
/// reached `feme.stage.task.payload.load`/`.store` with its real,
/// possibly-aggregate SPIR-V-derived type wrapped verbatim (unlike an
/// ordinary stage-IO access, which is always pre-decomposed to a scalar
/// leaf before reaching any `feme.stage.*` call) -- a shape
/// `feme::cpu::SIMDizePass`'s own generic per-lane widening was never
/// designed to accept (its `FunctionWidener::getWidened` asserts against
/// a vector-typed operand). Decomposing here, at the same boundary every
/// other stage-IO access is already decomposed at, keeps every
/// `feme.stage.*` call's own operand/result scalar-only -- the invariant
/// `feme::cpu::SIMDize.cpp`'s widening is designed around -- rather than
/// teaching that pass to special-case a vector-typed payload operand.
///
/// (Roadmap L47) \p Offset is a `Value*` (always `i32`) rather than a
/// plain `uint64_t`: a task/mesh payload's own array member can be
/// addressed by a genuinely dynamic per-invocation index (e.g.
/// `payload.branch[gl_LocalInvocationIndex]`, see
/// `getTaskPayloadDynamicOffsetAccess` below), not just the
/// compile-time-constant offset every caller before this row ever passed.
/// Every recursive add below goes through `IRBuilder`'s own constant
/// folder, so a genuinely constant \p Offset (the overwhelmingly common
/// case) still folds down to a single `ConstantInt` at each step, exactly
/// as if this were still plain `uint64_t` arithmetic -- only a real
/// dynamic \p Offset actually emits an `add` instruction.
llvm::Value *loadTaskPayloadValue(IRBuilderBase &B, Type *Ty, Value *Offset,
                                  const DataLayout &DL) {
  if (auto *ST = dyn_cast<StructType>(Ty)) {
    const StructLayout *SL = DL.getStructLayout(ST);
    Value *New = PoisonValue::get(ST);
    for (unsigned I = 0, E = ST->getNumElements(); I != E; ++I) {
      Value *MemberOffset =
          B.CreateAdd(Offset, B.getInt32(SL->getElementOffset(I)));
      Value *MemberVal =
          loadTaskPayloadValue(B, ST->getElementType(I), MemberOffset, DL);
      New = B.CreateInsertValue(New, MemberVal, I);
    }
    return New;
  }
  if (auto *ArrTy = dyn_cast<ArrayType>(Ty)) {
    uint64_t ElemSize = DL.getTypeAllocSize(ArrTy->getElementType());
    Value *New = PoisonValue::get(ArrTy);
    for (unsigned I = 0, E = ArrTy->getNumElements(); I != E; ++I) {
      Value *ElemOffset = B.CreateAdd(Offset, B.getInt32(I * ElemSize));
      Value *ElemVal =
          loadTaskPayloadValue(B, ArrTy->getElementType(), ElemOffset, DL);
      New = B.CreateInsertValue(New, ElemVal, I);
    }
    return New;
  }
  if (auto *VecTy = dyn_cast<FixedVectorType>(Ty)) {
    uint64_t ElemSize = DL.getTypeAllocSize(VecTy->getElementType());
    Value *New = PoisonValue::get(VecTy);
    for (unsigned I = 0, E = VecTy->getNumElements(); I != E; ++I) {
      Value *ElemOffset = B.CreateAdd(Offset, B.getInt32(I * ElemSize));
      Value *ElemVal =
          loadTaskPayloadValue(B, VecTy->getElementType(), ElemOffset, DL);
      New = B.CreateInsertElement(New, ElemVal, I);
    }
    return New;
  }
  return createStageTaskPayloadLoad(B, Ty, Offset);
}

/// (Roadmap L39) The store-side mirror of `loadTaskPayloadValue` above:
/// decomposes \p Val (of type \p Ty) into one scalar
/// `feme.stage.task.payload.store` per (struct member, array index,
/// vector lane), the same recursion in reverse (`extractvalue`/
/// `extractelement` instead of `insertvalue`/`insertelement`), addressed
/// by a plain byte \p Offset rather than (ElementID, Row, Component). See
/// `loadTaskPayloadValue`'s own comment for why this decomposition
/// happens here rather than in `feme::cpu::SIMDize.cpp`. (Roadmap L47)
/// \p Offset is a `Value*` for the same reason `loadTaskPayloadValue`'s
/// own \p Offset is -- see its comment.
void storeTaskPayloadValue(IRBuilderBase &B, Value *Val, Type *Ty,
                           Value *Offset, const DataLayout &DL) {
  if (auto *ST = dyn_cast<StructType>(Ty)) {
    const StructLayout *SL = DL.getStructLayout(ST);
    for (unsigned I = 0, E = ST->getNumElements(); I != E; ++I) {
      Value *MemberOffset =
          B.CreateAdd(Offset, B.getInt32(SL->getElementOffset(I)));
      storeTaskPayloadValue(B, B.CreateExtractValue(Val, I),
                            ST->getElementType(I), MemberOffset, DL);
    }
    return;
  }
  if (auto *ArrTy = dyn_cast<ArrayType>(Ty)) {
    uint64_t ElemSize = DL.getTypeAllocSize(ArrTy->getElementType());
    for (unsigned I = 0, E = ArrTy->getNumElements(); I != E; ++I) {
      Value *ElemOffset = B.CreateAdd(Offset, B.getInt32(I * ElemSize));
      storeTaskPayloadValue(B, B.CreateExtractValue(Val, I),
                            ArrTy->getElementType(), ElemOffset, DL);
    }
    return;
  }
  if (auto *VecTy = dyn_cast<FixedVectorType>(Ty)) {
    uint64_t ElemSize = DL.getTypeAllocSize(VecTy->getElementType());
    for (unsigned I = 0, E = VecTy->getNumElements(); I != E; ++I) {
      Value *ElemOffset = B.CreateAdd(Offset, B.getInt32(I * ElemSize));
      storeTaskPayloadValue(B, B.CreateExtractElement(Val, I),
                            VecTy->getElementType(), ElemOffset, DL);
    }
    return;
  }
  createStageTaskPayloadStore(B, Offset, Val);
}

/// Rewrites every access through \p Ptr, a pointer to a DXIL payload at
/// byte \p Offset, into `feme.stage.task.payload.*` ops. An amplification
/// entry's payload is a groupshared global and a mesh entry's is the
/// GetMeshPayload result; neither has a signature element. Returns false
/// on an access shape it cannot address; \p Dead collects the rewritten
/// instructions, users first.
bool lowerDXILPayloadAccess(Value *Ptr, Value *Offset, const DataLayout &DL,
                            SmallVectorImpl<Instruction *> &Dead) {
  for (User *U : make_early_inc_range(Ptr->users())) {
    if (auto *GEP = dyn_cast<GEPOperator>(U)) {
      auto *Inst = dyn_cast<Instruction>(U);
      auto *ConstOffset = dyn_cast<Constant>(Offset);
      if (!Inst && !ConstOffset)
        return false;
      LLVMContext &Ctx = Ptr->getContext();
      IRBuilder<> B(Ctx);
      if (Inst)
        B.SetInsertPoint(Inst);
      Value *Next = Offset;
      for (gep_type_iterator GTI = gep_type_begin(GEP), E = gep_type_end(GEP);
           GTI != E; ++GTI) {
        Value *Idx = GTI.getOperand();
        if (StructType *ST = GTI.getStructTypeOrNull()) {
          uint64_t Field = cast<ConstantInt>(Idx)->getZExtValue();
          Next = B.CreateAdd(
              Next,
              B.getInt32(DL.getStructLayout(ST)->getElementOffset(Field)));
          continue;
        }
        uint64_t Size = GTI.getSequentialElementStride(DL);
        if (auto *CI = dyn_cast<ConstantInt>(Idx)) {
          Next = B.CreateAdd(Next, B.getInt32(CI->getSExtValue() * Size));
          continue;
        }
        if (!Inst)
          return false;
        Next = B.CreateAdd(Next,
                           B.CreateMul(B.CreateSExtOrTrunc(Idx, B.getInt32Ty()),
                                       B.getInt32(Size)));
      }
      if (!lowerDXILPayloadAccess(U, Next, DL, Dead))
        return false;
      if (Inst)
        Dead.push_back(Inst);
      continue;
    }
    if (isa<BitCastOperator>(U) || isa<AddrSpaceCastOperator>(U)) {
      if (!lowerDXILPayloadAccess(U, Offset, DL, Dead))
        return false;
      if (auto *Inst = dyn_cast<Instruction>(U))
        Dead.push_back(Inst);
      continue;
    }
    auto *I = dyn_cast<Instruction>(U);
    if (!I)
      return false;
    IRBuilder<> B(I);
    if (auto *LI = dyn_cast<LoadInst>(I)) {
      LI->replaceAllUsesWith(
          loadTaskPayloadValue(B, LI->getType(), Offset, DL));
    } else if (auto *SI = dyn_cast<StoreInst>(I)) {
      if (SI->getPointerOperand() != Ptr)
        return false;
      Value *Val = SI->getValueOperand();
      storeTaskPayloadValue(B, Val, Val->getType(), Offset, DL);
    } else if (auto *RMW = dyn_cast<AtomicRMWInst>(I)) {
      RMW->replaceAllUsesWith(createStageTaskPayloadAtomicRMW(
          B, Offset, RMW->getOperation(), RMW->getValOperand()));
    } else if (auto *CX = dyn_cast<AtomicCmpXchgInst>(I)) {
      Value *Old = createStageTaskPayloadAtomicCmpXchg(
          B, Offset, CX->getCompareOperand(), CX->getNewValOperand());
      Value *Pair =
          B.CreateInsertValue(PoisonValue::get(CX->getType()), Old, 0);
      Pair = B.CreateInsertValue(
          Pair, B.CreateICmpEQ(Old, CX->getCompareOperand()), 1);
      CX->replaceAllUsesWith(Pair);
    } else if (auto *Call = dyn_cast<CallInst>(I);
               Call && Call->getCalledFunction() &&
               Call->getCalledFunction()->getName().starts_with(
                   "dx.op.dispatchMesh")) {
      continue;
    } else {
      return false;
    }
    Dead.push_back(I);
  }
  return true;
}

/// Retargets a DXIL amplification/mesh entry's payload accesses (see
/// `lowerDXILPayloadAccess`) and drops the replaced pointer sources.
bool canonicalizeDXILPayload(Function &F, ShaderStage Stage) {
  const DataLayout &DL = F.getDataLayout();
  SmallVector<Value *, 2> Roots;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    Function *Callee = CI ? CI->getCalledFunction() : nullptr;
    if (!Callee || !Callee->getName().starts_with("dx.op."))
      continue;
    std::optional<uint64_t> Op =
        CI->arg_size() ? getConstInt(CI->getArgOperand(0)) : std::nullopt;
    if (Stage == ShaderStage::Mesh && Op == 170) // GetMeshPayload
      Roots.push_back(CI);
    else if (Stage == ShaderStage::Amplification && Op == 173 &&
             CI->arg_size() == 5) // DispatchMesh
      if (auto *GV = dyn_cast<GlobalVariable>(
              CI->getArgOperand(4)->stripPointerCasts()))
        if (!is_contained(Roots, GV))
          Roots.push_back(GV);
  }
  bool Changed = false;
  for (Value *Root : Roots) {
    SmallVector<Instruction *, 16> Dead;
    if (auto *GV = dyn_cast<GlobalVariable>(Root))
      convertUsersOfConstantsToInstructions(GV, &F);
    if (!lowerDXILPayloadAccess(
            Root, ConstantInt::get(Type::getInt32Ty(F.getContext()), 0), DL,
            Dead)) {
      F.getContext().emitError("feme-canonicalize-stage: unsupported DXIL "
                               "payload access");
      return Changed;
    }
    for (Instruction *I : Dead)
      I->replaceAllUsesWith(PoisonValue::get(I->getType()));
    for (Instruction *I : Dead)
      I->eraseFromParent();
    if (auto *CI = dyn_cast<CallInst>(Root))
      CI->eraseFromParent();
    Changed = true;
  }
  return Changed;
}

/// (Roadmap H2e) Tracks, per (`ElementID`, `Row`, `Component`) leaf scalar
/// of an `Output`-direction stage-IO element, the shadow `AllocaInst` its
/// stores and read-back loads are redirected through. Unlike DXIL's
/// `storeOutput` (genuinely write-only), SPIR-V's `Output` storage class
/// permits reading back a value already written earlier in the same
/// invocation (e.g. a compound `gl_Position.x += 1.0`-shaped update), which
/// `feme.stage.input.load`/`.output.store`'s Input-vs-Output dichotomy has
/// no representation for. Routing both sides through an ordinary
/// `AllocaInst` instead -- one per leaf scalar, since that is the
/// granularity `loadStageIOValue`/`storeStageIOValue`'s own recursion
/// already decomposes every access to -- lets `PromoteMemToReg`
/// (`canonicalizeSPIRVStage`, once every instruction has been rewritten)
/// do the dominance-correct SSA construction a hand-rolled "last stored
/// value" forward walk could not: a read-back on one control-flow path may
/// not be dominated by a write on another, exactly the shape a compiler's
/// own `mem2reg` pass -- not a linear scan -- is built to resolve.
///
/// (Roadmap H7w) That per-leaf-scalar scheme only works when both `Row`
/// and `Component` are compile-time constants -- a distinct alloca per
/// (ElementID, Row, Component) triple, one per array element, is exactly
/// how a `gl_ClipDistance`/`gl_CullDistance`-shaped *constant*-indexed
/// write (e.g. a compile-time-unrolled loop) already gets handled. A
/// non-constant `Row` (a genuinely loop-carried array index) or a
/// non-constant `Component` (a genuinely loop-carried vector-lane index --
/// (Roadmap L138) `resolveStageIOAccess`'s doubly-dynamic-indexed-access
/// handling can produce one even when `Row` itself stays constant) has no
/// compile-time value to key such an alloca on, so it instead gets one
/// `[RowCount x 4]`-shaped array alloca per `ElementID`, GEP'd by whichever
/// of `Row`/`Component` is itself dynamic (or a plain constant index
/// otherwise) for both its read-back load and its store.
/// `llvm::isAllocaPromotable` does not accept a variable-index GEP into an
/// alloca, so this array alloca is deliberately left out of
/// `takeAllocas()`'s own list: `PromoteMemToReg` never sees it, and it
/// stays ordinary stack memory rather than being lifted to SSA registers
/// -- correct, if a little less optimized, and the only option a
/// genuinely dynamic index leaves open (mirroring how a real GPU driver's
/// own dynamically indexed local array likewise cannot live in
/// registers).
class ShadowValueMap {
public:
  /// \p SeedFromOutputLoad (roadmap L347): true only for a hull entry's
  /// patch-constant-phase function. That phase's own `Output`-direction
  /// elements are, structurally, always written later in *this* function
  /// too (`classifySPIRVElement` only ever returns `Output` here when
  /// `HasStoreInPhase` is set) -- but a genuine self-indexed read of the
  /// *same* element before that write (e.g. GLSL's `gl_out[gl_
  /// InvocationID].gl_Position.xy = ... + gl_out[gl_InvocationID].gl_
  /// Position.xy`) has no dominating store within this function's own
  /// clone to recover an SSA value from: `splitTessellationControlEntry`
  /// left the real pre-barrier write behind in the *other* (control-
  /// point) phase's clone. Left unseeded, `PromoteMemToReg` correctly (by
  /// plain SSA rules) synthesizes `undef` for that read, which is the
  /// exact poison/NaN root cause this flag fixes: seed every such scalar
  /// shadow alloca, once, right after it is first created, with this
  /// invocation's own already-committed value (`feme.stage.output.load`,
  /// reading back the same per-vertex storage the sibling `feme.stage.
  /// output.store` writes -- see `PatchConstantWrapper.cpp`'s own
  /// `lowerPatchConstantOutputLoad`). Unconditional and safe even when no
  /// real self-read exists for a given element: the later store this
  /// phase is guaranteed to perform just overwrites the seed, which
  /// `PromoteMemToReg` then folds away as a dead store with no surviving
  /// use, exactly as if it had never been seeded. Only the *scalar*
  /// (`ScalarAllocas`) path is seeded; the non-promotable
  /// `DynamicAllocas` fallback below is not (see this class's own
  /// `getOrCreate` comment on that gap).
  ShadowValueMap(Function &F, const EntrySignature &Sig,
                bool SeedFromOutputLoad = false)
      : F(F), Sig(Sig), SeedFromOutputLoad(SeedFromOutputLoad) {}

  Value *getOrCreate(uint32_t ElementID, Value *Row, Value *Component, Type *Ty,
                     IRBuilderBase &B) {
    auto *RowC = dyn_cast<ConstantInt>(Row);
    auto *ComponentC = dyn_cast<ConstantInt>(Component);
    if (RowC && ComponentC) {
      Key K{ElementID, RowC->getZExtValue(), ComponentC->getZExtValue()};
      AllocaInst *&Slot = ScalarAllocas[K];
      if (!Slot) {
        IRBuilder<> EntryBuilder(&F.getEntryBlock(),
                                 F.getEntryBlock().getFirstInsertionPt());
        Slot =
            EntryBuilder.CreateAlloca(Ty, nullptr, "feme.stage.output.shadow");
        if (SeedFromOutputLoad &&
            ElementID < Sig.Elements.size() &&
            Sig.Elements[ElementID].Direction == SignatureDirection::Output) {
          Value *Seed = createStageOutputLoad(
              EntryBuilder, Ty, ElementID, RowC, ComponentC,
              EntryBuilder.getInt32(0), "feme.stage.output.shadow.seed");
          EntryBuilder.CreateStore(Seed, Slot);
        }
      }
      return Slot;
    }

    // (Roadmap L138) At least one of `Row`/`Component` is a genuinely
    // dynamic (non-constant) index -- fall back to one `[RowCount x 4]`-
    // shaped array alloca per `ElementID` (4, not this element's own
    // narrower `ComponentCount`, since a `Component` value is always
    // absolute within its up-to-4-lane register -- see
    // `SignatureElement::FirstComponent`'s own comment -- and sizing by
    // the narrower `ComponentCount` would misindex a `Component`-packed
    // element whose own lanes don't start at register component 0), GEP'd
    // by both indices. Either index may itself be dynamic independently
    // of the other -- e.g. a constant `Row` with a dynamically selected
    // `Component` lane (a doubly-dynamic-indexed access whose dynamism
    // happens to land entirely on the component side), which the
    // previous `Row`-only dynamic scheme could not represent at all.
    AllocaInst *&Slot = DynamicAllocas[ElementID];
    if (!Slot) {
      uint32_t RowCount = ElementID < Sig.Elements.size()
                              ? Sig.Elements[ElementID].RowCount
                              : 1;
      IRBuilder<> EntryBuilder(&F.getEntryBlock(),
                               F.getEntryBlock().getFirstInsertionPt());
      Slot = EntryBuilder.CreateAlloca(
          ArrayType::get(ArrayType::get(Ty, 4), RowCount), nullptr,
          "feme.stage.output.shadow.dyn");
    }
    Value *RowIdx =
        RowC ? B.getInt32(static_cast<uint32_t>(RowC->getZExtValue())) : Row;
    Value *ComponentIdx =
        ComponentC ? B.getInt32(static_cast<uint32_t>(ComponentC->getZExtValue()))
                   : Component;
    return B.CreateInBoundsGEP(Slot->getAllocatedType(), Slot,
                               {B.getInt32(0), RowIdx, ComponentIdx});
  }

  bool empty() const { return ScalarAllocas.empty(); }

  /// Every promotable (constant-`Row`-and-`Component`) shadow alloca
  /// created so far, for `PromoteMemToReg` to convert to SSA form once
  /// every instruction has been rewritten. A dynamic array alloca (see
  /// this class's own comment) is never included: it is not promotable,
  /// and stays ordinary stack memory instead.
  SmallVector<AllocaInst *, 8> takeAllocas() const {
    SmallVector<AllocaInst *, 8> Result;
    for (const auto &KV : ScalarAllocas)
      Result.push_back(KV.second);
    return Result;
  }

private:
  using Key = std::tuple<uint32_t, uint64_t, uint64_t>;
  Function &F;
  const EntrySignature &Sig;
  bool SeedFromOutputLoad;
  DenseMap<Key, AllocaInst *> ScalarAllocas;
  DenseMap<uint32_t, AllocaInst *> DynamicAllocas;
};

/// Recursively loads \p Ty's value out of stage-IO element \p ElementID,
/// one scalar `feme.stage.input.load` at a time: a single-member struct is
/// peeled first (see `peelSingleMemberStruct`) and rebuilt with
/// `insertvalue`; an array (a matrix's columns) is loaded one `Row` per
/// element and rebuilt with `insertvalue`; a vector is loaded one
/// `Component` per element and rebuilt with `insertelement`; anything else
/// is one scalar load. Mirrors `getStageIORowShape`'s own type recursion.
/// (Roadmap H2e) When \p Shadow is non-null -- an `Output`-direction
/// element being read back -- the terminal scalar load reads that leaf's
/// own shadow alloca instead of emitting a (semantically wrong-direction)
/// `feme.stage.input.load`.
Value *loadStageIOValue(IRBuilderBase &B, Type *Ty, uint32_t ElementID,
                        Value *Row, Value *Component, Value *Zero,
                        const Twine &Name, ShadowValueMap *Shadow) {
  // (Roadmap L345) A tight-vector marker struct (see
  // `getTightVectorMarkerInnerType`) must decompose its inner array one
  // *component* at a time, exactly like an ordinary `FixedVectorType`
  // below -- not fall through to the generic single-member-struct peel
  // just below, which hands its inner `[N x Scalar]` array to the plain
  // `ArrayType` branch instead, decomposing it one *row* at a time. That
  // mismatched the `ComponentCount`/`RowCount` split `getStageIORowShape`
  // (which does recognize this marker) computes for the element this
  // value belongs to, so every row past the first silently addressed a
  // `Row` well outside the element's real `RowCount` -- out-of-bounds
  // relative to the buffer `buildStageStorage` sized for it (e.g. a
  // `mat4x3[OUTPUT_PATCH_SIZE]` patch array's per-row tight-vector column,
  // `getTightVectorMarkerInnerType`'s own `[3 x float]`, addressing up to
  // `Row * 3`-ish instead of 3 separate `Component`s of the same `Row`).
  if (Type *Inner = getTightVectorMarkerInnerType(Ty)) {
    auto *ArrTy = cast<ArrayType>(Inner);
    Value *InnerVal = PoisonValue::get(ArrTy);
    for (unsigned C = 0, CE = ArrTy->getNumElements(); C != CE; ++C) {
      Value *CombinedComponent =
          Component ? B.CreateAdd(Component, B.getInt32(C)) : B.getInt32(C);
      Value *Elt = loadStageIOValue(B, ArrTy->getElementType(), ElementID, Row,
                                    CombinedComponent, Zero, Name, Shadow);
      InnerVal = B.CreateInsertValue(InnerVal, Elt, C);
    }
    return B.CreateInsertValue(PoisonValue::get(Ty), InnerVal, 0);
  }
  if (auto *ST = dyn_cast<StructType>(Ty)) {
    if (ST->getNumElements() == 1) {
      Value *Inner = loadStageIOValue(B, ST->getElementType(0), ElementID, Row,
                                      Component, Zero, Name, Shadow);
      return B.CreateInsertValue(PoisonValue::get(ST), Inner, 0);
    }
  } else if (auto *ArrTy = dyn_cast<ArrayType>(Ty)) {
    Value *New = PoisonValue::get(ArrTy);
    unsigned RE = ArrTy->getNumElements();
    for (unsigned R = 0; R != RE; ++R) {
      // (Roadmap H101c) `Row` may already be a non-zero base when this
      // array is nested one level inside an outer one (GLSL's own "array
      // of block instances" syntax, `layout(...) out Block { mat4 var; }
      // block[3];`, reaches here with `Row` seeded to the outer instance
      // index, decomposing the matrix's own 4 columns on top of it) --
      // combine (`Row * RE + R`), rather than discard the incoming `Row`
      // outright the way overwriting it with a bare `B.getInt32(R)`
      // always did before, which silently collapsed every instance's own
      // inner rows onto the same absolute row 0..RE-1 regardless of which
      // instance was being written/read.
      Value *CombinedRow =
          Row ? B.CreateAdd(B.CreateMul(Row, B.getInt32(RE)), B.getInt32(R))
              : B.getInt32(R);
      Value *RowVal =
          loadStageIOValue(B, ArrTy->getElementType(), ElementID, CombinedRow,
                           Component, Zero, Name, Shadow);
      New = B.CreateInsertValue(New, RowVal, R);
    }
    return New;
  } else if (auto *VecTy = dyn_cast<FixedVectorType>(Ty)) {
    Value *New = PoisonValue::get(VecTy);
    for (unsigned C = 0, CE = VecTy->getNumElements(); C != CE; ++C) {
      // (Roadmap L94(h)) Combine (`Component + C`), rather than discard
      // an incoming non-zero base `Component` outright the way
      // overwriting it with a bare `B.getInt32(C)` always did before --
      // mirrors `CombinedRow`'s own fix just above for the analogous
      // array-nesting case. A whole-vector access at a non-zero
      // `FirstComponent` (SPIR-V's `Component` decoration) reaches here
      // with `Component` already seeded to that base (see
      // `resolveElementBaseComponent`), so decomposing it one component
      // at a time must still land on the variable's own real components,
      // not silently restart from 0.
      Value *CombinedComponent =
          Component ? B.CreateAdd(Component, B.getInt32(C)) : B.getInt32(C);
      Value *Elt = loadStageIOValue(B, VecTy->getElementType(), ElementID, Row,
                                    CombinedComponent, Zero, Name, Shadow);
      New = B.CreateInsertElement(New, Elt, C);
    }
    return New;
  }
  if (Shadow)
    return B.CreateLoad(
        Ty, Shadow->getOrCreate(ElementID, Row, Component, Ty, B), Name);
  // (Roadmap H6m, L201(a)) A `bool` (`i1`) or 16-bit integer leaf scalar
  // was canonicalized to a 32-bit element by `getComponentType` above, so
  // the `feme.stage.input.load` this element actually reads is
  // `i32`-typed; narrow the loaded value back down here, at the same
  // boundary, rather than leaving `Ty`'s two callers (the recursive cases
  // above and `resolveOffsetWithinElement`'s own single-scalar caller) to
  // each know about the widening.
  if (Ty->isIntegerTy(1) || Ty->isIntegerTy(16)) {
    Value *Wide = createStageInputLoad(B, B.getInt32Ty(), ElementID, Row,
                                       Component, Zero, Name);
    return B.CreateTrunc(Wide, Ty);
  }
  return createStageInputLoad(B, Ty, ElementID, Row, Component, Zero, Name);
}

/// The store-side mirror of `loadStageIOValue`: decomposes \p Val (of type
/// \p Ty) into one scalar `feme.stage.output.store` per (struct member,
/// row, component), the same recursion in reverse (`extractvalue`/
/// `extractelement` instead of `insertvalue`/`insertelement`). (Roadmap
/// H2e) When \p Shadow is non-null, each terminal scalar store also writes
/// through to that leaf's own shadow alloca, so a later read-back of the
/// same element (see `loadStageIOValue`) resolves to it. (Roadmap L206)
/// \p SignedInt16ElementIDs -- if \p ElementID is a member of it -- means
/// \p Ty's own terminal 16-bit-integer leaf scalar was originally a
/// genuinely signed `OpTypeInt 16 1`, so its own widen below must be
/// `sext`, not this function's own otherwise-unconditional `zext`.
void storeStageIOValue(IRBuilderBase &B, Value *Val, Type *Ty,
                       uint32_t ElementID, Value *Row, Value *Component,
                       Value *Zero, ShadowValueMap *Shadow,
                       const DenseSet<uint32_t> &SignedInt16ElementIDs) {
  // (Roadmap L345) See `loadStageIOValue`'s own mirrored comment: a
  // tight-vector marker struct's inner array must decompose one
  // *component* at a time, not fall through to the generic single-member
  // peel immediately below (which would hand it to the plain `ArrayType`
  // branch, decomposing it one *row* at a time instead -- out-of-bounds
  // `Row`-addressing relative to this element's real `RowCount`).
  if (Type *Inner = getTightVectorMarkerInnerType(Ty)) {
    auto *ArrTy = cast<ArrayType>(Inner);
    Value *InnerVal = B.CreateExtractValue(Val, 0);
    for (unsigned C = 0, CE = ArrTy->getNumElements(); C != CE; ++C) {
      Value *CombinedComponent =
          Component ? B.CreateAdd(Component, B.getInt32(C)) : B.getInt32(C);
      storeStageIOValue(B, B.CreateExtractValue(InnerVal, C),
                        ArrTy->getElementType(), ElementID, Row,
                        CombinedComponent, Zero, Shadow, SignedInt16ElementIDs);
    }
    return;
  }
  if (auto *ST = dyn_cast<StructType>(Ty)) {
    if (ST->getNumElements() == 1) {
      storeStageIOValue(B, B.CreateExtractValue(Val, 0), ST->getElementType(0),
                        ElementID, Row, Component, Zero, Shadow,
                        SignedInt16ElementIDs);
      return;
    }
  } else if (auto *ArrTy = dyn_cast<ArrayType>(Ty)) {
    unsigned RE = ArrTy->getNumElements();
    for (unsigned R = 0; R != RE; ++R) {
      // (Roadmap H101c) See `loadStageIOValue`'s own mirrored comment:
      // combine, rather than overwrite, an incoming non-zero base `Row`.
      Value *CombinedRow =
          Row ? B.CreateAdd(B.CreateMul(Row, B.getInt32(RE)), B.getInt32(R))
              : B.getInt32(R);
      storeStageIOValue(B, B.CreateExtractValue(Val, R),
                        ArrTy->getElementType(), ElementID, CombinedRow,
                        Component, Zero, Shadow, SignedInt16ElementIDs);
    }
    return;
  } else if (auto *VecTy = dyn_cast<FixedVectorType>(Ty)) {
    for (unsigned C = 0, CE = VecTy->getNumElements(); C != CE; ++C) {
      // (Roadmap L94(h)) See `loadStageIOValue`'s own mirrored comment:
      // combine, rather than overwrite, an incoming non-zero base
      // `Component`.
      Value *CombinedComponent =
          Component ? B.CreateAdd(Component, B.getInt32(C)) : B.getInt32(C);
      storeStageIOValue(B, B.CreateExtractElement(Val, C),
                        VecTy->getElementType(), ElementID, Row,
                        CombinedComponent, Zero, Shadow,
                        SignedInt16ElementIDs);
    }
    return;
  }
  // (Roadmap H6m, L201(a), L206) The store-side mirror of
  // `loadStageIOValue`'s own `i1`/16-bit-integer widening:
  // `getComponentType` canonicalized this leaf's element to a 32-bit
  // scalar, so the `feme.stage.output.store` this emits must widen \p Val
  // to match, not store the bare, narrower value `StageStorage` has no
  // addressable representation for. A `bool` (`i1`) always widens with
  // `zext` (a bit-preserving pad, not a numeric conversion) regardless of
  // its own "signedness" -- a 1-bit value's own 0/1 numeric convention
  // does not have one. A 16-bit integer, however, only round-trips
  // bit-exact through `readFragmentColorInt`'s own later, destination-
  // format-driven reinterpretation (see roadmap L206's own row) when its
  // widen matches its *true* SPIR-V-declared signedness -- `sext` for a
  // genuine `OpTypeInt 16 1` (per `SignedInt16ElementIDs`), `zext`
  // otherwise (`OpTypeInt 16 0`, i.e. every other, unsigned-or-signless,
  // 16-bit-integer element this function ever widens).
  bool IsSignedInt16 =
      Ty->isIntegerTy(16) && SignedInt16ElementIDs.contains(ElementID);
  Value *StoredVal = (Ty->isIntegerTy(1) || Ty->isIntegerTy(16))
                         ? (IsSignedInt16 ? B.CreateSExt(Val, B.getInt32Ty())
                                          : B.CreateZExt(Val, B.getInt32Ty()))
                         : Val;
  createStageOutputStore(B, ElementID, Row, Component, StoredVal, Zero);
  if (Shadow)
    B.CreateStore(Val, Shadow->getOrCreate(ElementID, Row, Component, Ty, B));
}

/// (Roadmap L94(h)) \p MemberIDs' own base `Component` (SPIR-V's
/// `Component` decoration, `SignatureElement::FirstComponent`), for a
/// whole-variable stage-IO access that carries no `Access->Component` of
/// its own (i.e. `resolveOffsetWithinElement`'s `ValueTy == ElemTy` case,
/// which never needs to peel into a sub-range and so never computes one).
/// Before this helper, every such access's `Component` operand defaulted
/// to a plain `Zero` regardless of the element's own `FirstComponent`,
/// silently addressing component 0 of `StageStorage` even for a
/// `Component`-packed variable declared to start at, say, component 2 --
/// this is a single-member (non-block) access only (a builtin interface
/// block's own per-member elements are never `Component`-packed), so
/// returns 0 for any multi-member \p MemberIDs.
uint32_t resolveElementBaseComponent(const EntrySignature &Sig,
                                     ArrayRef<uint32_t> MemberIDs) {
  if (MemberIDs.size() != 1)
    return 0;
  for (const SignatureElement &Elt : Sig.Elements)
    if (Elt.ElementID == MemberIDs[0])
      return Elt.FirstComponent;
  return 0;
}

/// (Roadmap H2d) The entry point into `loadStageIOValue`'s per-(struct
/// member, row, component) recursion for one stage-IO global: \p MemberIDs
/// holds one `ElementID` per struct member of a builtin interface block
/// (e.g. `gl_PerVertex`), or a single one for every other stage-IO global
/// (a plain scalar/vector/matrix/single-member-struct-wrapped value, still
/// one `SignatureElement`). An interface block's own outer struct layer is
/// unwrapped here, one level up from `loadStageIOValue`'s own recursion,
/// since each of its members routes through its own `ElementID` rather
/// than sharing the one `loadStageIOValue` alone would assume.
Value *loadStageIOBlockValue(IRBuilderBase &B, Type *Ty,
                             ArrayRef<uint32_t> MemberIDs, Value *Row,
                             Value *Component, Value *Zero, const Twine &Name,
                             ShadowValueMap *Shadow) {
  if (MemberIDs.size() == 1)
    return loadStageIOValue(B, Ty, MemberIDs[0], Row, Component, Zero, Name,
                            Shadow);
  auto *ST = cast<StructType>(Ty);
  Value *New = PoisonValue::get(ST);
  for (unsigned I = 0, E = MemberIDs.size(); I != E; ++I) {
    Value *MemberVal = loadStageIOValue(B, ST->getElementType(I), MemberIDs[I],
                                        Row, Component, Zero, Name, Shadow);
    New = B.CreateInsertValue(New, MemberVal, I);
  }
  return New;
}

/// The store-side mirror of `loadStageIOBlockValue`. (Roadmap L206) \p
/// SignedInt16ElementIDs is forwarded to `storeStageIOValue` unchanged --
/// see its own comment.
void storeStageIOBlockValue(IRBuilderBase &B, Value *Val, Type *Ty,
                            ArrayRef<uint32_t> MemberIDs, Value *Row,
                            Value *Component, Value *Zero,
                            ShadowValueMap *Shadow,
                            const DenseSet<uint32_t> &SignedInt16ElementIDs) {
  if (MemberIDs.size() == 1) {
    storeStageIOValue(B, Val, Ty, MemberIDs[0], Row, Component, Zero, Shadow,
                      SignedInt16ElementIDs);
    return;
  }
  auto *ST = cast<StructType>(Ty);
  for (unsigned I = 0, E = MemberIDs.size(); I != E; ++I)
    storeStageIOValue(B, B.CreateExtractValue(Val, I), ST->getElementType(I),
                      MemberIDs[I], Row, Component, Zero, Shadow,
                      SignedInt16ElementIDs);
}

/// (Roadmap L115(b)) Recognizes a `feme.spirv.interpolate_at_{centroid,
/// sample,offset}.*` marker call -- the placeholder
/// `GLInterpolateAt{Centroid,Sample,Offset}Pattern` (SPIRVToLLVMPatterns.cpp)
/// convert their own SPIR-V ops into, since this pass (not that one) is
/// where an `Interpolant` pointer operand actually resolves to an
/// `ElementID` -- returning which `StageOpKind` it stands in for, or
/// `std::nullopt` if \p CI is not one.
std::optional<StageOpKind> getSPIRVInterpolateAtMarkerKind(const CallInst &CI) {
  const Function *Callee = CI.getCalledFunction();
  if (!Callee)
    return std::nullopt;
  StringRef Name = Callee->getName();
  if (Name.starts_with("feme.spirv.interpolate_at_centroid."))
    return StageOpKind::InterpolateAtCentroid;
  if (Name.starts_with("feme.spirv.interpolate_at_sample."))
    return StageOpKind::InterpolateAtSample;
  if (Name.starts_with("feme.spirv.interpolate_at_offset."))
    return StageOpKind::InterpolateAtOffset;
  return std::nullopt;
}

/// Builds the real `feme.stage.interpolate.at.*` call(s) \p Kind stands
/// for, reading element \p ElementID's array/matrix row \p Row at base
/// component \p Component -- the pull-model-interpolation counterpart of
/// `loadStageIOValue`: decomposes a vector-typed \p Ty into one scalar
/// `feme::createStageInterpolateAt*` call per component (mirroring that
/// op's own per-component `feme. stage.*` convention -- see
/// `FragmentWrapper.cpp`'s `lowerFragmentInterpolateAt`, which expects
/// exactly this shape), rebuilt with `insertelement`. Unlike
/// `loadStageIOValue`'s full generality, no struct recursion is needed
/// here: SPIR-V restricts an `Interpolant`'s pointee to a scalar or vector
/// float (`SPIRV_ScalarOrVectorOf<SPIRV_Float>`), so \p Ty is always one
/// or the other -- but the `Interpolant` variable itself can still be an
/// array (e.g. `in vec2 v[2];`), which is exactly what \p Row addresses
/// (roadmap L138: this used to be dropped entirely, silently always
/// reading row 0 regardless of which array element the source
/// `InterpolateAt*` call actually indexed). \p ExtraOperand0/\p
/// ExtraOperand1 are `Kind`'s own extra operand(s) (unused for
/// `InterpolateAtCentroid`; `Sample` for `InterpolateAtSample`;
/// `OffsetX`/`OffsetY` for `InterpolateAtOffset`), forwarded unchanged to
/// every per-component leaf call.
Value *interpolateStageIOValue(IRBuilderBase &B, Type *Ty, StageOpKind Kind,
                               uint32_t ElementID, Value *Row, Value *Component,
                               Value *ExtraOperand0, Value *ExtraOperand1,
                               const Twine &Name) {
  auto BuildScalar = [&](Value *Comp) -> Value * {
    switch (Kind) {
    case StageOpKind::InterpolateAtCentroid:
      return createStageInterpolateAtCentroid(B, B.getFloatTy(), ElementID,
                                              Row, Comp);
    case StageOpKind::InterpolateAtSample:
      return createStageInterpolateAtSample(B, B.getFloatTy(), ElementID, Row,
                                            Comp, ExtraOperand0);
    case StageOpKind::InterpolateAtOffset:
      return createStageInterpolateAtOffset(B, B.getFloatTy(), ElementID, Row,
                                            Comp, ExtraOperand0,
                                            ExtraOperand1);
    default:
      llvm_unreachable("not an interpolate-at StageOpKind");
    }
  };
  if (auto *VecTy = dyn_cast<FixedVectorType>(Ty)) {
    Value *New = PoisonValue::get(VecTy);
    for (unsigned C = 0, CE = VecTy->getNumElements(); C != CE; ++C) {
      Value *CombinedComponent =
          Component ? B.CreateAdd(Component, B.getInt32(C)) : B.getInt32(C);
      Value *Elt = BuildScalar(CombinedComponent);
      New = B.CreateInsertElement(New, Elt, C, Name);
    }
    return New;
  }
  return BuildScalar(Component ? Component : B.getInt32(0));
}

/// The stage-IO global \p Ptr addresses, and the byte offset within it:
/// unwraps any chain of (possibly `ConstantExpr`) `getelementptr`s via
/// `Value::stripAndAccumulateConstantOffsets`, since LLVM canonicalizes a
/// builtin interface block's own per-member/per-component access into a
/// raw byte-offset form (`getelementptr (i8, ptr @block, i64 N)`, a
/// `ConstantExpr` rather than a `GetElementPtrInst` -- confirmed against a
/// real `dEQP-VK.multiview` vertex shader's `gl_Position.y` write) rather
/// than the struct-member-indexed shape (`getelementptr StructTy, ptr
/// @block, i32 0, i32 M`) a naive `GetElementPtrInst`-only walk would
/// expect. Returns `std::nullopt` if \p Ptr does not resolve to a constant
/// offset from a `GlobalVariable` at all (e.g. a dynamically-indexed
/// access, left unresolved for `feme::graphics::ValidateStagePass` to
/// diagnose, matching every other unresolved case in this pass).
std::optional<std::pair<GlobalVariable *, uint64_t>>
getStageIOBaseAndOffset(Value *Ptr, const DataLayout &DL) {
  APInt Offset(DL.getIndexTypeSizeInBits(Ptr->getType()), 0);
  Value *Base = Ptr->stripAndAccumulateConstantOffsets(
      DL, Offset, /*AllowNonInbounds=*/true);
  auto *GV = dyn_cast<GlobalVariable>(Base);
  if (!GV)
    return std::nullopt;
  return std::make_pair(GV, Offset.getZExtValue());
}

/// (Roadmap L259) Whether \p GV -- a stage-IO global -- carries an
/// `XfbBuffer` decoration of its own, i.e. is captured through
/// `VK_EXT_transform_feedback` at a SPIR-V-mandated, tightly-packed
/// `XfbStride`, rather than being an ordinary, buffer-less Location-
/// addressed Input/Output interface variable whose own constant-offset
/// GEPs (`getStageIOBaseAndOffset` above) are addressed at LLVM's own
/// ABI-padded stride instead. See `resolveRowComponent`'s own
/// `UseTightArrayStride` parameter comment for why this distinction
/// matters for a narrow (3-wide) vector row's own byte stride.
bool hasXfbBufferDecoration(const GlobalVariable *GV) {
  return parseSPIRVDecorations(GV->getMetadata("spirv.Decorations"))
      .XfbBuffer.has_value();
}

/// (Roadmap H5b/H5f) Whether \p GV is the exact shape a geometry entry's
/// per-vertex-arrayed `Input` global takes (`gl_in[]`-shaped: either the
/// `gl_PerVertex` builtin block itself, or a plain user-defined varying --
/// GLSL/SPIR-V always arrays *every* input of a geometry entry point at
/// `VerticesPerPrimitive`-many elements for that stage): a stage-IO
/// `Input`-storage-class (address space 7) global whose own declared type
/// is directly an `ArrayType`. Shared between `getDynamicVertexIndexedAccess`'s
/// own non-constant-index recognition and `resolveStageIOAccess`'s ordinary
/// constant-offset path, so a *constant* `gl_in[k]` index is folded into
/// the same `Vertex` operand a non-constant one is (roadmap H5f), not
/// into `Row`. Sets \p AddrSpace to \p GV's address space when true.
///
/// (Roadmap L24(a)) Restricted to \p Stage `== Hull || Domain ||
/// Geometry`: a hull entry's own `InputPatch<T, N>` (each invocation
/// legitimately reads any control point's own attribute -- see
/// `HullWrapper.cpp`'s `lowerHullInputLoad`) and a domain entry's own
/// `OutputPatch<T, N>` (`DomainWrapper.cpp`'s `lowerDomainControlPointLoad`)
/// are addressed through this exact same shape, one array dimension
/// wrapping the control-point count instead of geometry's own
/// `VerticesPerPrimitive`, so both need the identical fold. But *every*
/// other stage's own `Input`-storage array-typed global is a plain,
/// ordinary multi-element varying with no such per-invocation-selectable
/// vertex/control-point dimension at all (e.g. a fragment or vertex
/// entry's own `float arr[4] : MY_ARRAY`) -- an earlier, unrestricted
/// version of this check misrouted exactly that shape's own *constant*
/// array index (e.g. `arr[1]`) into the `Vertex` operand instead of `Row`,
/// which happened to still produce a constant value, so
/// `feme::graphics::ValidateStagePass`'s `validateVertex` (whose own
/// non-Geometry/Mesh restriction only fires for a *non*-constant vertex
/// operand) never caught it -- it surfaced only much later, and
/// confusingly, as `feme-cpu-wrap-fragment`'s own generic "synthetic
/// fragment layouts only support vertex operand 0" diagnostic, for
/// whichever array element's misfolded index happened to be nonzero
/// (`ArraySemantics.test`'s own `arr[1]`/`arr[2]`/`arr[3]` reads). Fixing
/// this check itself, rather than teaching `validateVertex` to also flag a
/// wrong-but-constant operand, keeps the fold from happening at all for
/// the stages that never legitimately need it.
///
/// (Roadmap H6b) Deliberately kept `Input`-only (unlike
/// `isDynamicIndexedArrayGlobal` below, which also accepts `Output`):
/// unlike `Input`, a real `Output`-storage-class array already has a
/// legitimate constant-per-row access pattern in production use today (an
/// ordinary matrix output store's own per-row `getelementptr` --
/// `RewritesSPIRVArrayOutputStorePerElementByteOffset`'s own test
/// coverage), so folding a *constant* `Output`-array index into `Vertex`
/// here the same way `Input`'s is would misroute a real matrix's own
/// constant row index. Nothing analogous exists for `Input` (no
/// pre-existing SPIR-V import ever produces a per-row `getelementptr` into
/// a real `Input` matrix; `RewritesSPIRVMatrixInputLoadOneRowAtATime`
/// loads the whole matrix in one instruction and lets
/// `loadStageIOValue`'s own recursion split it apart instead), so H5f's
/// constant-fold extension stays safe there. See "Roadmap H6: what H6b
/// found, and why it stops here" in VulkanCTSReport.md. (Roadmap H6k) That
/// reasoning holds for every stage this implementation gives a genuine
/// per-row matrix output to *except* mesh: see
/// `isPerVertexArrayMeshOutputGlobal` below for the narrower, `Mesh`-only
/// exception this row adds instead of loosening this check itself.
///
/// (Roadmap L24(b)) Excludes a `Patch`-decorated global -- above all
/// `gl_TessLevelOuter`/`gl_TessLevelInner` (`BuiltIn TessLevelOuter`/
/// `TessLevelInner`, always `Patch`, always declared `[4 x float]`/
/// `[2 x float]` regardless of tess domain) read back as a Domain stage's
/// own `Input` -- from this same per-vertex-array classification. Those
/// two are not per-vertex-arrayed at all: every row is a genuine,
/// independently meaningful whole-patch tess factor, the exact shape the
/// `Output`-side `PerInvocationOutputArray` peeling in `addElements`
/// already excludes them from (see that check's own `D.Patch` comment).
/// Before this fix, a Domain stage's own `gl_TessLevelOuter`/
/// `gl_TessLevelInner` `Input` element was wrongly flagged
/// `RowCountIsVertexArray`, so `StageLink.cpp`'s `effectiveRowCount`
/// folded its real `RowCount` (4/2) down to `1` when linking against the
/// Hull stage's own (correctly unfolded, roadmap L24(b)) patch-constant
/// producer element, a spurious `vkQueueSubmit`-time "disagree on
/// component/row count or type" -- `Feature/Semantics/HullSystemValues.
/// test`'s own regression while fixing that Hull-side bug, since before
/// it, both sides happened to independently collapse to `RowCount == 1`
/// and coincidentally agreed.
bool isPerVertexArrayInputGlobal(const GlobalVariable *GV,
                                 unsigned &AddrSpace, ShaderStage Stage) {
  if (Stage != ShaderStage::Hull && Stage != ShaderStage::Domain &&
      Stage != ShaderStage::Geometry)
    return false;
  if (!isSPIRVStageIOGlobal(GV, AddrSpace) || AddrSpace != 7)
    return false;
  if (!isa<ArrayType>(GV->getValueType()))
    return false;
  ParsedSPIRVDecorations D =
      parseSPIRVDecorations(GV->getMetadata("spirv.Decorations"));
  return !D.Patch;
}

/// (Roadmap H6k) Whether \p GV is a mesh entry's own per-vertex/
/// per-primitive `Output` array (address space 8) -- the `Output`-side
/// counterpart to `isPerVertexArrayInputGlobal` above, deliberately scoped
/// to \p Stage `== ShaderStage::Mesh` rather than every stage: unlike a
/// mesh entry, a non-mesh stage's own `Output`-storage array can be a real
/// matrix's own per-row storage (`isPerVertexArrayInputGlobal`'s own
/// comment on why the constant-index fold below stays unsafe there), so
/// this must not misroute a `Vertex`/`Geometry`/`Domain`/`Hull` stage's own
/// constant-indexed matrix output store into `Vertex`. A mesh entry has no
/// such ordinary matrix output to begin with -- every plain `Output` write
/// it makes is through this same per-vertex/per-primitive array (see
/// H6j's own `addElements` comment) -- so the fold is safe precisely
/// because \p Stage narrows it to that one case. Unlike an earlier version
/// of this helper, a builtin interface block (its own
/// `feme.spirv.MemberDecorations`, e.g. an arrayed `gl_MeshVerticesEXT`/
/// `gl_MeshPrimitivesEXT`) is *not* excluded: `resolveOffsetWithinElement`
/// already knows how to pick the right member's own `ElementID` out of a
/// struct-shaped element type (`addElements`'s own per-member block path
/// assigns one `ElementID` per member), the exact same way
/// `getDynamicVertexIndexedAccess`'s own dynamic-index counterpart already
/// relies on it doing for a *non*-constant vertex index
/// (`ThreadsDynamicVertexIndexIntoInterfaceBlockArrayMemberStore` covers
/// that side) -- excluding the block shape here only for a *constant*
/// index left it the one shape this fold still routed through the wrong
/// (matrix-`Row`) path instead, corrupting `StageStorage` for a real
/// `gl_MeshVerticesEXT[k].gl_Position = ...`-shaped, compile-time-unrolled
/// store (this row's own crash). Sets \p AddrSpace to \p GV's address
/// space when true.
bool isPerVertexArrayMeshOutputGlobal(const GlobalVariable *GV,
                                      unsigned &AddrSpace, ShaderStage Stage) {
  if (Stage != ShaderStage::Mesh || !isSPIRVStageIOGlobal(GV, AddrSpace) ||
      AddrSpace != 8)
    return false;
  return isa<ArrayType>(GV->getValueType());
}

/// (Roadmap L366) Whether \p GV is the genuine, non-`Patch`, *multi*-
/// member XFB "array of block instances" shape (glslang's
/// `layout(xfb_buffer=0, ...) out Block {...} block[N];` for a multi-
/// member `Block`) -- as opposed to a `patch`-qualified block array
/// (which packs every instance's rows back-to-back into one buffer, a
/// different `BlockArrayCount` sub-case), a per-vertex/per-primitive
/// dynamically-indexed array (`gl_in[]`-shaped `Input`, a Mesh entry's
/// own per-vertex/per-primitive `Output`, or a Hull per-invocation
/// `Output`), or the single-member sub-case (`XfbBufferArrayStride`'s own
/// older, narrower mechanism, which must not also fold this same
/// `BlockArrayCount` widening -- see `addElements`' own comment on why
/// folding both at once regressed `all_instance_array.12`). Shared by
/// both `addElements` (deciding whether to widen each member's own
/// storage and set `XfbBufferArrayStride`) and `resolveStageIOAccess`
/// (deciding whether `resolveOffsetWithinElement`'s own
/// `AllowBlockArrayInstanceFold` byte-offset math may run) so the two
/// agree on exactly the same shape -- disagreeing here is exactly the
/// `BlockArrayCount`/access-resolution mismatch class of bug roadmap
/// H117/H118's own comment already documents for the `Patch` case,
/// applied to this one instead.
bool isMultiMemberXfbBlockArrayGlobal(GlobalVariable *GV, ShaderStage Stage) {
  unsigned AddrSpace = 0;
  if (!isSPIRVStageIOGlobal(GV, AddrSpace))
    return false;
  const MDNode *MemberMD = GV->getMetadata("feme.spirv.MemberDecorations");
  if (!MemberMD)
    return false;
  auto *ArrTy = dyn_cast<ArrayType>(GV->getValueType());
  if (!ArrTy || !isa<StructType>(ArrTy->getElementType()))
    return false;
  DenseMap<unsigned, ParsedSPIRVDecorations> MemberDecorations =
      parseSPIRVMemberDecorations(MemberMD);
  if (MemberDecorations.size() <= 1)
    return false;
  if (!MemberDecorations.empty() && MemberDecorations.begin()->second.Patch)
    return false;
  ParsedSPIRVDecorations WholeVarD =
      parseSPIRVDecorations(GV->getMetadata("spirv.Decorations"));
  if (!WholeVarD.XfbBuffer)
    return false;
  unsigned ProbeAddrSpace = AddrSpace;
  if (isPerVertexArrayInputGlobal(GV, ProbeAddrSpace, Stage) ||
      isPerVertexArrayMeshOutputGlobal(GV, ProbeAddrSpace, Stage) ||
      (Stage == ShaderStage::Hull && AddrSpace == 8 && !WholeVarD.Patch))
    return false;
  for (const User *U : GV->users()) {
    const auto *GEP = dyn_cast<GetElementPtrInst>(U);
    if (!GEP || GEP->getNumIndices() < 2)
      continue;
    if (!isa<ConstantInt>(GEP->getOperand(2)))
      return false;
  }
  return true;
}

/// (Roadmap H6b) Whether \p GV is a stage-IO global's per-vertex- or
/// per-primitive-arrayed `Input` (address space 7, geometry's `gl_in[]`)
/// *or* `Output` (address space 8, a mesh entry's own
/// `gl_MeshVerticesEXT[]`/`gl_MeshPrimitivesEXT[]`, or a plain
/// user-defined `PerVertexEXT`/`PerPrimitiveEXT` varying) array -- the
/// same structural shape `isPerVertexArrayInputGlobal` recognizes, just
/// not restricted to `Input`. Used *only* by
/// `getDynamicVertexIndexedAccess`'s own genuinely-non-constant-index
/// recognition: unlike a constant array index (see
/// `isPerVertexArrayInputGlobal`'s own comment on why that stays
/// `Input`-only), a real shader's matrix/array access is essentially
/// always constant-indexed (GLSL/SPIR-V unrolls or otherwise folds a
/// compile-time-fixed dimension), so a *non-constant* index into an
/// `Output`-storage array is not expected to collide with any real,
/// already-supported matrix-output shape -- it is exactly the shape a
/// mesh entry's own per-vertex/per-primitive output write takes (indexed
/// by the invocation's own output slot, not a compile-time constant).
/// Sets \p AddrSpace to \p GV's address space when true.
///
/// (Roadmap H117/H118) Excludes a `patch`-decorated global -- mirroring
/// `isPerVertexArrayInputGlobal`'s own identical `!D.Patch` exclusion --
/// since a `patch`-qualified, genuinely multi-member `Block`-decorated
/// interface block wrapped in an outer array (glslang's "array of block
/// instances" syntax, e.g. `patch out TheBlock {...} tcBlock[2];`) has
/// the exact same structural shape (an `ArrayType` in address space 7/8)
/// as a real per-vertex/per-primitive array, but is a fundamentally
/// different thing: the array dimension selects one of several
/// independently-captured, non-interpolated *patch* instances, not one of
/// a stage's own fixed per-vertex/per-primitive slots.
/// `getDynamicRowIndexedAccess`'s own generic, recursive row-folding
/// (`collectDynamicRowTerms`) already models this shape correctly (each
/// array level's own instance index folds into `Row`, exactly like an
/// ordinary array-of-struct member's own array dimension one level
/// further in) -- but only for a global this function does *not* also
/// claim, since `getDynamicRowIndexedAccess` deliberately defers to
/// `getDynamicVertexIndexedAccess` for every global this function does
/// match, to avoid double-recognizing the same shape two different ways.
/// Before this fix, a `patch`-qualified block-array global was wrongly
/// claimed here instead, threading its own instance index through as a
/// bogus `Vertex` operand -- a dimension this element's own storage has
/// no room for -- leaving the block's own backing global still
/// `external`/unresolved at JIT-link time (`"Symbols not found: [
/// spirv_var_N ]"`, `dEQP-VK.tessellation.user_defined_io.
/// per_patch_block_array`/`per_vertex_block`'s own crash).
///
/// (Roadmap L128) \p Stage is checked against the same
/// Hull/Domain/Geometry/Mesh set `isPerVertexArrayInputGlobal`/
/// `isPerVertexArrayMeshOutputGlobal` already restrict their own,
/// constant-index-fold counterpart classification to: only those stages
/// have a genuine per-vertex/per-primitive addressing scheme (a `Vertex`
/// operand-bearing storage layout, `FemeGeometryArgs`) for a dynamic
/// index into this shape to thread through at all. A Vertex- or
/// Fragment-stage plain arrayed input (e.g. `layout(location = 1) in
/// vec4 attr[N];`, `dEQP-VK.pipeline.monolithic.vertex_input.
/// max_attributes.*`'s own shape) has no such per-vertex dimension --
/// its `N` array elements are `N` ordinary, consecutive-`Location`
/// varyings, addressed exactly like a real matrix's own rows
/// (`RowCount`, see `Signature.h`'s own comment). Before this exclusion,
/// a *dynamic* (but, after full loop unrolling, ultimately constant)
/// index into such an array was still wrongly claimed here instead of
/// `getDynamicRowIndexedAccess`, threading the array index through as a
/// bogus non-zero `Vertex` operand -- rejected by `VertexWrapper.cpp`'s
/// `lowerVertexInputLoad`/`lowerVertexOutputStore` ("synthetic vertex
/// layouts only support vertex operand 0"), since neither Vertex nor
/// Fragment stage's own synthetic storage layout has a `Vertex`
/// dimension to address at all.
bool isDynamicIndexedArrayGlobal(const GlobalVariable *GV,
                                 unsigned &AddrSpace, ShaderStage Stage) {
  if (Stage != ShaderStage::Hull && Stage != ShaderStage::Domain &&
      Stage != ShaderStage::Geometry && Stage != ShaderStage::Mesh)
    return false;
  if (!isSPIRVStageIOGlobal(GV, AddrSpace) ||
      (AddrSpace != 7 && AddrSpace != 8))
    return false;
  // (Roadmap L500) `Output` (address space 8) only has a genuine
  // per-invocation/per-vertex dynamic-index dimension for `Hull` (each
  // control-point invocation addresses its own output slot, e.g.
  // `ThreadsInvocationIndexIntoMultiMemberHullPerInvocationOutputBlock`)
  // and `Mesh` (`ThreadsDynamicVertexIndexIntoOutputStore`). Unlike
  // `Input`'s `gl_in[]`/`InputPatch`/`OutputPatch` shape, which is
  // legitimate for `Hull`/`Domain`/`Geometry` alike, neither `Domain` nor
  // `Geometry` has any per-vertex-indexed `Output` array at all: a
  // Domain (tessellation-evaluation) invocation writes one ordinary,
  // non-arrayed output set, and a Geometry invocation's `EmitVertex`-style
  // model (roadmap H39) commits its *current*, non-array-indexed output
  // values one emitted vertex at a time -- there is no `gl_out[]` to
  // address. A dynamically-indexed `Output`-storage array reached in
  // either of those two stages is instead always an ordinary user-defined
  // varying array spanning multiple consumed `Location`s (e.g.
  // `dEQP-VK.pipeline.*.max_varyings.test_geometry_io_between_geometry_
  // fragment`'s own spec-constant-sized `outputData[arraySize]`, filled by
  // a loop-carried `i`), which `getDynamicRowIndexedAccess`'s ordinary
  // `Row`-folding already handles correctly. Before this fix, such a
  // global was wrongly claimed here instead, threading its real per-
  // element loop index through as a bogus `Vertex` operand while `Row`
  // silently defaulted to a constant `0` for every iteration -- every
  // store after the first one overwrote the same single `Row`, leaving
  // every other array element's own location never genuinely written
  // (`Fail (Rendered image is not correct...)`, roadmap `ENV6(b)(3)`'s
  // `max_varyings` cluster).
  if (AddrSpace == 8 && Stage != ShaderStage::Hull &&
      Stage != ShaderStage::Mesh)
    return false;
  if (!isa<ArrayType>(GV->getValueType()))
    return false;
  // (Roadmap H117/H118) GLSL's `patch` qualifier only ever applies to a
  // whole interface block, never to one member individually, so glslang
  // never emits a `Patch` decoration on the block-array variable itself
  // (only an ordinary `Location`) -- it instead emits `OpMemberDecorate
  // ... Patch` on every one of the block *type*'s own members, captured
  // here the same way `classifyTessControlOutputStoreFrequency` already
  // reads it (checking the first member reflects the whole block, since
  // every member of a genuine `patch out` block carries an identical
  // `Patch` decoration). A plain (non-block) `Patch`-decorated global
  // still carries its own `Patch` decoration directly, handled by the
  // fallback below.
  if (const MDNode *MemberMD = GV->getMetadata("feme.spirv.MemberDecorations")) {
    for (const auto &KV : parseSPIRVMemberDecorations(MemberMD))
      return !KV.second.Patch;
  }
  ParsedSPIRVDecorations D =
      parseSPIRVDecorations(GV->getMetadata("spirv.Decorations"));
  // (Roadmap L111) `SampleMask`/`SampleMaskIn` (`BuiltIn` 20) is *not* a
  // per-vertex/per-primitive array of instances despite sharing this
  // function's exact structural shape (a plain `ArrayType` global in
  // address space 7/8): it is a single fragment invocation's own
  // multi-word coverage mask (`gl_SampleMask[]`/`gl_SampleMaskIn[]`),
  // legally read/written with a genuinely dynamic index in the Fragment
  // stage (e.g. `for (i = 0; i < N; ++i) gl_SampleMask[i] = ...;`), which
  // has no per-vertex/per-primitive dimension for a `Vertex` operand to
  // occupy at all. Before this exclusion, a dynamically-indexed
  // `gl_SampleMask`/`gl_SampleMaskIn` access was wrongly claimed here
  // (via `getDynamicVertexIndexedAccess`), threading the sample index
  // through as a bogus `Vertex` operand instead of
  // `getDynamicRowIndexedAccess`'s `Row` -- rejected by
  // `ValidateStagePass`'s `validateVertex` ("has a non-constant vertex
  // operand, illegal outside the geometry/mesh stages"),
  // `dEQP-VK.pipeline.pipeline_library.graphics_library.misc.other.
  // unusual_multisample_state`'s own failure.
  if (D.BuiltIn && *D.BuiltIn == 20)
    return false;
  return !D.Patch;
}


/// (Roadmap H5b/H6b) A geometry entry point's own per-vertex inputs
/// (`gl_in[]`-shaped: either the `gl_PerVertex` builtin block itself, or a
/// plain user-defined varying -- GLSL/SPIR-V always arrays *every* input
/// of a geometry entry point at `VerticesPerPrimitive`-many elements for
/// that stage) are read through a genuinely dynamic index, the shader's
/// own loop-carried vertex-in-primitive counter -- unlike a matrix's `Row`
/// dimension (`getStageIORowShape`'s own `RowCount`), which is always a
/// compile-time-fixed `ArrayType` extent. (Roadmap H6b) A mesh entry
/// point's own per-vertex/per-primitive outputs
/// (`gl_MeshVerticesEXT[]`/`gl_MeshPrimitivesEXT[]`-shaped, or a plain
/// user-defined `PerVertexEXT`/`PerPrimitiveEXT` varying) are *written*
/// through the exact same shape, indexed by the invocation's own
/// per-vertex/per-primitive output slot rather than a loop-carried
/// counter -- the mirror image of geometry's read side, on `Output`
/// storage (address space 8) rather than `Input` (7). Either way,
/// `getStageIOBaseAndOffset`'s own `stripAndAccumulateConstantOffsets`
/// walk cannot fold a non-constant GEP index at all, so it stops at (and
/// returns) the GEP itself rather than the underlying global -- exactly
/// why a `gl_in[i]`- or `gl_MeshVerticesEXT[i]`-shaped access resolved to
/// `std::nullopt` (left unrewritten) before this.
///
/// This recognizes that one specific shape instead: a `GetElementPtrInst`
/// whose pointer operand is directly a stage-IO (`Input`- or
/// `Output`-storage-class, address space 7 or 8) global variable's own
/// outer array dimension -- its first index constant zero (ordinary
/// pointer-to-aggregate arithmetic), its second a non-constant `Value*`
/// (the vertex/primitive index) -- with every further index, if any but
/// (roadmap H92) the last, constant (a builtin interface block's own
/// member, or a matrix row within that one vertex's own value), resolved
/// into a byte offset the same way `resolveRowComponent` already does for
/// the ordinary constant-offset path, just starting one array dimension
/// in. (Roadmap H5f) A constant vertex index is *not* left unresolved
/// here: `resolveStageIOAccess`'s own ordinary constant-offset path
/// (`getStageIOBaseAndOffset`) folds it in too, using
/// `isPerVertexArrayInputGlobal` (below) to recognize the same global
/// shape and route that constant index through `Vertex` there as well,
/// for consistency with the dynamic case this function handles. (Roadmap
/// H92) A *second* genuinely non-constant index -- e.g.
/// `loc[pointIdx].elements[elemIdx]`, a mesh entry's own per-vertex output
/// block whose one array member is itself dynamically indexed by a
/// second loop variable -- is threaded through as \p RowIndex instead of
/// folding into \p ByteOffset, mirroring `getDynamicRowIndexedAccess`'s
/// own single-non-constant-row-index shape (see that function's own
/// comment), just with a per-vertex/per-primitive array dimension already
/// peeled off first. Before this, `resolveOffsetWithinElement`'s own
/// byte-offset-based recursion had no way to represent a second
/// non-constant index at all, so a doubly-dynamic-indexed access like
/// this one was rejected outright by this function's own "only the
/// vertex index may be non-constant" check, surfacing later as
/// `feme-graphics-validate-stage`'s "unresolved stage-IO global-variable
/// access" diagnostic.
///
/// The result of `getDynamicVertexIndexedAccess`: \p GV's own per-vertex/
/// per-primitive array dimension peeled into \p VertexIndex, plus whatever
/// is left to resolve one vertex's own value with. Ordinarily that
/// remainder is a plain, fully-constant \p ByteOffset (the common case
/// `resolveOffsetWithinElement`'s own byte-offset-based recursion
/// resolves from there) -- but (roadmap H92) \p RowIndex is set instead,
/// with \p ByteOffset left at the constant prefix consumed before it, when
/// exactly one more, genuinely non-constant index follows the vertex one,
/// directly selecting a row within an array (mirroring
/// `getDynamicRowIndexedAccess`'s own single-non-constant-index shape, one
/// per-vertex array dimension in). \p RowIndex is `nullptr` for the
/// ordinary, fully-constant-remainder case.
///
/// (Roadmap H110) \p VertexIndex itself may also be a compile-time
/// constant when \p RowIndex is set -- e.g. `ls[0].location_var[i]`, a
/// per-primitive output block with exactly one primitive (so the outer
/// index is always the constant `0`) whose one struct member is itself an
/// array written through a loop-carried `i`. This function is still the
/// only one that resolves that shape: `getDynamicRowIndexedAccess`
/// explicitly excludes any `isDynamicIndexedArrayGlobal` global (to avoid
/// double-recognizing this function's own genuinely-dynamic-vertex-index
/// shape), so it never gets a chance to see this one either, even though
/// its own outer index happens to be constant this time. When \p
/// RowIndex is null, \p VertexIndex is never constant (the "ordinary
/// constant-offset path" caveat above), since that fully-constant case is
/// left for `getStageIOBaseAndOffset` to resolve as before.
///
/// (Roadmap H7w) \p Member is only meaningful alongside \p RowIndex: which
/// of \p GV's own per-vertex struct members (if it has more than one --
/// e.g. `gl_PerVertex`'s `{Position, ClipDistance, CullDistance}`) the row
/// index selects a row within, since \p ByteOffset alone cannot tell
/// `resolveStageIOAccess` which of \p GV's several `ElementIDs` to use the
/// way it can for the ordinary, fully-constant-remainder case. Before this
/// field existed, `resolveStageIOAccess`'s own `RowIndex` branch assumed
/// \p GV had exactly one signature element and \p ByteOffset was always
/// `0` -- true for a plain, single-member global like `ls[0].location_
/// var[i]` above, but false for `gl_in[vertNdx].gl_ClipDistance[i]`/
/// `gl_CullDistance[i]` (a real `dEQP-VK.clipping.user_defined.
/// {clip_distance,clip_cull_distance}_dynamic_index.{vert_geom,vert_tess,
/// vert_tess_geom}.*` shape, `ClipDistance`/`CullDistance` never being
/// `gl_PerVertex`'s first member) -- silently leaving that access
/// unrewritten, which surfaced downstream not as a
/// `feme-graphics-validate-stage` diagnostic (its own "unresolved
/// stage-IO global-variable access" check has this exact gap too, see
/// that pass's own fix) but as a JIT-link-time `"Symbols not found: [
/// spirv_varN ]"` failure once the leftover raw load/GEP reached
/// `feme::cpu`'s JIT with no real definition for the SPIR-V-derived global
/// it still referenced.
///
/// (Roadmap H117/H118) Forward-declared here so this struct's own
/// `getDynamicVertexIndexedAccess` (defined immediately below) can
/// delegate to it directly, rather than duplicating its recursive
/// struct/array-walking logic -- see `collectDynamicRowTerms`'s own
/// definition further below for the full recursion.
std::optional<uint32_t>
collectDynamicRowTerms(Type *Ty, User::op_iterator &It, User::op_iterator End,
                       uint32_t &IDStart,
                       SmallVectorImpl<std::pair<Value *, uint64_t>> &Terms,
                       Value *&DynamicComponent);

struct DynamicVertexIndexedAccess {
  GlobalVariable *GV;
  Value *VertexIndex;
  uint64_t ByteOffset;
  Value *RowIndex = nullptr;
  // (Roadmap H7w) Which of \p GV's own per-vertex struct members \p
  // RowIndex selects a row within -- e.g. `1` for `gl_ClipDistance` in a
  // `gl_PerVertex` block (`{Position, ClipDistance, CullDistance}`).
  // Meaningless when \p RowIndex is null (the ordinary constant-offset
  // path resolves that case without ever consulting it). Always `0` for a
  // plain, single-member global (a non-block per-vertex-arrayed output/
  // input with nothing but its one row-indexed array), matching the
  // implicit assumption every caller made before this field existed.
  unsigned Member = 0;
  // (Roadmap H117/H118) One (index, multiplier) pair per dynamic index
  // found among the indices *following* a genuine multi-member nested
  // struct member select within this per-vertex instance (e.g.
  // `blockSa[gl_InvocationID].blockSa[j].x`, `getDynamicVertexIndexedAccess`'s
  // own per-vertex-array counterpart of `DynamicRowIndexedAccess::Terms`
  // above) -- populated instead of (never alongside) \p RowIndex, by
  // delegating to the same `collectDynamicRowTerms` this struct's sibling
  // uses, whenever a non-constant index is found anywhere in the
  // remaining index walk (`RowIndex`'s own single-terminal-index
  // restriction cannot represent one more constant member-select after
  // it). Empty for every other shape, including the plain
  // single-non-constant-terminal-index one `RowIndex` already covers.
  SmallVector<std::pair<Value *, uint64_t>, 2> RowTerms;
  // (Roadmap L348) A genuinely non-constant *final* index into a trailing
  // `FixedVectorType` -- e.g. `gl_out[0].myOut[dynamicComponent]`, the
  // real shape a `dEQP-VK.spirv_assembly.instruction.graphics.indexing.
  // output.component_tessc` hull entry's own compile-time-unrolled,
  // per-control-point output write takes: the *outer* (vertex/control-
  // point) index is a plain constant literal (one store per unrolled
  // control point), with the *dynamic* index instead selecting a lane
  // within that control point's own output vector. Mutually exclusive
  // with \p RowIndex/\p RowTerms (a vector has no further row dimension
  // to recurse into) -- set instead of them, mirroring
  // `DynamicRowIndexedAccess::DynamicComponent`'s identical role for a
  // non-vertex-arrayed global. Before this field existed, this shape fell
  // through the walk below's own "one non-constant index left" check
  // (which only recognized a further *row*, i.e. `ArrayType`, dimension,
  // not a vector lane) and was rejected outright, even though the vertex
  // index itself was a harmless constant -- leaving the stage-IO global
  // never resolved and surfacing as an unresolved-symbol JIT-link failure
  // exactly like \p RowIndex's own gap once did (see that field's
  // comment).
  Value *Component = nullptr;
};

/// Returns `std::nullopt` if \p Ptr is not this exact shape.
std::optional<DynamicVertexIndexedAccess>
getDynamicVertexIndexedAccess(Value *Ptr, const DataLayout &DL,
                              ShaderStage Stage) {
  auto *GEP = dyn_cast<GetElementPtrInst>(Ptr);
  if (!GEP)
    return std::nullopt;
  // A constant byte offset GEP layered over a collapsed dynamic-vertex GEP
  // (e.g. `gl_in[i].gl_Position.y` once InstCombine splits it into a
  // per-vertex `[16 x i8]` GEP plus an `i8` GEP of 4).
  if (isa<GetElementPtrInst>(GEP->getPointerOperand())) {
    APInt Offset(DL.getIndexTypeSizeInBits(GEP->getType()), 0);
    if (!GEP->accumulateConstantOffset(DL, Offset) || Offset.isNegative())
      return std::nullopt;
    std::optional<DynamicVertexIndexedAccess> Inner =
        getDynamicVertexIndexedAccess(GEP->getPointerOperand(), DL, Stage);
    if (!Inner || Inner->RowIndex || Inner->Component ||
        !Inner->RowTerms.empty())
      return std::nullopt;
    Inner->ByteOffset += Offset.getZExtValue();
    return Inner;
  }
  auto *GV = dyn_cast<GlobalVariable>(GEP->getPointerOperand());
  unsigned AddrSpace = 0;
  if (!isDynamicIndexedArrayGlobal(GV, AddrSpace, Stage))
    return std::nullopt;
  auto *ArrTy = cast<ArrayType>(GV->getValueType());
  // InstCombine can collapse an element GEP to one index over a byte array.
  // It still selects a vertex if the source type has the same element stride.
  if (GEP->getNumIndices() == 1 &&
      DL.getTypeAllocSize(GEP->getSourceElementType()) ==
          DL.getTypeAllocSize(ArrTy->getElementType()) &&
      !isa<Constant>(GEP->getOperand(1)))
    return DynamicVertexIndexedAccess{GV, GEP->getOperand(1), 0, nullptr, 0,
                                      {}};
  if (GEP->getNumIndices() < 2)
    return std::nullopt;

  auto IdxIt = GEP->idx_begin();
  auto *OuterIdx = dyn_cast<ConstantInt>(*IdxIt);
  if (!OuterIdx || !OuterIdx->isZero())
    return std::nullopt;
  Value *VertexIndex = *++IdxIt;
  // (Roadmap H110) A *constant* vertex index is not rejected outright here
  // anymore: whether the ordinary constant-offset path
  // (`getStageIOBaseAndOffset`) can fully handle it instead depends on
  // whether a further, genuinely non-constant `RowIndex` also turns up
  // below (that path cannot fold a non-constant index at all) -- deferred
  // until after the walk below determines that.
  bool ConstantVertexIndex = isa<Constant>(VertexIndex);

  Type *CurTy = ArrTy->getElementType();

  // (Roadmap H117/H118) Try the same generic recursive resolver
  // `getDynamicRowIndexedAccess` uses first, on a *copy* of the iterator
  // so the ordinary walk below still runs unmodified if this finds no
  // dynamic index at all (a fully constant remainder, e.g. `gl_Position.x`,
  // still needs that walk's own vector-lane-select support this recursion
  // does not have -- see `collectDynamicRowTerms`'s own comment). Only
  // used when it finds at least one non-constant index (`Terms` non-empty)
  // -- e.g. `blockSa[gl_InvocationID].blockSa[j].x`, a genuine multi-member
  // nested struct's own array dimension indexed dynamically *and* followed
  // by one more constant member-select, a shape the walk below cannot
  // represent at all (its own `RowIndex` must be the very last index).
  {
    auto ProbeIt = IdxIt;
    ++ProbeIt;
    uint32_t IDStart = 0;
    SmallVector<std::pair<Value *, uint64_t>, 2> Terms;
    Value *ProbeComponent = nullptr;
    std::optional<uint32_t> RowCount = collectDynamicRowTerms(
        CurTy, ProbeIt, GEP->idx_end(), IDStart, Terms, ProbeComponent);
    // (Roadmap L138/L348) A trailing dynamic vector-lane select
    // (`ProbeComponent` set) *alongside* a genuine multi-member nested
    // struct's own dynamically-indexed array dimension (`Terms`
    // non-empty) is not yet modeled by `DynamicVertexIndexedAccess`'s
    // `RowTerms`/`Component` pairing -- deliberately declines this
    // doubly-dynamic combination rather than silently dropping the lane
    // selection, falling through to the plain walk below (which handles
    // the simpler, much more common single-dynamic-index-plus-trailing-
    // lane shape via its own `Component` field instead, see that field's
    // comment).
    if (RowCount && !Terms.empty() && !ProbeComponent)
      return DynamicVertexIndexedAccess{GV, VertexIndex, 0, nullptr,
                                        IDStart, std::move(Terms)};
  }

  uint64_t ByteOffset = 0;
  unsigned Member = 0;
  Value *RowIndex = nullptr;
  Value *Component = nullptr;
  for (++IdxIt; IdxIt != GEP->idx_end(); ++IdxIt) {
    if (auto *CI = dyn_cast<ConstantInt>(*IdxIt)) {
      uint64_t Idx = CI->getZExtValue();
      if (auto *ST = dyn_cast<StructType>(CurTy)) {
        const StructLayout *SL = DL.getStructLayout(ST);
        ByteOffset += SL->getElementOffset(Idx);
        // (Roadmap H7w) Only meaningful once `RowIndex` is also set below
        // (see `DynamicVertexIndexedAccess::Member`'s own comment); simply
        // records the *last* struct member index seen, mirroring
        // `getDynamicRowIndexedAccess`'s own identical, single-level
        // tracking -- no real shape nests a struct within a struct here.
        Member = Idx;
        CurTy = ST->getElementType(Idx);
      } else if (auto *InnerArrTy = dyn_cast<ArrayType>(CurTy)) {
        ByteOffset += Idx * DL.getTypeAllocSize(InnerArrTy->getElementType());
        CurTy = InnerArrTy->getElementType();
      } else if (auto *VecTy = dyn_cast<FixedVectorType>(CurTy)) {
        // (Roadmap H76) A per-component write into a dynamically
        // vertex-indexed stage-IO member (`gl_MeshVerticesEXT[outIndex].
        // gl_Position.x = ...`, the real shape a real
        // `dEQP-VK.mesh_shader.ext.smoke.fast_lib.depth_only_*_position_
        // components` mesh entry's own per-component position write
        // compiles into, once `outIndex` itself -- unlike every other
        // constant-vertex-index test in this file -- is a genuinely
        // dynamic per-invocation value): one more constant index beyond
        // the struct member already peeled above, selecting a lane within
        // that member's own vector type. Missing this case fell through
        // to the `return std::nullopt` below, leaving the whole access
        // unrewritten and surfacing later as
        // `feme-graphics-validate-stage`'s "unresolved stage-IO
        // global-variable access" diagnostic -- exactly what this
        // milestone's own real CTS failures hit.
        ByteOffset += Idx * DL.getTypeAllocSize(VecTy->getElementType());
        CurTy = VecTy->getElementType();
      } else {
        return std::nullopt;
      }
      continue;
    }
    // (Roadmap H92) The one non-constant index left, other than the
    // vertex index already peeled above: must directly select either a
    // row within an array (`RowIndex`) or, (Roadmap L348) a lane within a
    // trailing vector (`Component`, mirroring
    // `DynamicRowIndexedAccess::DynamicComponent`'s identical role) --
    // and must be the final index either way, since neither an array row
    // nor a vector lane has any further nesting to walk into.
    if (RowIndex || Component || std::next(IdxIt) != GEP->idx_end())
      return std::nullopt;
    if (isa<ArrayType>(CurTy))
      RowIndex = *IdxIt;
    else if (isa<FixedVectorType>(CurTy))
      Component = *IdxIt;
    else
      return std::nullopt;
  }
  // (Roadmap H110) A constant vertex index with no further non-constant
  // `RowIndex`/`Component` is a fully constant-offset access after all --
  // leave it for the ordinary constant-offset path
  // (`getStageIOBaseAndOffset`) to resolve, exactly as before this
  // roadmap entry. Only a constant vertex index *paired with* a
  // genuinely dynamic `RowIndex` (e.g. `ls[0].location_var[i]`, a
  // per-primitive output block with exactly one primitive -- so the
  // outer index is always the compile-time constant `0` -- whose one
  // struct member is itself an array written through a loop-carried `i`)
  // or `Component` (Roadmap L348, e.g. `gl_out[0].myOut[dynamicLane]`)
  // needs this function's own result: either one is a non-constant index
  // `getStageIOBaseAndOffset` cannot fold at all, but the outer
  // per-vertex dimension is not itself dynamic, so it was never
  // `getDynamicRowIndexedAccess`'s shape either (that function explicitly
  // excludes any `isDynamicIndexedArrayGlobal` global, to avoid
  // double-recognizing this function's own genuinely dynamic-vertex-index
  // shape) -- previously falling through both functions entirely
  // unresolved.
  if (ConstantVertexIndex && !RowIndex && !Component)
    return std::nullopt;
  return DynamicVertexIndexedAccess{GV, VertexIndex, ByteOffset, RowIndex,
                                    Member, {}, Component};
}

/// (Roadmap H7w) `gl_ClipDistance`/`gl_CullDistance` (or any other
/// stage-IO element whose own declared type is an array) addressed
/// through a non-constant index into that array's own row dimension --
/// e.g. `gl_ClipDistance[i]` with a loop-carried `i`, the shape a real
/// `dEQP-VK.clipping.user_defined.clip_distance_dynamic_index.*` vertex
/// shader compiles into -- as opposed to `getDynamicVertexIndexedAccess`'s
/// own non-constant *outer* per-vertex/per-primitive array dimension
/// (roadmap H5b/H6b). This shape is rooted directly at the stage-IO
/// global itself (no per-vertex array dimension to peel first), with
/// every index up to the array's own row dimension constant and only that
/// one final index non-constant. `getStageIOBaseAndOffset`'s
/// `stripAndAccumulateConstantOffsets` walk cannot fold a non-constant
/// index at all, so a `GetElementPtrInst` with one is left entirely
/// unresolved by every path that predates this one -- exactly the shape
/// that first hit `ValidateStagePass`'s "unresolved stage-IO
/// global-variable access" diagnostic in that real CTS case.
///
/// Deliberately excludes any global `getDynamicVertexIndexedAccess`
/// already recognizes (`isDynamicIndexedArrayGlobal`), so a genuinely
/// per-vertex-/per-primitive-arrayed global's own outer dimension is
/// never double-recognized as a member's own row dimension instead.
///
/// (Roadmap H115/H117/H118) A genuine multi-member nested struct (or
/// array-of-struct) reached through the array's own row dimension is
/// modeled too, via `collectDynamicRowTerms` below: one further constant
/// index selecting a member within it (e.g. `blockSa[i].x`), or -- if
/// that member is itself array-typed -- one further *non-constant* index
/// into it too (`blockSa[i].z[j]`, two independently dynamic indices
/// combining into one flattened `Row`). Returns `std::nullopt` if \p Ptr
/// is not one of these shapes.
/// (Roadmap H115/H117/H118) Recursively walks the GEP indices from \p It
/// to \p End against \p Ty, mirroring `resolveNestedStageIOField`'s own
/// compile-time-`Residual`-based recursion but over a GEP's own index
/// sequence instead, to support a genuine multi-member nested struct (or
/// array-of-struct) member reached through one or more genuinely
/// non-constant (dynamic) indices -- e.g. `blockSa[gl_InvocationID].z[j]`,
/// the real shape a `dEQP-VK.tessellation.user_defined_io.per_patch_block`
/// tessellation-control shader's own per-invocation array-of-struct member
/// write takes: `gl_InvocationID` selects which `blockSa` instance, and a
/// second, independently loop-carried `j` selects a row within that
/// instance's own `z` member, which is itself a two-element array. Every
/// non-constant index found is appended to \p Terms as an (index,
/// multiplier) pair, where the multiplier is that index's own leaf-
/// specific `RowCount` -- the same quantity `resolveNestedStageIOField`
/// computes to scale an *enclosing* array-of-struct level's own instance
/// index -- so that summing `Terms[i].first * Terms[i].second` (order
/// irrelevant, addition being commutative) over every term yields the
/// final flattened `Row`, without this function itself needing to build
/// any `mul`/`add` IR -- `combineDynamicRowTerms` below does that once, at
/// the one call site that actually needs a materialized `Value*`. \p
/// IDStart accumulates this leaf's own starting `ElementID` offset,
/// exactly like `resolveNestedStageIOField`'s identically-named field.
/// Returns this leaf's own `RowCount` (unused by the top-level caller, but
/// needed by an enclosing recursive call the same way
/// `resolveNestedStageIOField` needs it), or `std::nullopt` if the
/// remaining indices are not a supported shape (a non-constant index into
/// anything but an array or vector, or a constant index into anything
/// but a struct, array, or vector).
///
/// (Roadmap L138) Any index -- constant or non-constant -- whose current
/// type \p Ty is a `FixedVectorType` selects a *lane* within an array
/// element's own vector, rather than a row within a further array
/// dimension, and is recognized via \p DynamicComponent: e.g.
/// `fs_in_pos_screen_centroid[1][component]`, the real shape a
/// `dEQP-VK.pipeline.*.multisample_interpolation.
/// centroid_interpolation_consistency.*` fragment shader's own
/// push-constant-selected component read compiles into (array index `1`
/// constant, component index dynamic). (Roadmap L140) A *constant* lane
/// select following a *dynamic* array index -- e.g.
/// `inPosScreenArr[index].y`'s trailing `.y`, where `index` is itself
/// loop/computation-carried -- takes this same branch too (checked ahead
/// of the plain constant-index-into-struct/array branch below, which has
/// no notion of a vector lane and would otherwise reject it): \p
/// DynamicComponent, despite its name, may end up holding either a
/// `ConstantInt` or a genuinely dynamic `Value*` lane index -- every
/// consumer already normalizes it via a plain `CreateZExtOrTrunc`, which
/// works identically for both. Unlike an array row index, a vector lane
/// index is not folded into \p Terms/`Row` at all -- it has its own,
/// separate `StageIOAccess::Component` operand downstream (see
/// `resolveStageIOAccess`'s own `getDynamicRowIndexedAccess` branch) -- so
/// this must be the final index (a vector has no further nesting to walk
/// into), and only one such lane-select is recognized per access (\p
/// DynamicComponent must still be null on entry). Left unset (null)
/// whenever no vector-lane index is found, matching every existing caller
/// that does not yet expect one (`getDynamicVertexIndexedAccess`'s own
/// probe declines this shape outright rather than silently dropping it,
/// see that call site's own comment).
///
/// (Roadmap L272) Forward-declared here (defined below, alongside
/// `resolveRowComponent`'s own identical use of both) so
/// `getDynamicRowIndexedAccess`'s dynamic-lane-vs-dynamic-row
/// disambiguation can self-discover which of a narrow vector's two
/// candidate real strides -- packed (tight) or padded (ABI-aligned) --
/// actually matches a given byte-array GEP wrapper's own width, exactly
/// like `resolveRowComponent`'s own array-peeling loop does for the
/// ordinary constant-offset path. See that function's own comment for
/// why neither candidate alone is reliable: which one a given access's
/// own GEP was generated against depends on which `DataLayout` happened
/// to be attached to the module at that GEP's own construction/folding
/// time, not on any recoverable static property of the accessed global.
uint64_t getPackedElementSize(Type *Ty, const DataLayout &DL);
uint64_t getPaddedElementSize(Type *Ty, const DataLayout &DL);

std::optional<uint32_t> collectDynamicRowTerms(
    Type *Ty, User::op_iterator &It, User::op_iterator End,
    uint32_t &IDStart, SmallVectorImpl<std::pair<Value *, uint64_t>> &Terms,
    Value *&DynamicComponent) {
  if (It == End)
    return getStageIORowShape(Ty).RowCount;
  Value *Idx = It->get();
  // (Roadmap L140) An index into a vector -- constant or non-constant --
  // selects a lane, not a row: must be the final index, and only one such
  // lane-select is supported per access. Checked ahead of the
  // constant-index branch below so a *constant* lane select (e.g. the
  // trailing `.y` in `inPosScreenArr[index].y`, where `index` is itself
  // dynamic) is recognized the same way a dynamic one already is, rather
  // than falling into the constant-index branch's `StructType`/`ArrayType`-
  // only handling and spuriously returning `std::nullopt` for a vector.
  if (isa<FixedVectorType>(Ty)) {
    if (DynamicComponent || std::next(It) != End)
      return std::nullopt;
    ++It;
    DynamicComponent = Idx;
    return getStageIORowShape(Ty).RowCount;
  }
  if (auto *CI = dyn_cast<ConstantInt>(Idx)) {
    uint64_t I = CI->getZExtValue();
    ++It;
    if (auto *ST = dyn_cast<StructType>(Ty)) {
      if (I >= ST->getNumElements())
        return std::nullopt;
      // (Roadmap L226) Same generalized pad-skip as
      // `resolveOffsetWithinElement`'s/`resolveNestedStageIOField`'s own
      // `IDStart` loops -- a block (or a genuine multi-member nested
      // struct) can carry its own synthetic `[N x i8]` alignment-gap pad
      // field, which contributes no `ElementIDs` entry at all, so must
      // not be counted as a leaf here either (previously it always was,
      // making `IDStart` -- and thus the final `Member` index this
      // function ultimately reports -- wrongly too large by one for
      // every pad field preceding the selected member, exactly the shape
      // `dEQP-VK.tessellation.user_defined_io.*`'s `patch out` interface
      // blocks hit: a genuine multi-member nested-struct array member
      // (`blockSa`) reached only after a manual alignment pad, itself
      // containing another manual alignment pad before its own doubly-
      // dynamic-indexed array member (`z`), each miscounted pad silently
      // pushing `IDStart` out of `ElementIDs[GV]`'s real bounds and so
      // failing `resolveStageIOAccess`'s own bounds check, leaving the
      // access unconverted and the stage-IO global's storage undefined
      // at JIT link time).
      for (unsigned J = 0; J != I; ++J) {
        if (isStageIOPadField(ST->getElementType(J)))
          continue;
        IDStart += getStageIOLeafElementCount(ST->getElementType(J));
      }
      assert(!isStageIOPadField(ST->getElementType(I)) &&
            "load/store into a stage-IO block's own synthetic pad field");
      return collectDynamicRowTerms(ST->getElementType(I), It, End, IDStart,
                                    Terms, DynamicComponent);
    }
    if (auto *ArrTy = dyn_cast<ArrayType>(Ty))
      return collectDynamicRowTerms(ArrTy->getElementType(), It, End, IDStart,
                                    Terms, DynamicComponent);
    return std::nullopt;
  }
  // A non-constant index must otherwise select a row within an array.
  auto *ArrTy = dyn_cast<ArrayType>(Ty);
  if (!ArrTy)
    return std::nullopt;
  ++It;
  std::optional<uint32_t> InnerRowCount = collectDynamicRowTerms(
      ArrTy->getElementType(), It, End, IDStart, Terms, DynamicComponent);
  if (!InnerRowCount)
    return std::nullopt;
  Terms.emplace_back(Idx, *InnerRowCount);
  return static_cast<uint32_t>(ArrTy->getNumElements()) * *InnerRowCount;
}

/// Materializes `collectDynamicRowTerms`'s own flat (index, multiplier)
/// list into a single `Value*` via \p B: `Terms[0].first *
/// Terms[0].second + Terms[1].first * Terms[1].second + ...`, skipping
/// the multiply entirely for a unit multiplier (the common single-term
/// case, e.g. plain `gl_ClipDistance[i]`, matching the plain `RowIndex =
/// *IdxIt` this function's own predecessor used before roadmap
/// H115/H117/H118 taught it to combine more than one dynamic index).
Value *combineDynamicRowTerms(
    IRBuilderBase &B, ArrayRef<std::pair<Value *, uint64_t>> Terms) {
  Value *Row = nullptr;
  for (auto &[Idx, Multiplier] : Terms) {
    Value *Term = B.CreateZExtOrTrunc(Idx, B.getInt32Ty());
    if (Multiplier != 1)
      Term = B.CreateMul(Term, B.getInt32(Multiplier));
    Row = Row ? B.CreateAdd(Row, Term) : Term;
  }
  return Row;
}

/// (Roadmap L345) `collectDynamicRowTerms`'s own `It == End` base case
/// folds the *entire remaining* `RowCount` of whatever type is left over
/// at that point into the returned term's multiplier, on the assumption
/// that the dynamic index(es) it threads through `Terms` always resolve
/// all the way down to a genuine scalar/vector leaf (matching every
/// existing H115/H117/H118 example in this file's own comments, e.g.
/// `blockSa[i].z[j]`) -- so the flat `Row` `combineDynamicRowTerms`
/// produces is meant to be used AS-IS, with no further per-level
/// `Row * RE + R` scaling expected from `storeStageIOValue`/
/// `loadStageIOValue`'s own recursion (they will simply hit their scalar
/// base case immediately). That assumption breaks for a self-indexed
/// dynamic array whose *element* type is itself still a matrix/array
/// (e.g. `in_te_data0[gl_InvocationID] = someMat4x3`, where
/// `in_te_data0`'s declared type is `[N x [4 x vec3]]`): there,
/// `collectDynamicRowTerms` returns after consuming only the outer `[N x
/// ...]` dimension (its own `It == End` base case fires on the *inner*
/// `[4 x vec3]` mat4x3 type, which is not a leaf), folding that inner
/// type's own `RowCount` (4) into the term's multiplier -- so `RowIndex`
/// comes out as `gl_InvocationID * 4` already. `storeStageIOValue`/
/// `loadStageIOValue` then independently recurse into that *same*
/// `[4 x vec3]` `ValueTy` to decompose its own 4 matrix columns, which
/// (by design, for the unrelated "array of block instances" shape
/// `resolveOffsetWithinElement`'s own `BlockInstance` folding feeds a
/// deliberately *unscaled* coarse instance index into) multiplies
/// whatever `Row` it is given by that same `RowCount` (4) *again* before
/// adding each column's own index -- a double-scaling that silently
/// produces `gl_InvocationID * 16` instead of `gl_InvocationID * 4`,
/// overrunning the element's real storage (`RowCount == 12`, i.e. `3
/// invocations * 4 columns`) and corrupting whatever follows it. Since
/// every existing (working) multi-term use of `combineDynamicRowTerms`
/// resolves to a genuine leaf (`getStageIORowShape(ValueTy).RowCount ==
/// 1`, a no-op division below), it is always safe to divide the combined
/// `Row` back down by `ValueTy`'s own `RowCount` whenever that is not 1,
/// undoing exactly the one extra scaling step
/// `storeStageIOValue`/`loadStageIOValue`'s own recursion is about to
/// re-apply, recovering the plain, unscaled `gl_InvocationID` seed their
/// `Row * RE + R` convention actually expects.
Value *unscaleDynamicRowForValueTy(IRBuilderBase &B, Value *Row,
                                   Type *ValueTy) {
  if (!Row)
    return Row;
  uint32_t ValueRowCount = getStageIORowShape(ValueTy).RowCount;
  if (ValueRowCount <= 1)
    return Row;
  return B.CreateUDiv(Row, B.getInt32(ValueRowCount));
}

struct DynamicRowIndexedAccess {
  GlobalVariable *GV;
  /// The index into \p GV's own per-member `ElementIDs` slice (in
  /// `resolveStageIOAccess`'s own `ElementIDs` map) the constant/struct
  /// prefix and any genuine multi-member nested struct member selects --
  /// `0` for a plain, non-block stage-IO global, which only ever has one.
  unsigned Member;
  /// One (index, multiplier) pair per dynamic index found, in whatever
  /// order `collectDynamicRowTerms` happened to append them -- see its
  /// own comment for why summing `Terms[i].first * Terms[i].second` is
  /// order-independent and always yields the correct flattened `Row`.
  SmallVector<std::pair<Value *, uint64_t>, 2> Terms;
  /// (Roadmap L138) The final index, if any, that dynamically selects a
  /// lane within a vector-typed leaf (rather than a row within a further
  /// array dimension) -- e.g. `fs_in_pos_screen_centroid[1][component]`'s
  /// own `component` operand. Null for every shape with no such lane
  /// select, matching every existing caller's expectations.
  Value *DynamicComponent = nullptr;
};

std::optional<DynamicRowIndexedAccess>
getDynamicRowIndexedAccess(Value *Ptr, const DataLayout &DL,
                          ShaderStage Stage) {
  // (Roadmap L138) `SPIRVToLLVMPatterns.cpp`'s `StageIOArrayAccessChainPattern`
  // builds one single, uniformly-typed `getelementptr` for an entire
  // `spirv.AccessChain` -- including a final index that dynamically
  // selects a lane within a vector-typed leaf (e.g.
  // `fs_in_pos_screen_centroid[1][component]`) -- at the MLIR `llvm`-
  // dialect level. But translating that particular shape on to a real
  // `llvm::GetElementPtrInst` does not preserve it: MLIR's own
  // `LLVM::GEPOp`-to-`llvm::GetElementPtrInst` translation cannot express
  // a *non-constant* index navigating through a fixed-vector type (only
  // array/struct levels survive that translation with a dynamic index
  // intact), so it instead peels that one final index off into its own,
  // separate, byte-scaled `getelementptr` wrapping an otherwise-ordinary
  // constant-offset chain into the real stage-IO global
  // (`getStageIOBaseAndOffset`'s own shape) -- confirmed against this
  // exact CTS shader's own real compiled IR (`dEQP-VK.pipeline.
  // fast_linked_library.multisample_interpolation.
  // centroid_interpolation_consistency.pushc_component_0`, roadmap
  // L137): `getelementptr [4 x i8], ptr (getelementptr inbounds nuw (i8,
  // ptr @spirv_var_31, i64 8)), i64 %component`. The wrapper's own
  // "source element type" is a synthetic `[N x i8]` array, `N` == that
  // vector's own per-lane byte size (`4` for an `f32`/`i32` lane); the
  // single GEP index it carries is *already* exactly the raw lane
  // (`Component`) index `StageIOAccess` needs, unscaled, since indexing
  // "lane `i`" is already this whole shape's own meaning (the byte
  // scaling itself comes from `[N x i8]`'s own per-element size, not from
  // any further transform this code needs to apply).
  //
  // This is tried first, ahead of the ordinary typed-GEP walk below,
  // since real compiled IR for this shape never takes that ordinary path
  // at all (a genuinely typed, dynamically-vector-indexed `getelementptr`
  // like `collectDynamicRowTerms`'s own `FixedVectorType` branch expects
  // is not what this translation produces in practice) -- only a
  // synthetic, non-stage-IO test IR module could construct that shape
  // directly, which is why `collectDynamicRowTerms`'s own branch is kept
  // too, rather than replaced by this one.
  if (auto *OuterGEP = dyn_cast<GetElementPtrInst>(Ptr)) {
    auto *ByteArrTy = dyn_cast<ArrayType>(OuterGEP->getSourceElementType());
    Value *DynamicLane = nullptr;
    if (OuterGEP->getNumIndices() == 1 && ByteArrTy &&
        ByteArrTy->getElementType()->isIntegerTy(8))
      DynamicLane = *OuterGEP->idx_begin();
    if (DynamicLane && !isa<ConstantInt>(DynamicLane)) {
      std::optional<std::pair<GlobalVariable *, uint64_t>> BaseAndOffset =
          getStageIOBaseAndOffset(OuterGEP->getPointerOperand(), DL);
      if (!BaseAndOffset)
        return std::nullopt;
      auto [GV, ByteOffset] = *BaseAndOffset;
      unsigned AddrSpace = 0;
      if (!isSPIRVStageIOGlobal(GV, AddrSpace) ||
          isDynamicIndexedArrayGlobal(GV, AddrSpace, Stage))
        return std::nullopt;
      // Walk `GV`'s own array levels (the common shape for a plain,
      // non-block arrayed varying -- e.g. `centroid in vec2
      // fs_in_pos_screen_centroid[2]`) folding each level's own instance
      // index into `Row`, until landing exactly on a vector-typed leaf
      // with no byte residual left over -- the vector `DynamicLane`
      // itself selects a lane within. A block member (more than one
      // `ElementID`) or any other shape is left for a future extension
      // (out of `L137`'s own scope): returns `std::nullopt`, exactly
      // like every other unrecognized pointer this function rejects.
      //
      // (Roadmap L257) This same synthetic `[N x i8]` byte-flattened GEP
      // shape is *also* what a genuinely dynamic *array-element* index
      // into an array-of-vector varying compiles to -- e.g. `vec2
      // var[4]; ...; var[dynamicIdx] = ...`
      // (`dEQP-VK.glsl.indexing.varying_array.vec2_dynamic_write_
      // dynamic_read`'s own real shape) -- not just a dynamic vector-
      // lane select. The two are told apart by `N` itself: a lane select
      // has `N` == one scalar lane's own byte size (`4` for an
      // `f32`/`i32` lane, this whole function's original, only
      // previously-modeled shape); a whole-row (array-element) select
      // instead has `N` == that *array level's own element size* (`8`
      // for a `vec2` row, confirmed against this exact CTS case's real
      // compiled IR). Walking `GV`'s own array levels below checks each
      // level's element size against `N` as it goes, and folds the
      // level whose size matches into `Terms` as a genuine dynamic `Row`
      // term (with `DynamicComponent` left null, since the whole row --
      // not a further lane within it -- was already what `DynamicLane`
      // selected) rather than misattributing it to `DynamicComponent`
      // unconditionally regardless of `N`, as this function did before
      // this fix (leaving every whole-row dynamic-array-index write
      // silently mis-targeted at whatever row 0's own first lane
      // happened to be, rather than the real target row).
      Type *Ty = GV->getValueType();
      // A single-member interface block (`out Block { T x[N]; } b[]`) is one
      // signature element; its lone member's array levels are the rows.
      while (auto *StructTy = dyn_cast<StructType>(Ty)) {
        if (StructTy->getNumElements() != 1)
          return std::nullopt;
        Ty = StructTy->getElementType(0);
      }
      uint64_t Row = 0;
      uint64_t Residual = ByteOffset;
      Value *DynamicRowIndex = nullptr;
      uint64_t DynamicRowMultiplier = 1;
      while (auto *ArrTy = dyn_cast<ArrayType>(Ty)) {
        // (Roadmap L272) Neither a single `DL.getTypeAllocSize` candidate
        // nor a single per-global heuristic reliably predicts which real
        // stride this particular array level's own accesses were
        // generated against: a narrow (3-wide) vector row may bake
        // either its packed (tight) or padded (ABI-aligned) size
        // depending on which `DataLayout` happened to be attached to the
        // module at whichever lowering/materialization step produced
        // this exact GEP -- see `resolveRowComponent`'s own comment for
        // the full root-cause explanation, which applies identically
        // here. Try both candidates: `ByteArrTy`'s own width tells which
        // one `DynamicLane` was actually scaled by (checked first, since
        // it must not consume `Residual`), and, if neither/both match
        // ambiguously, `Residual`'s own divisibility (mirroring
        // `resolveRowComponent`'s own `PackedValid`/`PaddedValid` check)
        // picks between the two for an ordinary constant array level.
        uint64_t PackedSize = getPackedElementSize(ArrTy->getElementType(), DL);
        uint64_t PaddedSize = getPaddedElementSize(ArrTy->getElementType(), DL);
        if (!PackedSize || !PaddedSize)
          return std::nullopt;
        uint64_t N = ByteArrTy->getNumElements();
        if (!DynamicRowIndex && (PackedSize == N || PaddedSize == N)) {
          // `DynamicLane` itself selects this array level's own instance
          // index, not a byte residual -- do not consume `Residual` for
          // it. Bail rather than risk a mis-flattened `Row` if another
          // *further-nested* array level would need walking too (not
          // exercised by any real shape yet): only a single, outermost
          // dynamically-indexed array level (with any further nesting
          // strictly constant, i.e. this loop's next iteration lands
          // directly on `ArrTy`'s own element type below) is modeled.
          DynamicRowIndex = DynamicLane;
          DynamicRowMultiplier =
              getStageIORowShape(ArrTy->getElementType()).RowCount;
          Ty = ArrTy->getElementType();
          if (isa<ArrayType>(Ty))
            return std::nullopt;
          continue;
        }
        bool PackedValid = Residual % PackedSize == 0 &&
                           Residual / PackedSize < ArrTy->getNumElements();
        bool PaddedValid = Residual % PaddedSize == 0 &&
                           Residual / PaddedSize < ArrTy->getNumElements();
        uint64_t ElemSize;
        if (PackedValid != PaddedValid)
          ElemSize = PackedValid ? PackedSize : PaddedSize;
        else if (PackedValid)
          ElemSize = PackedSize;
        else
          return std::nullopt;
        uint64_t Idx = Residual / ElemSize;
        if (Idx >= ArrTy->getNumElements())
          return std::nullopt;
        Row = Row * ArrTy->getNumElements() + Idx;
        Residual -= Idx * ElemSize;
        Ty = ArrTy->getElementType();
      }
      if (Residual != 0)
        return std::nullopt;
      SmallVector<std::pair<Value *, uint64_t>, 2> Terms;
      if (DynamicRowIndex) {
        if (!isa<FixedVectorType>(Ty) && !Ty->isFloatingPointTy() &&
            !Ty->isIntegerTy())
          return std::nullopt;
        if (Row)
          Terms.emplace_back(
              ConstantInt::get(Type::getInt32Ty(Ptr->getContext()), Row),
              DynamicRowMultiplier);
        Terms.emplace_back(DynamicRowIndex, DynamicRowMultiplier);
        return DynamicRowIndexedAccess{GV, /*Member=*/0, std::move(Terms),
                                       /*DynamicComponent=*/nullptr};
      }
      if (!isa<FixedVectorType>(Ty))
        return std::nullopt;
      if (Row)
        Terms.emplace_back(
            ConstantInt::get(Type::getInt32Ty(Ptr->getContext()), Row), 1);
      return DynamicRowIndexedAccess{GV, /*Member=*/0, std::move(Terms),
                                     DynamicLane};
    }
  }

  auto *GEP = dyn_cast<GetElementPtrInst>(Ptr);
  if (!GEP)
    return std::nullopt;
  auto *GV = dyn_cast<GlobalVariable>(GEP->getPointerOperand());
  unsigned AddrSpace = 0;
  if (!isSPIRVStageIOGlobal(GV, AddrSpace) ||
      isDynamicIndexedArrayGlobal(GV, AddrSpace, Stage))
    return std::nullopt;

  auto IdxIt = GEP->idx_begin();
  auto *OuterIdx = dyn_cast<ConstantInt>(*IdxIt);
  if (!OuterIdx || !OuterIdx->isZero())
    return std::nullopt;
  ++IdxIt;

  uint32_t IDStart = 0;
  SmallVector<std::pair<Value *, uint64_t>, 2> Terms;
  Value *DynamicComponent = nullptr;
  std::optional<uint32_t> RowCount =
      collectDynamicRowTerms(GV->getValueType(), IdxIt, GEP->idx_end(),
                             IDStart, Terms, DynamicComponent);
  // (Roadmap L138) At least one of `Terms`/`DynamicComponent` must be
  // non-empty/non-null -- an access with no dynamic index in it at all
  // would have already resolved via the ordinary constant-offset path
  // (`getStageIOBaseAndOffset`), so reaching here with neither means
  // something else entirely failed to legalize, not a shape this function
  // itself should claim.
  if (!RowCount || (Terms.empty() && !DynamicComponent))
    return std::nullopt;
  return DynamicRowIndexedAccess{GV, IDStart, std::move(Terms),
                                 DynamicComponent};
}

/// (Roadmap L47) A task/mesh entry's own bounded payload
/// (`TaskPayloadWorkgroupEXT`, address space 14, see `isTaskPayloadGlobal`)
/// accessed through a genuinely dynamic index into one of its own array
/// members -- e.g. `payload.branch[gl_LocalInvocationIndex]`, the shape a
/// real `dEQP-VK.mesh_shader.ext.query.*.task_mesh.*` CTS case's own
/// per-invocation payload write takes -- rather than the
/// compile-time-constant offset `getStageIOBaseAndOffset` resolves. Mirrors
/// `getDynamicRowIndexedAccess`'s own shape (a `GetElementPtrInst` rooted
/// at the global, first index constant zero, every index up to one final
/// array dimension constant, and exactly that one final index
/// non-constant, which must be the last index of the GEP) but, unlike
/// that function, computes a real dynamic *byte* offset `Value*` directly
/// instead of returning a (global, member, index) tuple: a task payload
/// has no per-member `ElementIDs` slice of its own to select into the way
/// an ordinary stage-IO block does -- `loadTaskPayloadValue`/
/// `storeTaskPayloadValue` address it by plain byte offset alone (see
/// their own comments), so the byte offset is what every caller actually
/// needs. \p B is used to build the (constant-folding, when every operand
/// happens to be constant) multiply/add math this needs -- it is expected
/// to be positioned at the load/store instruction that will consume the
/// result, which the GEP \p Ptr resolves through always dominates.
/// Returns `std::nullopt` if \p Ptr is not this exact shape (not a
/// task-payload global at all, has more than one non-constant index, or
/// that index is not the array-selecting one / not the final index).
std::optional<std::pair<GlobalVariable *, Value *>>
getTaskPayloadDynamicOffsetAccess(IRBuilderBase &B, Value *Ptr,
                                  const DataLayout &DL) {
  auto *GEP = dyn_cast<GetElementPtrInst>(Ptr);
  if (!GEP)
    return std::nullopt;
  auto *GV = dyn_cast<GlobalVariable>(GEP->getPointerOperand());
  if (!isTaskPayloadGlobal(GV))
    return std::nullopt;

  auto IdxIt = GEP->idx_begin();
  auto *OuterIdx = dyn_cast<ConstantInt>(*IdxIt);
  if (!OuterIdx || !OuterIdx->isZero())
    return std::nullopt;

  // The resulting byte offset is always `i32`, matching every other
  // `feme.stage.task.payload.{load,store}` offset operand's own
  // convention (`createStageTaskPayloadLoad`/`Store`'s constant-offset
  // overloads build an `i32` too) -- computing directly in `i32` here,
  // rather than round-tripping through the GEP's own (possibly wider)
  // pointer index type, keeps the emitted `mul`/`add` chain minimal (no
  // otherwise-unnecessary intermediate `zext`/`trunc` obscuring it).
  Type *CurTy = GV->getValueType();
  uint64_t ConstOffset = 0;
  Value *DynamicOffset = nullptr;
  for (++IdxIt; IdxIt != GEP->idx_end(); ++IdxIt) {
    if (auto *CI = dyn_cast<ConstantInt>(*IdxIt)) {
      uint64_t Idx = CI->getZExtValue();
      if (auto *ST = dyn_cast<StructType>(CurTy)) {
        const StructLayout *SL = DL.getStructLayout(ST);
        ConstOffset += SL->getElementOffset(Idx);
        CurTy = ST->getElementType(Idx);
        continue;
      }
      if (auto *ArrTy = dyn_cast<ArrayType>(CurTy)) {
        ConstOffset += Idx * DL.getTypeAllocSize(ArrTy->getElementType());
        CurTy = ArrTy->getElementType();
        continue;
      }
      return std::nullopt;
    }
    // The one non-constant index: must directly select an element within
    // an array, and must be the final index -- a component-level index
    // after it is not modeled (matching `getDynamicRowIndexedAccess`'s own
    // narrowing).
    if (DynamicOffset || !isa<ArrayType>(CurTy) ||
        std::next(IdxIt) != GEP->idx_end())
      return std::nullopt;
    auto *ArrTy = cast<ArrayType>(CurTy);
    uint64_t ElemSize = DL.getTypeAllocSize(ArrTy->getElementType());
    Value *Index = B.CreateZExtOrTrunc(*IdxIt, B.getInt32Ty());
    DynamicOffset = B.CreateMul(Index, B.getInt32(ElemSize));
    CurTy = ArrTy->getElementType();
  }
  if (!DynamicOffset)
    return std::nullopt;
  Value *ByteOffset = DynamicOffset;
  if (ConstOffset)
    ByteOffset = B.CreateAdd(ByteOffset, B.getInt32(ConstOffset));
  return std::make_pair(GV, ByteOffset);
}

/// (Roadmap L502) `resolveInterpolantAddress`'s own extractelement-based
/// address reconstruction (`SPIRVToLLVMPatterns.cpp`) for a pull-model
/// interpolation of one constant lane/component of a vector-typed element
/// living inside a dynamically row-indexed array (e.g.
/// `interpolateAtCentroid(arr[dynamicIdx].y)`) produces a *pair* of
/// nested `getelementptr`s rather than one combined access chain: an
/// inner, `[N x i8]`-sourced GEP selecting the dynamic row (the shape
/// `getDynamicRowIndexedAccess`'s own `OuterGEP` branch recognizes),
/// wrapped by an *outer*, plain-`i8`-sourced GEP with one constant index
/// giving the leaf component's raw byte offset within that row (`.y` of
/// a `vec2` -> byte offset 4). Neither `getStageIOGlobal` nor
/// `resolveStageIOAccess` recognize that outer wrapper on its own (it has
/// no `GlobalVariable` pointer operand -- it wraps another `getelementptr`
/// instead), so peel it off \p Ptr here first: both callers only need the
/// *inner* pointer to resolve the global/row this access actually
/// touches, and `resolveStageIOAccess` separately recovers the peeled
/// byte offset itself (`PeeledComponentOffset`) to convert back into a
/// lane index once it already knows the expected leaf type. Returns \p
/// Ptr unchanged, and leaves `PeeledComponentOffset` untouched, if \p Ptr
/// is not this exact shape.
Value *peelConstantComponentGEP(Value *Ptr,
                                std::optional<uint64_t> &PeeledComponentOffset) {
  auto *OuterGEP = dyn_cast<GetElementPtrInst>(Ptr);
  if (!OuterGEP || OuterGEP->getNumIndices() != 1 ||
      !OuterGEP->getSourceElementType()->isIntegerTy(8))
    return Ptr;
  auto *Idx = dyn_cast<ConstantInt>(*OuterGEP->idx_begin());
  if (!Idx)
    return Ptr;
  PeeledComponentOffset = Idx->getZExtValue();
  return OuterGEP->getPointerOperand();
}

/// The stage-IO global \p Ptr addresses, trying
/// `getStageIOBaseAndOffset`'s constant-offset resolution, (roadmap H5b)
/// `getDynamicVertexIndexedAccess`'s dynamic-vertex-indexed one, and
/// (roadmap H7w) `getDynamicRowIndexedAccess`'s dynamic-row-indexed one --
/// every place that only needs to discover *which* global a load/store
/// touches (as opposed to `resolveStageIOAccess`'s full per-instruction
/// resolution) goes through this so no discovery loop below misses a
/// geometry entry's own `gl_in[i]`-shaped access or a
/// `gl_ClipDistance[i]`-shaped one.
GlobalVariable *getStageIOGlobal(Value *Ptr, const DataLayout &DL,
                                 ShaderStage Stage) {
  if (auto BaseAndOffset = getStageIOBaseAndOffset(Ptr, DL))
    return BaseAndOffset->first;
  if (auto Dyn = getDynamicVertexIndexedAccess(Ptr, DL, Stage))
    return Dyn->GV;
  if (auto Dyn = getDynamicRowIndexedAccess(Ptr, DL, Stage))
    return Dyn->GV;
  // (Roadmap L502) See `peelConstantComponentGEP`'s own comment -- a
  // marker call's `Interpolant` reaching a constant lane/component of a
  // dynamically row-indexed array element has one more wrapper GEP to
  // peel before `getDynamicRowIndexedAccess` can recognize the row
  // selection underneath it.
  std::optional<uint64_t> PeeledComponentOffset;
  if (Value *Inner = peelConstantComponentGEP(Ptr, PeeledComponentOffset);
      Inner != Ptr) {
    if (auto Dyn = getDynamicRowIndexedAccess(Inner, DL, Stage))
      return Dyn->GV;
  }
  return nullptr;
}

/// (Roadmap L136) `getStageIOGlobal`'s multi-global counterpart for a
/// load/store whose pointer operand is -- directly, or through a chain of
/// `select`s -- a runtime choice between more than one stage-IO global:
/// the shape LLVM folds a per-branch "read a different varying" `if`/
/// `else` (each arm a single, side-effect-free load of its own distinct
/// global) into (`dEQP-VK.draw.renderpass.output_location.shuffle.
/// inputs-outputs`'s own fragment shader is exactly this: `frag_out0 =
/// cond ? color_in0 : color_in1;`). `getStageIOGlobal` itself only ever
/// resolves to a *single* `GlobalVariable*`, so a `select`-typed pointer
/// (having no one base for any of its three helpers to walk to) resolves
/// to none at all -- silently omitting every global it could still reach
/// from this discovery loop's own `InputGlobals`/`OutputGlobals` entirely,
/// which then never receive an `ElementID` for `resolveSelectedStageIOLoad`
/// (or anything else) to look up later, however that later rewrite itself
/// might handle the `select`. Appends every global reachable through \p
/// Ptr to \p Out, recursing through a nested `select`-of-`select` chain
/// (an `if`/`else if`/`else` ladder's own folded shape) to cover more than
/// two arms.
void collectStageIOGlobalsThroughSelect(Value *Ptr, const DataLayout &DL,
                                        ShaderStage Stage,
                                        SmallVectorImpl<GlobalVariable *> &Out) {
  if (auto *Sel = dyn_cast<SelectInst>(Ptr)) {
    collectStageIOGlobalsThroughSelect(Sel->getTrueValue(), DL, Stage, Out);
    collectStageIOGlobalsThroughSelect(Sel->getFalseValue(), DL, Stage, Out);
    return;
  }
  if (GlobalVariable *GV = getStageIOGlobal(Ptr, DL, Stage))
    Out.push_back(GV);
}

/// One load/store's resolved stage-IO target: the `ElementID` it
/// addresses and the `Row`/`Component` operands to seed
/// `loadStageIOValue`/`storeStageIOValue`'s own recursion with (`nullptr`
/// selects the caller's own default, an ordinary `i32 0`) -- or, for a
/// whole builtin-interface-block aggregate access, every member's
/// `ElementID` at once, for `loadStageIOBlockValue`/
/// `storeStageIOBlockValue`'s own per-member decomposition.
/// (Roadmap H2e) Whether \p ElementIDs' global is `Output`-direction,
/// checked so a load resolving to one can be routed through
/// `ShadowValueMap` instead of a wrong-direction `feme.stage.input.load`.
/// (Roadmap H5b) \p Vertex is non-null for a dynamically-indexed
/// `gl_in[i]`-shaped access, the `Value*` to seed
/// `loadStageIOValue`/`storeStageIOValue`'s own `Vertex` operand with in
/// place of the caller's own default (an ordinary constant `i32 0`).
struct StageIOAccess {
  ArrayRef<uint32_t> ElementIDs;
  Value *Row = nullptr;
  Value *Component = nullptr;
  Value *Vertex = nullptr;
  bool IsOutput = false;
};

enum class SPIRVCanonicalPhase {
  Ordinary,
  HullControlPoint,
  HullPatchConstant,
};

struct SPIRVElementInfo {
  SignatureDirection Direction = SignatureDirection::Input;
  SignatureFrequency Frequency = SignatureFrequency::PerVertex;
  bool FromInputPatch = false;
  bool IsOutput = false;
};

bool isTessFactorSystemValue(SignatureSystemValue Sys) {
  return Sys == SignatureSystemValue::TessFactorEdge ||
         Sys == SignatureSystemValue::TessFactorInside;
}

bool isPatchOutputDecoration(const ParsedSPIRVDecorations &D) {
  if (!D.BuiltIn)
    return D.Patch;
  SignatureSystemValue Sys = getSystemValueForBuiltIn(*D.BuiltIn);
  return D.Patch || isTessFactorSystemValue(Sys);
}

bool isSPIRVGroupSyncBarrier(const CallInst &CI) {
  const Function *Callee = CI.getCalledFunction();
  if (!Callee)
    return false;
  switch (Callee->getIntrinsicID()) {
  case Intrinsic::spv_group_memory_barrier_with_group_sync:
  case Intrinsic::spv_device_memory_barrier_with_group_sync:
  case Intrinsic::spv_all_memory_barrier_with_group_sync:
    return true;
  default:
    break;
  }
  // (roadmap H4b) A real SPIR-V import's own `OpControlBarrier` (the shape
  // a genuine tessellation-control module -- as opposed to the intrinsic
  // form above, which only ever comes from a DXIL/HLSL `GroupMemoryBarrier
  // WithGroupSync()` call -- actually produces) does not lower through
  // either of the `llvm.spv.*.barrier.with.group.sync` intrinsics above at
  // all: `feme::spirv::populateSPIRVToLLVMTargetPatterns` installs no
  // pattern of its own for `spirv::ControlBarrierOp`, so it falls through to
  // MLIR upstream's own default (`mlir/lib/Conversion/SPIRVToLLVM/
  // SPIRVToLLVM.cpp`'s `ControlBarrierPattern`), which lowers it to a call
  // to this exact mangled external declaration
  // (`__spirv_ControlBarrier(int ExecutionScope, int MemoryScope, int
  // Semantics)`) instead. Without recognizing this shape too,
  // `splitTessellationControlEntry` silently never finds the barrier a real
  // SPIR-V tessellation-control module's group sync actually compiles to,
  // and no patch-constant phase is ever split out of one -- a real,
  // previously-undiscovered gap in roadmap H4a's own barrier detection
  // (found while testing H4b's real `vkCreateGraphicsPipelines` path end to
  // end against an actual SPIR-V tessellation-control module rather than
  // the hand-written already-intrinsic-shaped LLVM IR H4a's own unit tests
  // used). Every control barrier is the one splitting point this pass
  // cares about regardless of its own execution/memory scope operands, so
  // no attempt is made to parse them.
  return Callee->getName() == "_Z22__spirv_ControlBarrieriii";
}

SPIRVElementInfo classifySPIRVElement(ShaderStage Stage,
                                      SPIRVCanonicalPhase Phase,
                                      unsigned AddrSpace,
                                      const ParsedSPIRVDecorations &D,
                                      const GlobalVariable *GV = nullptr,
                                      bool HasStoreInPhase = false) {
  SPIRVElementInfo Info;
  Info.Frequency = D.PerPrimitive ? SignatureFrequency::PerPrimitive
                   : D.Patch      ? SignatureFrequency::PerPatch
                                  : SignatureFrequency::PerVertex;
  SignatureSystemValue Sys = D.BuiltIn ? getSystemValueForBuiltIn(*D.BuiltIn)
                                       : SignatureSystemValue::None;
  // (Roadmap H29r) The mesh primitive-index builtins are per-primitive by
  // definition, whether or not the producing SPIR-V bothered to also
  // decorate them `PerPrimitiveEXT` (glslang does not for these three).
  // Nothing may misread this element as per-vertex: it is not attribute
  // storage at all, but its own flat `FemeMeshArgs::PrimitiveIndices`
  // array, keyed off this system value by `MeshOutputWrapperPass`.
  if (Sys == SignatureSystemValue::PrimitiveIndices)
    Info.Frequency = SignatureFrequency::PerPrimitive;
  if (Stage == ShaderStage::Hull &&
      Phase == SPIRVCanonicalPhase::HullPatchConstant) {
    if (AddrSpace == 7) {
      Info.Direction = SignatureDirection::Input;
      // (roadmap H13b) Every genuine per-control-point-addressable input
      // read here -- an ordinary varying (`Sys == None`), or a builtin
      // that is itself an array indexed by control point (`Position`,
      // `ClipDistance`, `CullDistance`; unlike `Location`-linked ordinary
      // varyings, these carry no `Location` of their own, but are read
      // from `gl_in[]`/`InputPatch` the same way) -- is `FromInputPatch`,
      // addressed by `PatchConstantWrapper.cpp`'s `lowerPatchConstantInput
      // Load` the same way regardless of `Location` vs. `SystemValue`
      // linkage. `OutputControlPointID` is the only system value this
      // phase reads that is *not* addressable this way: it is the
      // single, current-invocation-implicit scalar `lowerPatchConstant
      // SystemValue` special-cases (always `0`), never one this phase
      // could read a *different* control point's own copy of.
      Info.FromInputPatch = Sys != SignatureSystemValue::OutputControlPointID;
      if (Sys == SignatureSystemValue::PatchVertices)
        Info.Frequency = SignatureFrequency::PerPatch;
      return Info;
    }
    if (isPatchOutputDecoration(D)) {
      // (Roadmap L344) Mirrors the non-`Patch` cross-invocation-read fix
      // just below (roadmap L339): a `patch`-qualified global this
      // phase's own body never *stores* to (`!HasStoreInPhase`) is a
      // genuine cross-invocation *read* of a value the earlier
      // control-point phase already wrote to real, shared patch storage
      // before the one barrier this phase sits after ran (e.g.
      // `cross_invocation_per_patch`'s own
      // `in_te_data0[(gl_InvocationID + 1) % N]`) -- not an output this
      // phase itself produces, so it is classified `Input`/`PerPatch`
      // here (`isOutputPatchElement` in `PatchPipeline.cpp`'s own
      // sense: the completed, already-committed `OutputPatch` half of
      // this phase's `Input` block, exactly like an ordinary
      // non-`Patch` `InputPatch`/`OutputPatch` varying), which routes
      // the read through `PatchConstantWrapper.cpp`'s own
      // `lowerPatchConstantInputLoad` against real storage
      // (`PatchPipeline.cpp`'s own `HullToPatchConstant`/
      // `PatchConstantInput`, already built and populated from the
      // control-point phase's own output storage for exactly this
      // purpose) instead of the per-function-local, never-written-in-
      // this-phase `ShadowValueMap` the unconditional `PatchOutput`
      // classification below used to force every read of this global
      // through -- the all-or-nothing solid-black-vs-solid-white CTS
      // failure `--deqp-log-images=enable` confirmed.
      //
      // This still leaves the domain stage's own matching `patch in`
      // consumer (reading the *same* `patch out` variable directly, a
      // separate GLSL linking relationship from this phase's own
      // internal read) with no `PatchOutput`-direction producer in
      // *this* phase's own signature at all when `!HasStoreInPhase` --
      // `PatchPipeline.cpp`'s own `PatchConstantToDomain` linking is
      // extended with a hull-stage-output fallback producer search for
      // exactly this case (see its own comment) rather than this
      // classification keeping a second, `PatchOutput`-direction
      // signature element around for it.
      if (!HasStoreInPhase) {
        Info.Direction = SignatureDirection::Input;
        Info.Frequency = SignatureFrequency::PerPatch;
        return Info;
      }
      Info.Direction = SignatureDirection::PatchOutput;
      Info.Frequency = SignatureFrequency::PerPatch;
      Info.IsOutput = true;
      return Info;
    }
    // (Roadmap L339) An address-space-8 global here that is *not*
    // `patch`-decorated (so not a true tess-factor/patch-constant output)
    // is one of three shapes: a synthetic cross-barrier "captured value"
    // global `splitTessellationControlEntry` itself created to forward a
    // pre-barrier per-vertex value back into this phase as a read-only
    // input (tagged `feme.captured.self.index`, see that function's own
    // comment) -- still correctly `Input`; a genuine cross-invocation
    // *read* of another (already-completed) control point's own
    // per-vertex output -- e.g. GLSL's `cross_invocation_per_vertex`
    // shape's own `in_te_data0[(gl_InvocationID + 1) % N]`, defined
    // behavior once the one barrier this phase sits after has run --
    // also `Input` (this phase's own body never *stores* to it, only
    // reads it back, so it is never actually this phase's own output);
    // or a genuine per-vertex output this phase's own body *writes* after
    // the barrier (that same shape's `in_te_data1`). Only \p
    // HasStoreInPhase (whether this phase's own body stores to \p GV at
    // all) distinguishes the latter two -- previously every such global
    // fell into the "input" case unconditionally, silently misclassifying
    // every genuine per-vertex write as an `Input` the output-store
    // lowering could never find a producer direction for
    // (`PatchConstantWrapper.cpp`'s own "masked output store references
    // an unknown patch-output signature element").
    bool IsCapturedValue =
        GV && GV->getMetadata("feme.captured.self.index") != nullptr;
    if (IsCapturedValue || !HasStoreInPhase) {
      Info.Direction = SignatureDirection::Input;
      return Info;
    }
    Info.Direction = SignatureDirection::Output;
    Info.Frequency = SignatureFrequency::PerVertex;
    Info.IsOutput = true;
    return Info;
  }

  if (Stage == ShaderStage::Domain) {
    if (AddrSpace == 8) {
      Info.Direction = SignatureDirection::Output;
      Info.IsOutput = true;
      return Info;
    }
    if (Sys == SignatureSystemValue::DomainLocation ||
        Sys == SignatureSystemValue::PatchVertices ||
        // (Roadmap L81) `SV_PrimitiveID`/`gl_PrimitiveID` is a genuine,
        // pipeline-supplied system value -- this patch's own index within
        // the draw -- never data the patch-constant function computed and
        // forwarded. A real DXC/SPIR-V compile decorates it `Patch`
        // (uniform across the whole patch, like a true patch-constant
        // output), which would otherwise satisfy `isPatchOutputDecoration`
        // below and wrongly demand a `PatchOutput`-direction producer from
        // the patch-constant phase that never exists for it (mirroring
        // roadmap L80's identical Hull-stage-input mistake). Recognized
        // here, alongside `DomainLocation`/`PatchVertices`, the two other
        // domain-stage inputs this pass already knows are synthesized
        // rather than forwarded.
        Sys == SignatureSystemValue::PrimitiveID) {
      Info.Direction = SignatureDirection::Input;
      if (Sys == SignatureSystemValue::PatchVertices ||
          Sys == SignatureSystemValue::PrimitiveID)
        Info.Frequency = SignatureFrequency::PerPatch;
      return Info;
    }
    if (isPatchOutputDecoration(D)) {
      Info.Direction = SignatureDirection::PatchInput;
      Info.Frequency = SignatureFrequency::PerPatch;
      return Info;
    }
    Info.Direction = SignatureDirection::Input;
    return Info;
  }

  Info.Direction =
      AddrSpace == 7 ? SignatureDirection::Input : SignatureDirection::Output;
  Info.IsOutput = AddrSpace == 8;
  if (Stage == ShaderStage::Hull && Sys == SignatureSystemValue::PatchVertices)
    Info.Frequency = SignatureFrequency::PerPatch;
  return Info;
}

bool usesSPIRVStageIO(Function &F) {
  const DataLayout &DL = F.getParent()->getDataLayout();
  for (Instruction &I : instructions(F)) {
    GlobalVariable *GV = nullptr;
    if (auto *LI = dyn_cast<LoadInst>(&I))
      GV = getStageIOGlobal(LI->getPointerOperand(), DL, ShaderStage::Hull);
    else if (auto *SI = dyn_cast<StoreInst>(&I))
      GV = getStageIOGlobal(SI->getPointerOperand(), DL, ShaderStage::Hull);
    unsigned AddrSpace = 0;
    if (isSPIRVStageIOGlobal(GV, AddrSpace))
      return true;
  }
  return false;
}

/// The synthetic `Location` `splitTessellationControlEntry` (roadmap H4c)
/// should hand out to the first captured pre-barrier value it threads
/// through a new patch-shared global -- one past the highest `Location`
/// already decorating any stage-IO global (address space 7/8) anywhere in
/// \p M -- so a fabricated `Location` can never collide with a real
/// varying's own, in either the control-point or the patch-constant
/// phase's own independently-numbered signature.
unsigned computeNextSyntheticLocation(Module &M) {
  unsigned NextLocation = 0;
  auto Bump = [&](const ParsedSPIRVDecorations &D) {
    if (D.Location)
      NextLocation = std::max(NextLocation, *D.Location + 1);
  };
  for (const GlobalVariable &GV : M.globals()) {
    unsigned AddrSpace = 0;
    if (!isSPIRVStageIOGlobal(&GV, AddrSpace))
      continue;
    Bump(parseSPIRVDecorations(GV.getMetadata("spirv.Decorations")));
    if (const MDNode *MemberMD = GV.getMetadata("feme.spirv.MemberDecorations"))
      for (const auto &KV : parseSPIRVMemberDecorations(MemberMD))
        Bump(KV.second);
  }
  return NextLocation;
}

/// A `!spirv.Decorations` metadata node carrying a single `Location`
/// decoration, the same `{(code, arg)...}` shape `parseSPIRVDecorations`
/// reads (see `SPIRVDecorationCode`) -- built by hand here rather than by
/// the SPIR-V-to-LLVM conversion this pass otherwise only ever consumes,
/// since \p Location names a global this pass itself fabricates.
MDNode *createLocationDecoration(LLVMContext &Ctx, uint32_t Location) {
  Type *I32 = Type::getInt32Ty(Ctx);
  Metadata *Entry[] = {
      ConstantAsMetadata::get(ConstantInt::get(I32, SPIRVDecorationLocation)),
      ConstantAsMetadata::get(ConstantInt::get(I32, Location))};
  return MDNode::get(Ctx, {MDNode::get(Ctx, Entry)});
}

/// One address-space-8 stage-IO store's own patch-vs-vertex frequency, or
/// `std::nullopt` if \p SI's target cannot be resolved as a stage-IO
/// global store at all (see `getStageIOGlobal`'s own comment on the three
/// shapes it resolves). (Roadmap H121) An interface block's own members
/// are checked via `parseSPIRVMemberDecorations` rather than
/// unconditionally treated as vertex-frequency: GLSL only lets the
/// `patch` qualifier apply to a whole block, never to one of its members
/// individually, so every member of a genuine `patch out` block (e.g.
/// this milestone's own `TheBlock`-shaped multi-member interface block)
/// carries an identical `Patch` decoration, and checking any one of them
/// (the first found) reflects the whole block's real frequency. A
/// builtin interface block (e.g. `gl_PerVertex`) has no `Patch`-decorated
/// member of its own either way, so this still falls through to the same
/// vertex-frequency answer the old, unconditional `false` gave it --
/// `gl_TessLevelInner`/`gl_TessLevelOuter` are plain globals, never
/// interface-block members, and so never reach this branch at all.
std::optional<bool>
classifyTessControlOutputStoreFrequency(StoreInst &SI, const DataLayout &DL) {
  GlobalVariable *GV =
      getStageIOGlobal(SI.getPointerOperand(), DL, ShaderStage::Hull);
  if (!GV)
    return std::nullopt;
  unsigned AddrSpace = 0;
  if (!isSPIRVStageIOGlobal(GV, AddrSpace) || AddrSpace != 8)
    return std::nullopt;
  if (const MDNode *MemberMD = GV->getMetadata("feme.spirv.MemberDecorations")) {
    for (const auto &KV : parseSPIRVMemberDecorations(MemberMD))
      return isPatchOutputDecoration(KV.second);
    return false;
  }
  ParsedSPIRVDecorations D =
      parseSPIRVDecorations(GV->getMetadata("spirv.Decorations"));
  return isPatchOutputDecoration(D);
}

/// Whether \p F's own address-space-8 stage-IO stores are patch-frequency
/// (`Patch`-decorated or a tess-factor `BuiltIn`), vertex-frequency
/// (everything else), or both -- the classification
/// `splitBarrierlessTessellationControlEntry` needs to decide both
/// *whether* a no-barrier entry needs splitting at all (`SawPatchOutput`)
/// and *how* (`SawNonPatchOutput`, whether it is purely patch-constant or
/// a mix of the two). (Roadmap H9c) Resolves each store's target via
/// `getStageIOGlobal` -- not `getStageIOBaseAndOffset` alone, which only
/// resolves a *constant*-offset access and so misses a genuine per-vertex
/// output written through a dynamic index
/// (`out_color[gl_InvocationID] = ...`,
/// `gl_out[gl_InvocationID].gl_Position = ...`; every real GLSL
/// tessellation-control shader's own per-vertex write takes this shape) --
/// matching every other stage-IO-global-discovery scan in this file.
struct TessControlOutputFrequencies {
  bool SawPatchOutput = false;
  bool SawNonPatchOutput = false;
};

/// Whether \p M declares a Patch-decorated (or tess-factor-`BuiltIn`)
/// address-space-8 output global carrying its own non-`poison` SPIR-V
/// initializer -- i.e. a `gl_TessLevelOuter`/`gl_TessLevelInner` (or
/// `patch out`-block member) whose declared default value alone already
/// satisfies SPIR-V's "every output is written at least once" requirement,
/// without any instruction in any function ever storing to it (roadmap
/// ENV5(a)(4); `dEQP-VK.spirv_assembly.instruction.spirv1p4.entrypoint.
/// tess_con_*entry_point`'s own real shape: a fixed tessellation factor
/// the whole patch always uses, with no per-patch computation of its own).
/// `classifyTessControlOutputs`'s own store-only scan below cannot see
/// this case at all -- there is no store to find -- so a no-barrier entry
/// with only this shape would otherwise be misclassified as "no
/// patch-frequency write at all" (shape (1) below) and left without a
/// `<entry>.patchconstant` sibling, even though `compileAndValidateStages`
/// (GraphicsPipeline.cpp) unconditionally expects one whenever the module
/// declares a Hull stage at all.
bool hasInitializedPatchOutputGlobal(Module &M) {
  for (GlobalVariable &GV : M.globals()) {
    unsigned AddrSpace = 0;
    if (!isSPIRVStageIOGlobal(&GV, AddrSpace) || AddrSpace != 8)
      continue;
    if (!GV.hasInitializer() || isa<PoisonValue>(GV.getInitializer()))
      continue;
    if (const MDNode *MemberMD =
            GV.getMetadata("feme.spirv.MemberDecorations")) {
      for (const auto &KV : parseSPIRVMemberDecorations(MemberMD))
        if (isPatchOutputDecoration(KV.second))
          return true;
      continue;
    }
    if (isPatchOutputDecoration(
            parseSPIRVDecorations(GV.getMetadata("spirv.Decorations"))))
      return true;
  }
  return false;
}

/// A SPIR-V ray query op (imported as a `feme.spv.ray.op.*` call) only
/// reads and writes its own invocation-private query object, so it is not
/// an externally visible side effect. Erasing one would also leave its
/// result (e.g. `OpRayQueryProceedKHR`'s loop condition) as poison.
bool isRayQueryStateCall(const CallInst &CI) {
  const Function *Callee = CI.getCalledFunction();
  return Callee && Callee->getName().starts_with("feme.spv.ray.op.");
}

TessControlOutputFrequencies classifyTessControlOutputs(Function &F) {
  TessControlOutputFrequencies Result;
  const DataLayout &DL = F.getParent()->getDataLayout();
  for (Instruction &I : instructions(F)) {
    auto *SI = dyn_cast<StoreInst>(&I);
    if (!SI)
      continue;
    std::optional<bool> IsPatch =
        classifyTessControlOutputStoreFrequency(*SI, DL);
    if (!IsPatch)
      continue;
    (*IsPatch ? Result.SawPatchOutput : Result.SawNonPatchOutput) = true;
  }
  if (!Result.SawPatchOutput && hasInitializedPatchOutputGlobal(*F.getParent()))
    Result.SawPatchOutput = true;
  return Result;
}

/// (Roadmap L217) `pruneStageIOStoresByFrequency` erases a store outright;
/// the ordinary instructions that used to feed its now-dead `value`
/// operand (an `insertelement`/`getelementptr` chain building up a
/// multi-component value, say) are genuinely no-side-effect and always
/// safe to remove, so this sweep does -- but a `feme.stage.input.load`
/// call anywhere in that chain is not: unlike the other clone's own
/// surviving copy of that same load (kept alive by its own still-live
/// store), this clone's copy is now referenced by nothing at all, yet the
/// call itself is not marked `readnone` (see `getOrInsertStageOp`'s own
/// comment -- no stage op carries any function attributes), so
/// `isInstructionTriviallyDead` alone would refuse to remove it, treating
/// an unknown-attribute external call as though it might have a side
/// effect, and leave it behind with zero remaining uses.
/// `PatchConstantWrapper.cpp`'s own lowering still has to resolve *every*
/// `feme.stage.input.load` it finds -- live or not -- against \p Fn's own
/// signature; a per-vertex (never per-patch) input this clone has no
/// business reading at all (e.g. a `float16.opvectorshuffle.*_tessc`
/// test's `in_color`, read only to compute the per-vertex output color
/// this same prune just erased) was never given a patch-constant-
/// direction signature entry to resolve against in the first place, so
/// this otherwise-harmless leftover load fails outright with `"input load
/// refers to an unknown signature element"` (roadmap L217), aborting
/// pipeline creation for every shader exercising this shape. Special-
/// casing a zero-use `InputLoad` call as removable too (alongside every
/// ordinary trivially-dead instruction) closes the gap; any surviving,
/// still-used address computation is left alone, same as this function's
/// own pre-L217 reasoning about a dead store's leftovers already assumed.
void pruneDeadStageInputLoads(Function &Fn) {
  bool Changed = true;
  while (Changed) {
    Changed = false;
    for (Instruction &I : llvm::make_early_inc_range(instructions(Fn))) {
      if (!I.use_empty())
        continue;
      if (auto *CI = dyn_cast<CallInst>(&I)) {
        StageOpKind Kind;
        if (isStageOpCall(*CI, &Kind) && Kind == StageOpKind::InputLoad) {
          CI->eraseFromParent();
          Changed = true;
          continue;
        }
      }
      if (isInstructionTriviallyDead(&I)) {
        I.eraseFromParent();
        Changed = true;
      }
    }
  }
}


/// (Roadmap H9c) Erases every address-space-8 stage-IO store in \p Fn
/// whose own patch-vs-vertex frequency (`classifyTessControlOutputStore
/// Frequency`) does not match \p KeepPatch, so \p Fn -- one of the two
/// per-frequency-pruned clones `splitBarrierlessTessellationControlEntry`
/// produces for a mixed-frequency, no-barrier entry -- ends up producing
/// only the stage-IO writes that belong to its own phase. A store this
/// cannot resolve as a stage-IO global at all is conservatively left
/// alone. (Roadmap L216) A GLSL/SPIR-V `patch out` variable may be
/// legally read back within the *same* invocation that just wrote it
/// (only a *different* invocation's own write is undefined without a
/// barrier) -- `dEQP-VK.tessellation.tess_io.max_in_out`'s own TCS-side
/// self-check shaders do exactly this, writing a patch output and
/// immediately comparing it against the value just stored. Erasing only
/// the store side of that pattern here, as this function did before this
/// fix, leaves the read-back load in \p Fn (this store's target global
/// is never a per-invocation value \p Fn's own phase produces, so the
/// load itself is not itself patch-vs-vertex-classified and so was never
/// pruned) reading whatever was left over in the never-written global
/// instead of the value \p Fn's own vertex-frequency computation
/// actually depends on -- silently wrong output, not a crash, so this
/// went unnoticed until traced via a numeric before/after comparison.
/// Forwarding the erased store's value to every load of the exact same
/// pointer that it dominates, before erasing it, keeps this same-
/// invocation read-after-write pattern correct in the pruned clone
/// without having to keep the store itself around (which would wrongly
/// resurface as a spurious stage-IO output once `classifySPIRVElement`
/// re-examines this phase's surviving stores). (Roadmap L217)
/// `pruneDeadStageInputLoads` then sweeps up whatever became genuinely
/// dead as a result -- see its own comment for why a
/// `feme.stage.input.load` call in particular cannot be left behind as
/// ordinary dead code the way everything else safely can.
void pruneStageIOStoresByFrequency(Function &Fn, bool KeepPatch) {
  const DataLayout &DL = Fn.getParent()->getDataLayout();
  SmallVector<StoreInst *, 8> ToErase;
  for (Instruction &I : instructions(Fn)) {
    auto *SI = dyn_cast<StoreInst>(&I);
    if (!SI)
      continue;
    std::optional<bool> IsPatch =
        classifyTessControlOutputStoreFrequency(*SI, DL);
    if (IsPatch && *IsPatch != KeepPatch)
      ToErase.push_back(SI);
  }
  if (ToErase.empty())
    return;
  DominatorTree DT(Fn);
  for (StoreInst *SI : ToErase) {
    Value *Ptr = SI->getPointerOperand();
    Value *Stored = SI->getValueOperand();
    for (User *U : llvm::make_early_inc_range(Ptr->users())) {
      auto *LI = dyn_cast<LoadInst>(U);
      if (!LI || LI->getFunction() != &Fn)
        continue;
      if (DT.dominates(SI, LI))
        LI->replaceAllUsesWith(Stored);
    }
    SI->eraseFromParent();
  }
  pruneDeadStageInputLoads(Fn);
}

/// (Roadmap L243) Whether \p F contains a side effect that is neither a
/// classified stage-IO store (already handled correctly by
/// `pruneStageIOStoresByFrequency`'s frequency-based deduplication, since
/// a patch-frequency store is legitimately safe to recompute redundantly
/// once per invocation or once per patch) nor an ordinary write to a
/// Function-local scratch variable (an `alloca`, never itself a side
/// effect visible outside this invocation). This covers an atomic
/// RMW/compare-exchange on a bound resource (the shape
/// `dEQP-VK.pipeline.monolithic.no_position.*.ssbo_writes.*`'s own
/// `atomicAdd(ssbo.counters[...], 1)` takes -- an ordinary
/// `llvm::AtomicRMWInst`, since `AtomicRMWPattern`
/// (`SPIRVToLLVMPatterns.cpp`) lowers `OpAtomicIAdd` directly to one, not
/// through any `feme.stage.*` call), a store through a resource-heap-
/// derived pointer (an `imageStore`-shaped write, were one to appear
/// here), or any other call that is neither a recognized `feme.stage.*`
/// op (`isStageOpCall`) nor provably read-only. GLSL executes a
/// barrierless tessellation-control entry's *whole* body once per real
/// control-point invocation, so any such side effect must run exactly
/// once per real invocation -- unlike a stage-IO store, it cannot safely
/// be left to run an extra time (or zero times) in whichever of the two
/// phases `splitBarrierlessTessellationControlEntry` produces does not
/// happen to match its own invocation multiplicity.
bool hasNonStageIOSideEffect(Function &F) {
  const DataLayout &DL = F.getParent()->getDataLayout();
  for (Instruction &I : instructions(F)) {
    if (isa<AtomicRMWInst>(&I) || isa<AtomicCmpXchgInst>(&I))
      return true;
    if (auto *SI = dyn_cast<StoreInst>(&I)) {
      if (getStageIOGlobal(SI->getPointerOperand(), DL, ShaderStage::Hull))
        continue;
      if (isa<AllocaInst>(getUnderlyingObject(SI->getPointerOperand())))
        continue;
      return true;
    }
    if (auto *CI = dyn_cast<CallInst>(&I)) {
      if (isStageOpCall(*CI) || CI->onlyReadsMemory() ||
          isRayQueryStateCall(*CI))
        continue;
      return true;
    }
  }
  return false;
}

/// (Roadmap L243) Erases every side effect `hasNonStageIOSideEffect` would
/// find from \p Fn -- used only on the patch-constant-phase clone
/// `splitBarrierlessTessellationControlEntry` produces, since that side
/// effect's own single, correct once-per-real-invocation execution
/// already happens in the control-point-phase clone (this same barrier-
/// less split's other half, or \p Fn's own pre-clone original in the
/// once-purely-patch-constant shape): before this fix, a genuine mix left
/// this side effect in *both* clones (executing it an extra, spurious
/// time once per patch on top of its correct once-per-invocation
/// executions -- `got 4 but expected 3` for a 3-output-control-point
/// patch), while the once-purely-patch-constant shape moved the entry's
/// *whole* body, side effect included, into this clone alone while
/// replacing the original with an empty stub (running it only once per
/// patch instead of once per invocation at all -- `got 1 but expected
/// 3`). Any value the erased instruction produced is replaced with
/// `poison` first: unlike an erased stage-IO store's own value (still
/// computed exactly the same way by the surviving clone, so
/// `pruneStageIOStoresByFrequency` can forward it to a same-invocation
/// read-back), a genuine side effect's own result (e.g. an atomic RMW's
/// prior value) is not something this clone can or should reconstruct.
void pruneNonStageIOSideEffects(Function &Fn) {
  const DataLayout &DL = Fn.getParent()->getDataLayout();
  SmallVector<Instruction *, 8> ToErase;
  for (Instruction &I : instructions(Fn)) {
    if (isa<AtomicRMWInst>(&I) || isa<AtomicCmpXchgInst>(&I)) {
      ToErase.push_back(&I);
      continue;
    }
    if (auto *SI = dyn_cast<StoreInst>(&I)) {
      if (getStageIOGlobal(SI->getPointerOperand(), DL, ShaderStage::Hull))
        continue;
      if (isa<AllocaInst>(getUnderlyingObject(SI->getPointerOperand())))
        continue;
      ToErase.push_back(SI);
      continue;
    }
    if (auto *CI = dyn_cast<CallInst>(&I)) {
      if (isStageOpCall(*CI) || CI->onlyReadsMemory() ||
          isRayQueryStateCall(*CI))
        continue;
      ToErase.push_back(CI);
    }
  }
  for (Instruction *I : ToErase) {
    if (!I->use_empty())
      I->replaceAllUsesWith(PoisonValue::get(I->getType()));
    I->eraseFromParent();
  }
  pruneDeadStageInputLoads(Fn);
}

bool buildTessellationPatchProgram(Function &F,
                                   SmallVectorImpl<CallInst *> &Barriers,
                                   Function *&PatchConstantPhase);

/// (Roadmap H4f/H9c) `splitTessellationControlEntry`'s own barrier-based
/// split has nothing to split when \p F has no group-sync barrier at all,
/// but `compileAndValidateStages` (GraphicsPipeline.cpp) unconditionally
/// expects a `<entry>.patchconstant` sibling to exist regardless.
/// `classifyTessControlOutputs` distinguishes three shapes: (1) no
/// patch-frequency write at all -- nothing to split out, \p F is left
/// untouched (`HullStageWithNoBarrierIsNotSplit`); (2) every stage-IO
/// write is patch-frequency and \p F has no other side effect
/// (`isPatchConstantOnlyEntry`, narrowed by roadmap L243's own
/// `hasNonStageIOSideEffect` check) -- \p F is semantically already "the
/// patch-constant phase", so its whole body is moved into a new
/// `<entry>.patchconstant` clone, and \p F itself is replaced with a
/// trivial, empty control-point phase, having no per-vertex output of
/// its own to produce (roadmap H4f,
/// `NoBarrierPatchConstantOnlyEntryIsSplitWhole`); (3) a genuine mix of
/// patch- and vertex-frequency writes, *or* (roadmap L243) shape (2)'s
/// own patch-frequency-only write shape plus some other, non-stage-IO
/// side effect that still needs its own once-per-invocation dispatch (a
/// storage-buffer atomic, say) -- only legal (as shapes (1)/(2) above
/// already are too) when no invocation's own patch- or vertex-frequency
/// write, or other side effect, ever depends on another's, the only
/// synchronization a group-sync barrier could otherwise provide, which by
/// definition cannot happen here since there is none. Unlike shape (2),
/// simply cloning \p F's whole body into the patch-constant phase and
/// leaving \p F otherwise unpruned is *not* sound for this shape (see the
/// roadmap's own H4f history): `classifySPIRVElement`'s
/// `HullPatchConstant`-phase branch treats any non-`patch`-decorated
/// address-space-8 write as a captured cross-barrier value's read-back
/// (`Direction::Input`, never a store), so an unpruned vertex-frequency
/// store surviving into the clone is misclassified -- exactly roadmap
/// H9c's own defect. Instead, both clones are pruned: \p F keeps only its
/// vertex-frequency writes (becoming the real control-point phase, still
/// executed once per control point, so any non-stage-IO side effect of
/// its own is deliberately left alone), and the new clone keeps only the
/// patch-frequency stage-IO writes (becoming the real patch-constant
/// phase, conceptually executed once per patch -- redundantly
/// recomputing whatever inputs it needs from scratch, same as \p F does
/// for its own, since neither can read the other's own values without a
/// barrier anyway) with every non-stage-IO side effect of its own
/// (roadmap L243's `pruneNonStageIOSideEffects`) removed, since \p F's
/// own copy already covers it with the correct multiplicity.
bool splitBarrierlessTessellationControlEntry(Function &F,
                                              Function *&PatchConstantPhase) {
  TessControlOutputFrequencies Freq = classifyTessControlOutputs(F);
  if (!Freq.SawPatchOutput)
    return true;

  // A patch-frequency store whose address is computed at run time (e.g.
  // `gl_TessLevelOuter[gl_InvocationID] = 1`) needs every control point's
  // write, not just the one a single patch-constant invocation would
  // replay. Serialize the patch's invocations when the body allows it.
  const DataLayout &DL = F.getParent()->getDataLayout();
  bool HasDynamicPatchStore = any_of(instructions(F), [&](Instruction &I) {
    auto *SI = dyn_cast<StoreInst>(&I);
    if (!SI || isa<Constant>(SI->getPointerOperand()))
      return false;
    std::optional<bool> IsPatch =
        classifyTessControlOutputStoreFrequency(*SI, DL);
    return IsPatch && *IsPatch;
  });
  if (HasDynamicPatchStore) {
    SmallVector<CallInst *, 1> NoBarriers;
    if (buildTessellationPatchProgram(F, NoBarriers, PatchConstantPhase))
      return true;
  }

  // (Roadmap L243) Checked on `F` before any cloning/pruning below --
  // `hasNonStageIOSideEffect` only needs to see `F`'s own original body,
  // and `PatchConstantPhase` is still an unpruned, identical copy of it
  // at this point either way.
  bool HasSideEffect = hasNonStageIOSideEffect(F);

  PatchConstantPhase =
      Function::Create(F.getFunctionType(), F.getLinkage(), F.getAddressSpace(),
                       (F.getName() + ".patchconstant").str(), F.getParent());
  PatchConstantPhase->setComdat(F.getComdat());

  ValueToValueMapTy VMap;
  for (auto [OldArg, NewArg] : zip(F.args(), PatchConstantPhase->args())) {
    NewArg.takeName(&OldArg);
    VMap[&OldArg] = &NewArg;
  }
  SmallVector<ReturnInst *, 1> Returns;
  CloneFunctionInto(PatchConstantPhase, &F, VMap,
                    CloneFunctionChangeType::LocalChangesOnly, Returns);
  // `CloneFunctionInto` copies every function attribute from `F`,
  // including any `feme.entry.name` stamped by SPIR-V-to-LLVM conversion
  // to preserve the original (possibly-disambiguated-away-from)
  // `OpEntryPoint` Name. That inherited value is stale here: the
  // `.patchconstant` clone is never itself an `OpEntryPoint` target.
  //
  // (Roadmap L485) It still needs its *own* `feme.entry.name`, though,
  // rather than none at all: `compileAndValidateStages` builds the
  // string it looks this clone up by (`<pName>.patchconstant`) from the
  // tessellation-control stage's own `pName` ("main" for every
  // `module.same_module_tessc_tesse*` case), not from `F`'s own,
  // possibly-disambiguated-away-from-"main" LLVM symbol (`F.getName()`
  // is "main_8", not "main", once SPIR-V deserialization has
  // disambiguated a multi-entry-point module's shared "main" `pName`
  // apart -- see `getEntryPointName`'s own comment). Falling back to
  // `getEntryPointName` finding only `PatchConstantPhase->getName()`
  // (`"main_8.patchconstant"`) left `findFunctionByEntryPointName`
  // unable to match the caller's `"main.patchconstant"` lookup key at
  // all, producing a spurious "no hull entry point named
  // 'main.patchconstant'" diagnostic even though this exact clone
  // existed and was otherwise entirely correct. Stamping the clone's own
  // entry name from `F`'s own *entry point* name (not its LLVM symbol)
  // keeps the lookup correct regardless of whether disambiguation ever
  // touched `F`'s own symbol.
  StringRef OriginalEntryName = getEntryPointName(F);
  PatchConstantPhase->removeFnAttr("feme.entry.name");
  PatchConstantPhase->addFnAttr(
      "feme.entry.name", (OriginalEntryName + ".patchconstant").str());

  if (Freq.SawNonPatchOutput || HasSideEffect) {
    // A genuine mix (shape (3) above), or shape (2)'s own patch-frequency-
    // only write shape with some other side effect that still needs its
    // own once-per-invocation dispatch (roadmap L243): prune each clone
    // down to its own phase's own writes, and additionally strip every
    // non-stage-IO side effect out of the patch-constant clone -- `F`'s
    // own copy of it already runs with the correct, once-per-invocation
    // multiplicity.
    pruneStageIOStoresByFrequency(F, /*KeepPatch=*/false);
    pruneStageIOStoresByFrequency(*PatchConstantPhase, /*KeepPatch=*/true);
    pruneNonStageIOSideEffects(*PatchConstantPhase);
    return true;
  }

  // Purely patch-constant (shape (2) above, roadmap H4f): `F` itself
  // becomes the trivial control-point phase, with every one of its
  // stage-IO writes already moved to the patch-constant clone above. It
  // is left with no `!feme.signature` metadata of its own --
  // `feme::cpu::CompiledStage::create` already treats an entirely absent
  // signature identically to an explicitly empty one (roadmap H4g).
  F.deleteBody();
  ReturnInst::Create(F.getContext(),
                     BasicBlock::Create(F.getContext(), "", &F));
  return true;
}

bool isSynchronizationTransparent(const Instruction &I) {
  if (I.mayReadOrWriteMemory() || I.mayHaveSideEffects())
    return false;
  auto *Call = dyn_cast<CallBase>(&I);
  return !Call || (isa<IntrinsicInst>(Call) && !Call->isConvergent() &&
                   isSafeToSpeculativelyExecute(&I));
}

/// A finite loop with no memory operations between identical barriers needs
/// only one synchronization, before the loop's pure computation.
void hoistPureTessellationControlLoopBarriers(Function &F) {
  DominatorTree DT(F);
  LoopInfo LI(DT);
  AssumptionCache AC(F);
  TargetLibraryInfoImpl TLII(F.getParent()->getTargetTriple());
  TargetLibraryInfo TLI(TLII);
  ScalarEvolution SE(F, TLI, AC, DT, LI);
  for (Loop *L : LI.getLoopsInPreorder()) {
    BasicBlock *Preheader = L->getLoopPreheader();
    BasicBlock *Exiting = L->getExitingBlock();
    if (!L->isInnermost() || !Preheader || !Exiting ||
        !SE.getSmallConstantTripCount(L))
      continue;
    SmallVector<CallInst *, 2> Barriers;
    bool CanHoist = true;
    for (BasicBlock *BB : L->blocks()) {
      for (Instruction &I : *BB) {
        if (isa<CondBrInst>(I) || isa<UncondBrInst>(I))
          continue;
        auto *CI = dyn_cast<CallInst>(&I);
        if (CI && isSPIRVGroupSyncBarrier(*CI)) {
          if (CI->hasOperandBundles() ||
              !llvm::all_of(CI->args(),
                            [&](Value *V) { return L->isLoopInvariant(V); }) ||
              (!Barriers.empty() && !CI->isIdenticalTo(Barriers.front()))) {
            CanHoist = false;
            break;
          }
          Barriers.push_back(CI);
        } else if (!isSynchronizationTransparent(I)) {
          CanHoist = false;
          break;
        }
      }
      if (!CanHoist)
        break;
    }
    if (!CanHoist || Barriers.empty() ||
        !DT.dominates(Barriers.front()->getParent(), Exiting))
      continue;
    Barriers.front()->moveBefore(Preheader->getTerminator()->getIterator());
    for (CallInst *Barrier : drop_begin(Barriers))
      Barrier->eraseFromParent();
  }
}

/// Hoist identical barriers from every selection arm when no preceding
/// instruction in an arm can observe or affect synchronization.
void hoistCommonTessellationControlBarriers(Function &F) {
  PostDominatorTree PDT(F);
  bool Changed = true;
  while (Changed) {
    Changed = false;
    for (BasicBlock &BB : F) {
      Instruction *Term = BB.getTerminator();
      if ((!isa<CondBrInst>(Term) && !isa<SwitchInst>(Term)) ||
          !PDT.getNode(&BB) || !PDT.getNode(&BB)->getIDom())
        continue;
      BasicBlock *Merge = PDT.getNode(&BB)->getIDom()->getBlock();
      SmallPtrSet<BasicBlock *, 4> ArmStarts;
      SmallPtrSet<BasicBlock *, 8> Visited;
      SmallVector<CallInst *, 4> Barriers;
      bool CanHoist = true;
      for (BasicBlock *Succ : successors(&BB)) {
        // A switch can have several edges to the same arm.
        if (!ArmStarts.insert(Succ).second)
          continue;
        CallInst *Barrier = nullptr;
        BasicBlock *Previous = &BB;
        BasicBlock *Cur = Succ;
        while (Cur != Merge) {
          if (!Cur || Cur == &BB || !Visited.insert(Cur).second ||
              Cur->getUniquePredecessor() != Previous) {
            CanHoist = false;
            break;
          }
          for (Instruction &I : *Cur) {
            if (I.isTerminator())
              continue;
            auto *CI = dyn_cast<CallInst>(&I);
            if (CI && isSPIRVGroupSyncBarrier(*CI)) {
              if (Barrier || CI->hasOperandBundles() ||
                  (!Barriers.empty() && !CI->isIdenticalTo(Barriers.front()))) {
                CanHoist = false;
                break;
              }
              Barrier = CI;
            } else if (!Barrier && !isSynchronizationTransparent(I)) {
              CanHoist = false;
              break;
            }
          }
          auto *Br = dyn_cast<UncondBrInst>(Cur->getTerminator());
          if (!CanHoist || !Br) {
            CanHoist = false;
            break;
          }
          Previous = Cur;
          Cur = Br->getSuccessor(0);
        }
        if (!CanHoist || !Barrier) {
          CanHoist = false;
          break;
        }
        Barriers.push_back(Barrier);
      }
      if (!CanHoist || Barriers.size() < 2)
        continue;
      Barriers.front()->clone()->insertBefore(Term->getIterator());
      for (CallInst *Barrier : Barriers)
        Barrier->eraseFromParent();
      Changed = true;
    }
  }
}

/// Serialize a bounded patch's invocations between unconditional barriers.
/// Each clone retains its own SSA values and local storage, while all clones
/// share the patch's output storage. Weaving their phase edges preserves real
/// cross-invocation communication without spilling pointers into dead frames.
bool buildTessellationPatchProgram(Function &F,
                                   SmallVectorImpl<CallInst *> &Barriers,
                                   Function *&PatchConstantPhase) {
  unsigned Count = 0;
  Attribute CountAttr =
      F.getFnAttribute("feme.tessellation.output_control_points");
  if (!CountAttr.isStringAttribute() ||
      CountAttr.getValueAsString().getAsInteger(10, Count) || !F.arg_empty() ||
      !F.getReturnType()->isVoidTy() || Count == 0 ||
      Count > MaxPatchControlPoints ||
      F.getParent()->getFunction((F.getName() + ".patchconstant").str()))
    return false;
  DominatorTree DT(F);
  PostDominatorTree PDT(F);
  CycleInfo Cycles;
  Cycles.compute(F);
  for (CallInst *Barrier : Barriers) {
    if (Cycles.getCycle(Barrier->getParent()) ||
        !PDT.dominates(Barrier->getParent(), &F.getEntryBlock()))
      return false;
    if (Barrier->getCalledFunction()->getIntrinsicID() ==
            Intrinsic::not_intrinsic &&
        (Barrier->arg_size() != 3 ||
         getConstInt(Barrier->getArgOperand(0)) != 2))
      return false;
  }
  llvm::sort(Barriers, [&](CallInst *A, CallInst *B) {
    return A != B && DT.dominates(A, B);
  });
  for (unsigned I = 1; I < Barriers.size(); ++I)
    if (!DT.dominates(Barriers[I - 1], Barriers[I]))
      return false;

  SmallVector<GlobalVariable *> Outputs;
  SmallPtrSet<GlobalVariable *, 8> SeenOutputs;
  SmallVector<LoadInst *> InvocationIDs;
  auto IsForwardedBuiltin = [](SignatureSystemValue Sys) {
    switch (Sys) {
    case SignatureSystemValue::PatchVertices:
    case SignatureSystemValue::PrimitiveID:
    case SignatureSystemValue::ViewIndex:
    case SignatureSystemValue::Position:
    case SignatureSystemValue::PointSize:
    case SignatureSystemValue::ClipDistance:
    case SignatureSystemValue::CullDistance:
      return true;
    default:
      return false;
    }
  };
  for (Instruction &I : instructions(F)) {
    if (auto *AI = dyn_cast<AllocaInst>(&I); AI && !AI->isStaticAlloca())
      return false;
    if (auto *CI = dyn_cast<CallInst>(&I)) {
      if (isSPIRVGroupSyncBarrier(*CI))
        continue;
      Function *Callee = CI->getCalledFunction();
      if (!Callee || !Callee->isIntrinsic() || CI->isConvergent() ||
          (!isa<LifetimeIntrinsic>(CI) &&
           (!Callee->hasFnAttribute(Attribute::Speculatable) ||
            CI->mayReadOrWriteMemory())))
        return false;
    }
    Value *Pointer = nullptr;
    if (auto *Load = dyn_cast<LoadInst>(&I)) {
      if (!Load->isSimple())
        return false;
      Pointer = Load->getPointerOperand();
    } else if (auto *Store = dyn_cast<StoreInst>(&I)) {
      if (!Store->isSimple())
        return false;
      Pointer = Store->getPointerOperand();
    } else if (I.mayReadOrWriteMemory() && !isa<LifetimeIntrinsic>(I) &&
               !isa<AllocaInst>(I)) {
      return false;
    }
    if (!Pointer)
      continue;
    Value *Root = getUnderlyingObject(Pointer);
    if (isa<AllocaInst>(Root))
      continue;
    auto *GV = dyn_cast<GlobalVariable>(Root);
    unsigned AS = 0;
    if (!isSPIRVStageIOGlobal(GV, AS))
      return false;
    auto D = parseSPIRVDecorations(GV->getMetadata("spirv.Decorations"));
    if (AS == 7) {
      if (!isa<LoadInst>(I))
        return false;
      if (D.BuiltIn) {
        SignatureSystemValue Sys = getSystemValueForBuiltIn(*D.BuiltIn);
        if (Sys == SignatureSystemValue::OutputControlPointID) {
          if (!I.getType()->isIntegerTy(32) || Pointer != GV)
            return false;
          InvocationIDs.push_back(cast<LoadInst>(&I));
        } else if (!IsForwardedBuiltin(Sys)) {
          return false;
        }
      }
      for (const auto &KV : parseSPIRVMemberDecorations(
               GV->getMetadata("feme.spirv.MemberDecorations")))
        if (KV.second.BuiltIn &&
            !IsForwardedBuiltin(getSystemValueForBuiltIn(*KV.second.BuiltIn)))
          return false;
    } else if (AS == 8) {
      if (!isPatchOutputDecoration(D)) {
        auto *AT = dyn_cast<ArrayType>(GV->getValueType());
        if (!AT || AT->getNumElements() < Count)
          return false;
      }
      if (SeenOutputs.insert(GV).second)
        Outputs.push_back(GV);
    } else {
      return false;
    }
  }
  if (Outputs.empty())
    return false;

  // From here on all candidate checks have succeeded. Materialize constant
  // GEPs before remapping their global roots to activation-local allocations.
  SmallVector<Constant *> OutputConstants(Outputs.begin(), Outputs.end());
  convertUsersOfConstantsToInstructions(OutputConstants, &F);
  SmallVector<BasicBlock *> PhaseStarts{&F.getEntryBlock()};
  for (CallInst *Barrier : Barriers)
    PhaseStarts.push_back(Barrier->getParent()->splitBasicBlock(
        std::next(Barrier->getIterator()), "patch.phase"));

  Module &M = *F.getParent();
  Function *Program = Function::Create(F.getFunctionType(), F.getLinkage(),
                                       F.getName() + ".patchconstant", M);
  BasicBlock *Entry = BasicBlock::Create(F.getContext(), "entry", Program);
  IRBuilder<> B(Entry);
  DenseMap<GlobalVariable *, AllocaInst *> Storage;
  ValueToValueMapTy Shared;
  for (GlobalVariable *GV : Outputs) {
    AllocaInst *Local =
        B.CreateAlloca(GV->getValueType(), nullptr, GV->getName() + ".patch");
    Storage[GV] = Local;
    if (GV->hasInitializer())
      B.CreateStore(GV->getInitializer(), Local);
    Shared[GV] = Local;
  }

  // These are now private frame pointers, not uniform stage-output pointers.
  struct OutputPointerRemapper final : ValueMapTypeRemapper {
    Type *remapType(Type *Ty) override {
      if (auto *PT = dyn_cast<PointerType>(Ty);
          PT && PT->getAddressSpace() == 8)
        return PointerType::get(Ty->getContext(), 0);
      return Ty;
    }
  } PointerTypes;
  SmallVector<SmallVector<BasicBlock *>> Starts;
  SmallVector<SmallVector<CallInst *>> ClonedBarriers;
  SmallVector<SmallVector<ReturnInst *>> Returns;
  for (unsigned Invocation = 0; Invocation != Count; ++Invocation) {
    ValueToValueMapTy Map;
    for (auto KV : Shared)
      Map[KV.first] = KV.second;
    SmallVector<ReturnInst *> Rets;
    std::string Suffix = (".invocation." + Twine(Invocation)).str();
    if (Invocation == 0) {
      CloneFunctionInto(Program, &F, Map,
                        CloneFunctionChangeType::GlobalChanges, Rets,
                        Suffix.c_str(), nullptr, &PointerTypes);
    } else {
      if (DISubprogram *SP = F.getSubprogram())
        Map.MD()[SP].reset(Program->getSubprogram());
      CloneFunctionBodyInto(*Program, F, Map, RF_None, Rets, Suffix.c_str(),
                            nullptr, &PointerTypes);
    }
    SmallVector<BasicBlock *> InvocationStarts;
    for (BasicBlock *Start : PhaseStarts)
      InvocationStarts.push_back(cast<BasicBlock>(Map[Start]));
    Starts.push_back(std::move(InvocationStarts));
    SmallVector<CallInst *> Calls;
    for (CallInst *Barrier : Barriers)
      Calls.push_back(cast<CallInst>(Map[Barrier]));
    ClonedBarriers.push_back(std::move(Calls));
    Returns.push_back(std::move(Rets));
    for (LoadInst *ID : InvocationIDs) {
      auto *Clone = cast<LoadInst>(Map[ID]);
      Clone->replaceAllUsesWith(B.getInt32(Invocation));
      Clone->eraseFromParent();
    }
  }

  BasicBlock *Commit = BasicBlock::Create(F.getContext(), "commit", Program);
  for (unsigned Invocation = 0; Invocation != Count; ++Invocation) {
    for (unsigned Phase = 0; Phase != Barriers.size(); ++Phase) {
      CallInst *Barrier = ClonedBarriers[Invocation][Phase];
      BasicBlock *Next = Invocation + 1 == Count
                             ? Starts[0][Phase + 1]
                             : Starts[Invocation + 1][Phase];
      Barrier->getParent()->getTerminator()->setSuccessor(0, Next);
      Barrier->eraseFromParent();
    }
    for (ReturnInst *Ret : Returns[Invocation]) {
      IRBuilder<> AtRet(Ret);
      AtRet.CreateBr(Invocation + 1 == Count ? Commit
                                             : Starts[Invocation + 1].back());
      Ret->eraseFromParent();
    }
  }
  for (Instruction &I : make_early_inc_range(instructions(Program)))
    if (auto *AI = dyn_cast<AllocaInst>(&I); AI && AI->getParent() != Entry)
      AI->moveBefore(*Entry, Entry->end());
  B.SetInsertPoint(Entry);
  B.CreateBr(Starts[0][0]);

  BasicBlock *Copy =
      BasicBlock::Create(F.getContext(), "copy.outputs", Program);
  BasicBlock *Exit = BasicBlock::Create(F.getContext(), "exit", Program);
  B.SetInsertPoint(Commit);
  B.CreateBr(Copy);
  B.SetInsertPoint(Copy);
  PHINode *Index = B.CreatePHI(B.getInt32Ty(), 2, "control.point");
  Index->addIncoming(B.getInt32(0), Commit);
  for (GlobalVariable *GV : Outputs) {
    auto D = parseSPIRVDecorations(GV->getMetadata("spirv.Decorations"));
    if (isPatchOutputDecoration(D))
      continue;
    Type *Ty = GV->getValueType();
    Value *Src = B.CreateInBoundsGEP(Ty, Storage[GV], {B.getInt32(0), Index});
    // Keep the control-point array dimension for stage-IO canonicalization.
    Value *Dst = B.Insert(
        GetElementPtrInst::CreateInBounds(Ty, GV, {B.getInt32(0), Index}));
    B.CreateStore(B.CreateLoad(cast<ArrayType>(Ty)->getElementType(), Src),
                  Dst);
  }
  Value *Next = B.CreateAdd(Index, B.getInt32(1));
  Index->addIncoming(Next, Copy);
  B.CreateCondBr(B.CreateICmpULT(Next, B.getInt32(Count)), Copy, Exit);
  B.SetInsertPoint(Exit);
  for (GlobalVariable *GV : Outputs) {
    auto D = parseSPIRVDecorations(GV->getMetadata("spirv.Decorations"));
    if (isPatchOutputDecoration(D))
      B.CreateStore(B.CreateLoad(GV->getValueType(), Storage[GV]), GV);
  }
  B.CreateRetVoid();
  Program->addFnAttr(getTessellationPatchProgramAttrName());
  Program->addFnAttr("feme.entry.name",
                     (getEntryPointName(F) + ".patchconstant").str());
  F.deleteBody();
  BasicBlock *Empty = BasicBlock::Create(F.getContext(), "entry", &F);
  IRBuilder<>(Empty).CreateRetVoid();
  PatchConstantPhase = Program;
  return true;
}

bool splitTessellationControlEntry(Function &F, Function *&PatchConstantPhase) {
  PatchConstantPhase = nullptr;
  hoistPureTessellationControlLoopBarriers(F);
  hoistCommonTessellationControlBarriers(F);
  SmallVector<CallInst *, 2> Barriers;
  for (Instruction &I : instructions(F))
    if (auto *CI = dyn_cast<CallInst>(&I); CI && isSPIRVGroupSyncBarrier(*CI))
      Barriers.push_back(CI);
  if (Barriers.empty())
    return splitBarrierlessTessellationControlEntry(F, PatchConstantPhase);
  if (Barriers.size() != 1) {
    if (buildTessellationPatchProgram(F, Barriers, PatchConstantPhase))
      return true;
    F.getContext().emitError(
        "feme-canonicalize-stage: tessellation-control SPIR-V entry points "
        "require one group-sync barrier or a bounded unconditional "
        "patch-local multiphase program");
    return false;
  }

  CallInst *Barrier = Barriers[0];
  if (!Barrier->getNextNode()) {
    F.getContext().emitError(
        Barrier, "feme-canonicalize-stage: tessellation-control SPIR-V entry "
                 "point has no post-barrier patch-constant region");
    return false;
  }

  BasicBlock *BarrierBlock = Barrier->getParent();
  BasicBlock *PatchEntry = BarrierBlock->splitBasicBlock(
      std::next(Barrier->getIterator()), F.getName() + ".patchconst.entry");

  SmallPtrSet<BasicBlock *, 8> Region;
  SmallVector<BasicBlock *, 8> WorkList(1, PatchEntry);
  while (!WorkList.empty()) {
    BasicBlock *BB = WorkList.pop_back_val();
    if (!Region.insert(BB).second)
      continue;
    for (BasicBlock *Succ : successors(BB))
      WorkList.push_back(Succ);
  }

  for (BasicBlock *BB : Region)
    for (BasicBlock *Pred : predecessors(BB))
      if (!Region.contains(Pred) && Pred != BarrierBlock) {
        F.getContext().emitError(
            BB->getTerminator(),
            "feme-canonicalize-stage: tessellation-control SPIR-V entry "
            "point's patch-constant region must have exactly one entry edge "
            "from the barrier");
        return false;
      }

  // (Roadmap H4c) Every SSA value the patch-constant region reads back
  // that was defined before the barrier -- the common shape a GLSL-
  // compiled tessellation-control shader's own per-patch tessellation
  // factor takes, computed from data derived from the control-point body
  // (e.g. its own output position) and read back after `OpControlBarrier`
  // once `PromoteMemToReg` (or the SPIR-V producer's own optimizer) has
  // turned what would otherwise be a reload of that invocation's own
  // stored output into a bare cross-barrier SSA use. Collected in
  // first-use order, deduplicated by value, so each is threaded through
  // exactly one new patch-shared global below rather than erroring as
  // before.
  // (Roadmap H4c-b) A pointer-typed cross-barrier value that is itself a
  // `GetElementPtrInst` rooted at a real stage-IO global (e.g. `%p =
  // getelementptr @spirv_var_2, ..., i32 %InvocationID`, computed before
  // the barrier and *stored through* -- never loaded from -- after it,
  // exactly `dEQP-VK.spirv_assembly.instruction.graphics.barrier.
  // in_function`'s own shape) must never be threaded through the generic
  // "capture the value itself via a private global" mechanism just below:
  // that would capture the computed *address* as an opaque payload, and
  // `canonicalizeSPIRVStage`'s own per-phase `classifySPIRVElement` would
  // then misclassify both the synthetic capture global (an
  // address-space-8 global with its own synthetic `Location` decoration,
  // indistinguishable at that point from a genuine signature element) as
  // a spurious extra `Input`, and the real post-barrier store through the
  // reloaded pointer as a typeless/"unknown" `Output` write -- surfacing
  // as a JIT-link-time "Symbols not found: [ spirv_varN ]" failure, since
  // the real global this pointer addresses is never given a real
  // store/load the rest of this pass's machinery can see and so is never
  // actually materialized -- rather than the ordinary typed
  // vertex-frequency output store it actually is. Such a `GetElementPtr`
  // is instead cloned fresh into \p PatchConstantPhase, once its own
  // index operands are captured by value as usual below (its base global
  // needs no capturing at all -- it is already visible, unchanged, to
  // both functions), so `canonicalizeSPIRVStage` sees the identical
  // access-chain shape it already knows how to rewrite into a real,
  // typed stage-IO store.
  SmallVector<Instruction *, 4> Captured;
  SmallPtrSet<Instruction *, 4> CapturedSeen;
  SmallVector<GetElementPtrInst *, 4> ClonedAddressComputations;
  SmallPtrSet<Instruction *, 4> ClonedAddressSeen;
  SmallVector<Instruction *, 8> CrossBarrierWorklist;
  for (BasicBlock *BB : Region)
    for (Instruction &I : *BB)
      for (Value *Op : I.operands())
        if (auto *OpI = dyn_cast<Instruction>(Op);
            OpI && !Region.contains(OpI->getParent()))
          CrossBarrierWorklist.push_back(OpI);
  while (!CrossBarrierWorklist.empty()) {
    Instruction *OpI = CrossBarrierWorklist.pop_back_val();
    auto *GEP = dyn_cast<GetElementPtrInst>(OpI);
    unsigned AddrSpace = 0;
    if (GEP && graphics::isSPIRVStageIOGlobal(
                   dyn_cast<GlobalVariable>(GEP->getPointerOperand()),
                   AddrSpace)) {
      if (!ClonedAddressSeen.insert(GEP).second)
        continue;
      ClonedAddressComputations.push_back(GEP);
      for (Value *Idx : GEP->indices())
        if (auto *IdxI = dyn_cast<Instruction>(Idx);
            IdxI && !Region.contains(IdxI->getParent()))
          CrossBarrierWorklist.push_back(IdxI);
      continue;
    }
    if (CapturedSeen.insert(OpI).second)
      Captured.push_back(OpI);
  }

  PatchConstantPhase =
      Function::Create(F.getFunctionType(), F.getLinkage(), F.getAddressSpace(),
                       (F.getName() + ".patchconstant").str(), F.getParent());
  PatchConstantPhase->copyAttributesFrom(&F);
  // See the identical reasoning and fix in
  // `splitBarrierlessTessellationControlEntry` above (roadmap L485):
  // `copyAttributesFrom` carries over `F`'s stale `feme.entry.name`,
  // which must be replaced with this clone's own distinct entry name
  // (derived from `F`'s own *entry point* name, not its possibly-
  // disambiguated LLVM symbol) rather than simply dropped, so
  // `findFunctionByEntryPointName("<pName>.patchconstant", Hull)` can
  // still find it in a multi-entry-point module.
  StringRef OriginalEntryName = getEntryPointName(F);
  PatchConstantPhase->removeFnAttr("feme.entry.name");
  PatchConstantPhase->addFnAttr(
      "feme.entry.name", (OriginalEntryName + ".patchconstant").str());
  PatchConstantPhase->setComdat(F.getComdat());
  SmallVector<std::pair<unsigned, MDNode *>, 4> MDs;
  F.getAllMetadata(MDs);
  for (auto [Kind, Node] : MDs)
    PatchConstantPhase->setMetadata(Kind, Node);

  ValueToValueMapTy VMap;
  for (auto [OldArg, NewArg] : zip(F.args(), PatchConstantPhase->args())) {
    NewArg.takeName(&OldArg);
    VMap[&OldArg] = &NewArg;
  }

  // (Roadmap H4c) Thread each captured value through one new address-space-8
  // (`Output`) global, given a synthetic `Location` decoration: a store
  // right after the value's own definition, still in the control-point
  // phase that has it as an SSA value, paired with a load at the very
  // start of the patch-constant phase. This is exactly the shape a real
  // per-vertex output (e.g. `gl_out[i].gl_Position`) already takes when
  // its own patch-constant-phase read-back falls through
  // `classifySPIRVElement`'s default case below (address space 8, no
  // `Patch`/tess-factor `BuiltIn` decoration) -- so `canonicalizeSPIRVStage`
  // (run separately on each phase once this split returns) reflects both
  // ends as an ordinary linked `Output` (control-point phase) /
  // `SignatureDirection::Input`, non-`FromInputPatch` (patch-constant
  // phase) `SignatureElement` pair, and
  // `feme::graphics::linkStageElements`'s existing hull-output ->
  // patch-constant-`OutputPatch` linkage (`PatchPipeline.cpp`) carries the
  // value across for free, with no new linkage mechanism needed. This is
  // always sound regardless of whether the captured computation itself
  // reads another invocation's own output: SPIR-V only gives that read
  // defined behavior *after* a barrier establishes visibility, so any
  // value defined *before* the one barrier this pass splits at can only
  // ever depend on this invocation's own state.
  BasicBlock *CaptureEntry = nullptr;
  if (!Captured.empty() || !ClonedAddressComputations.empty()) {
    CaptureEntry = BasicBlock::Create(F.getContext(), "patchconst.captures",
                                      PatchConstantPhase);
    IRBuilder<> CaptureBuilder(CaptureEntry);
    unsigned NextLocation = computeNextSyntheticLocation(*F.getParent());
    for (Instruction *V : Captured) {
      // (Roadmap L223) An inlined callee's own local `alloca` -- e.g. the
      // `output` local an HLSL hull shader's patch-constant function
      // (`HS_CONSTANT_OUT output; output.field = ...; return output;`)
      // builds up before returning it by value -- is hoisted into \p F's
      // *entry* block by whatever earlier pass inlined that callee
      // (`feme::cpu::InlineHelperFunctionsPass`, matching LLVM's own
      // `InlineFunction` convention of hoisting every inlined static
      // `alloca` to the caller's entry rather than leaving it at the call
      // site), even though every real use of it -- the GEPs/stores that
      // build the struct, the final whole-struct reload, and any
      // `llvm.lifetime.start`/`.end` bracketing it -- remains entirely
      // within \p Region. The generic "route the captured value's own
      // address through a global" mechanism below is unsound for exactly
      // this shape: it has \p PatchConstantPhase (a *different* call --
      // dispatched separately by the CPU runtime once control-point
      // outputs become visible, never inlined back into \p F) dereference
      // a pointer into \p F's own stack frame, which has already
      // unwound by the time that separate call happens (a real, if rare,
      // segfault -- \p F and \p PatchConstantPhase are never the same
      // physical activation), and it also once produced an entirely
      // invalid `llvm.lifetime.start/end` marker on that reloaded pointer
      // (rejected by `llvm::verifyModule`, since only a real `alloca` or
      // `poison` may be marked). Since the alloca's own storage need not
      // outlive this split at all here -- nothing outside \p Region ever
      // reads or writes it -- clone a fresh, independent `alloca` directly
      // into \p PatchConstantPhase instead of routing its address through
      // a global; every cloned use inside \p Region already gets
      // redirected to it via \p VMap, exactly like any other value this
      // loop maps.
      if (auto *AI = dyn_cast<AllocaInst>(V)) {
        bool AllUsersInRegion = all_of(AI->users(), [&](User *U) {
          auto *UI = dyn_cast<Instruction>(U);
          return UI && Region.contains(UI->getParent());
        });
        if (AllUsersInRegion) {
          Instruction *Clone = AI->clone();
          Clone->setName(AI->getName());
          Clone->insertInto(CaptureEntry, CaptureEntry->end());
          VMap[V] = Clone;
          continue;
        }

        // (Roadmap L339) A *mixed*-use alloca -- e.g. an ordinary HLSL
        // local written before the barrier (in the control-point phase)
        // and read back after it (within \p Region), such as a value
        // computed from `gl_InvocationID` and reused once more in the
        // patch-constant function body -- is unsound to route through
        // the generic "capture the value through a global" mechanism
        // just below exactly as written: that mechanism would capture
        // \p AI's own *address*, not its content, and \p PatchConstant
        // Phase (a separate call, dispatched once control-point outputs
        // become visible, never inlined back into \p F) would then
        // dereference a pointer into \p F's own stack frame, which has
        // already unwound by then -- the same use-after-free this
        // function's own comment above describes for the inlined-callee-
        // local shape, just for an ordinary multi-region local instead.
        // Captured here by *value* instead (read right at the barrier,
        // after every pre-barrier store to it has already run), then
        // written into a fresh, independent alloca cloned into
        // \p PatchConstantPhase and pre-populated with that captured
        // value -- every in-Region load from \p AI keeps working
        // unmodified once \p VMap redirects it to this fresh alloca.
        Type *AllocatedTy = AI->getAllocatedType();
        unsigned Location = NextLocation++;
        MDNode *Decoration = createLocationDecoration(F.getContext(), Location);
        auto *GV = new GlobalVariable(
            *F.getParent(), AllocatedTy, /*isConstant=*/false,
            GlobalValue::PrivateLinkage, UndefValue::get(AllocatedTy),
            F.getName() + ".patchconst.capture." + Twine(Location),
            /*InsertBefore=*/nullptr, GlobalValue::NotThreadLocal,
            /*AddressSpace=*/8);
        GV->setMetadata("spirv.Decorations", Decoration);
        GV->setMetadata("feme.captured.self.index",
                        MDNode::get(F.getContext(), {}));

        IRBuilder<> BarrierBuilder(Barrier);
        Value *CurrentValue = BarrierBuilder.CreateLoad(
            AllocatedTy, AI, AI->getName() + ".capture.val");
        BarrierBuilder.CreateStore(CurrentValue, GV);

        Value *CapturedValue =
            CaptureBuilder.CreateLoad(AllocatedTy, GV, AI->getName() + ".captured");
        Instruction *Clone = AI->clone();
        Clone->setName(AI->getName());
        Clone->insertInto(CaptureEntry, CaptureEntry->end());
        CaptureBuilder.CreateStore(CapturedValue, Clone);
        VMap[V] = Clone;
        continue;
      }

      Type *Ty = V->getType();
      unsigned Location = NextLocation++;
      MDNode *Decoration = createLocationDecoration(F.getContext(), Location);
      auto *GV = new GlobalVariable(
          *F.getParent(), Ty, /*isConstant=*/false, GlobalValue::PrivateLinkage,
          UndefValue::get(Ty),
          F.getName() + ".patchconst.capture." + Twine(Location),
          /*InsertBefore=*/nullptr, GlobalValue::NotThreadLocal,
          /*AddressSpace=*/8);
      GV->setMetadata("spirv.Decorations", Decoration);
      // (Roadmap L82) Marks this global as one `lowerPatchConstantInputLoad`
      // must address by this lane's own flat invocation index rather than
      // by whatever `ControlPoint` operand `resolveStageIOAccess` resolves
      // for its (unindexed, GEP-less) read -- see `SignatureElement::
      // CapturedSelfIndex`'s own comment for the full addressing bug this
      // fixes.
      GV->setMetadata("feme.captured.self.index",
                      MDNode::get(F.getContext(), {}));

      std::optional<BasicBlock::iterator> InsertPt =
          V->getInsertionPointAfterDef();
      assert(InsertPt && "captured value has no valid insertion point");
      // `getInsertionPointAfterDef` may name a different block than
      // `V`'s own (a `PHINode`/`InvokeInst`'s result is only available in
      // its parent/normal-destination block respectively).
      BasicBlock *InsertBB;
      if (auto *PN = dyn_cast<PHINode>(V))
        InsertBB = PN->getParent();
      else if (auto *II = dyn_cast<InvokeInst>(V))
        InsertBB = II->getNormalDest();
      else
        InsertBB = V->getParent();
      IRBuilder<> StoreBuilder(InsertBB, *InsertPt);
      StoreBuilder.CreateStore(V, GV);

      VMap[V] = CaptureBuilder.CreateLoad(Ty, GV, V->getName() + ".captured");
    }

    // (Roadmap H4c-b) Clone each crossing stage-IO-global `GetElementPtr`
    // collected above directly into `CaptureEntry`, rather than
    // threading its already-computed address through a private capture
    // global like an ordinary scalar -- see this loop's own leading
    // comment above `Captured`'s declaration.
    for (GetElementPtrInst *GEP : ClonedAddressComputations) {
      Instruction *Clone = GEP->clone();
      Clone->setName(GEP->getName());
      Clone->insertInto(CaptureEntry, CaptureEntry->end());
      VMap[GEP] = Clone;
    }
    for (GetElementPtrInst *GEP : ClonedAddressComputations)
      RemapInstruction(cast<Instruction>(VMap[GEP]), VMap,
                       RF_NoModuleLevelChanges | RF_IgnoreMissingLocals);
  }

  SmallVector<BasicBlock *, 8> OrderedRegion;
  for (BasicBlock &BB : F)
    if (Region.contains(&BB))
      OrderedRegion.push_back(&BB);
  for (BasicBlock *BB : OrderedRegion)
    VMap[BB] = CloneBasicBlock(BB, VMap, "", PatchConstantPhase);
  for (BasicBlock *BB : OrderedRegion) {
    BasicBlock *Cloned = cast<BasicBlock>(VMap[BB]);
    for (Instruction &I : *Cloned)
      RemapInstruction(&I, VMap, RF_NoModuleLevelChanges);
  }

  // (Roadmap L223) A `llvm.lifetime.start`/`llvm.lifetime.end` marker
  // bracketing one of \p Captured's own values (e.g. an `alloca` that an
  // earlier inlining pass hoisted into \p F's entry block, whose logical
  // scope -- the inlined callee's own body -- happens to fall entirely
  // within this region, as HLSL's own hull-shader "patch constant
  // function" lowering produces for a local aggregate like `HS_CONSTANT_
  // OUT output;`) has its pointer operand rewritten by the
  // `RemapInstruction` loop just above like any other operand -- but
  // unlike an ordinary value, a lifetime marker's operand must remain a
  // real `alloca` (or `poison`) in *this* function for the marker to mean
  // anything at all; `VMap`'s reload of the captured value's own address
  // out of `@<entry>.patchconst.capture.N` is neither (verified,
  // `llvm::verifyModule` rejects it outright: "llvm.lifetime.start/end
  // can only be used on alloca or poison"). Erasing the (now-meaningless)
  // marker instead of cloning it forward is always sound -- a lifetime
  // marker is only ever an optimization hint, never required for
  // correctness -- and no more expensive than leaving a real one in
  // place, since the captured value's own address is never itself an
  // `alloca` this function owns the stack slot of.
  for (BasicBlock *BB : OrderedRegion) {
    BasicBlock *Cloned = cast<BasicBlock>(VMap[BB]);
    for (Instruction &I : make_early_inc_range(*Cloned)) {
      auto *II = dyn_cast<IntrinsicInst>(&I);
      if (!II || (II->getIntrinsicID() != Intrinsic::lifetime_start &&
                  II->getIntrinsicID() != Intrinsic::lifetime_end))
        continue;
      Value *Ptr = II->getArgOperand(0)->stripPointerCasts();
      if (isa<AllocaInst>(Ptr) || isa<PoisonValue>(Ptr))
        continue;
      II->eraseFromParent();
    }
  }

  // The captures block (if any) is the function's real entry; branch it
  // into the cloned post-barrier region, which -- since `OrderedRegion`
  // preserves `F`'s own block order and `PatchEntry` is always the first
  // block in `Region` by construction -- is `PatchConstantPhase`'s first
  // *cloned* block.
  if (CaptureEntry)
    UncondBrInst::Create(cast<BasicBlock>(VMap[PatchEntry]),
                         &PatchConstantPhase->front());

  Barrier->eraseFromParent();
  Instruction *OldTerm = BarrierBlock->getTerminator();
  ReturnInst::Create(F.getContext(), BarrierBlock);
  OldTerm->eraseFromParent();
  DeleteDeadBlocks(OrderedRegion);
  return true;
}

/// The size, in bytes, of one element of a constant-indexed `Output`
/// array, matching the *tightly packed* stride the SPIR-V-to-LLVM
/// conversion actually bakes into that access's own constant byte
/// offset -- NOT `DataLayout::getTypeAllocSize`'s ABI-alignment-padded
/// size, which a genuine SPIR-V/GLSL interface block's own layout rules
/// need not agree with (roadmap H6l). A `{<4 x float>, float, [1 x
/// float], [1 x float]}` `gl_PerVertex`-shaped element, for instance,
/// ends at byte 28 (its own last member's offset plus that member's own
/// size) but *allocates* to 32 -- rounded up to the struct's own 16-byte
/// alignment, driven by its leading `vec4` member -- so array elements
/// after the first are addressed 28 bytes apart, not 32. A `<3 x i32>`
/// (`uvec3`/`ivec3`) element is a narrower instance of the same gap: it
/// allocates to 16 (LLVM pads a 3-wide vector up to its own 4-wide SIMD
/// register size) but is addressed 12 bytes apart, matching `uvec3`'s
/// own tightly packed 3-`i32` size. Originally used only for a mesh
/// entry's own per-vertex/per-primitive array (roadmap H6k) -- but
/// (roadmap H101h) `resolveRowComponent`'s own array-peeling loop just
/// below hits exactly the same gap for an *ordinary* stage-IO member's
/// row shape once that shape's element type is itself a narrow (3-wide,
/// non-power-of-two) vector or an under-aligned struct: GLSL's "array of
/// block instances" syntax (`layout(...) out Block { ivec3 var; }
/// block[3];`) addresses each `block[k]`'s own tightly-packed 12-byte
/// slot, but `getTypeAllocSize` on that same `{<3 x i32>}` element
/// reports 16 -- an prior comment here claimed this row shape "has no
/// equivalent trailing-alignment gap to correct for", which this fixes
/// (`dEQP-VK.transform_feedback.fuzz.instance_array_basic_type.ivec3.*`
/// received a different row's own value instead of its own, since
/// `Residual / RowSize`'s integer division rounded every row index after
/// the first down to a smaller one whenever `RowSize` overstated the
/// real per-row stride).
uint64_t getPackedElementSize(Type *Ty, const DataLayout &DL) {
  if (auto *ST = dyn_cast<StructType>(Ty)) {
    if (ST->getNumElements() == 0)
      return 0;
    unsigned Last = ST->getNumElements() - 1;
    return DL.getStructLayout(ST)->getElementOffset(Last) +
           getPackedElementSize(ST->getElementType(Last), DL);
  }
  if (auto *VecTy = dyn_cast<FixedVectorType>(Ty))
    return VecTy->getNumElements() *
           getPackedElementSize(VecTy->getElementType(), DL);
  if (auto *ArrTy = dyn_cast<ArrayType>(Ty))
    return ArrTy->getNumElements() *
           getPackedElementSize(ArrTy->getElementType(), DL);
  return DL.getTypeAllocSize(Ty);
}

/// (Roadmap L259) The per-element byte stride an *ordinary* (non-XFB)
/// stage-IO array is actually addressed at by `SPIRVToLLVMPatterns.cpp`'s
/// own SPIR-V-to-LLVM conversion -- which is *not* reliably reproducible
/// from `DataLayout::getTypeAllocSize` alone, since the `DataLayout`
/// object attached to the module at the point `CanonicalizeStagePass`
/// runs (a plain MLIR-derived layout, no vector-alignment entries of its
/// own) computes a narrow vector's own alloc size *without* padding it up
/// to its next power-of-two lane count (e.g. 12 bytes, not 16, for
/// `<3 x float>`) -- disagreeing with the real, already-baked-in GEP
/// byte offsets the SPIR-V-to-LLVM conversion itself produced (confirmed
/// 16 bytes apart via a raw pre-canonicalization IR dump), which *do*
/// pad every vector up to its next power-of-two lane count, matching
/// every real target's own vector ABI rule instead of this pass-time
/// `DataLayout`'s. Mirrors `getPackedElementSize`'s own recursive shape
/// (struct/array/vector peeling down to a scalar leaf), but rounds a
/// `FixedVectorType`'s own lane count up to the next power of two before
/// multiplying, rather than using it as-is.
uint64_t getPaddedElementSize(Type *Ty, const DataLayout &DL) {
  if (isa<StructType>(Ty))
    return DL.getTypeAllocSize(Ty).getFixedValue();
  if (auto *VecTy = dyn_cast<FixedVectorType>(Ty)) {
    unsigned NumElements = VecTy->getNumElements();
    unsigned PaddedElements = 1;
    while (PaddedElements < NumElements)
      PaddedElements <<= 1;
    return PaddedElements * getPaddedElementSize(VecTy->getElementType(), DL);
  }
  if (auto *ArrTy = dyn_cast<ArrayType>(Ty))
    return ArrTy->getNumElements() *
           getPaddedElementSize(ArrTy->getElementType(), DL);
  return DL.getTypeAllocSize(Ty).getFixedValue();
}


/// The (row, component) pair `loadStageIOValue`/`storeStageIOValue` need to
/// seed their own recursion with, from \p Residual -- a byte offset within
/// one stage-IO member's own declared type \p MemberTy -- mirroring
/// `getStageIORowShape`'s own type recursion (a single-member struct
/// peeled, then each array dimension in turn, accumulating \p Row as a
/// single flattened, outer-dimension-major index -- \p Row = \p Idx_outer
/// * InnerRowCount + \p Idx_inner for two nested array dimensions, and so
/// on -- exactly the same flattening `getStageIORowShape`'s own
/// `RowCount *= ArrTy->getNumElements()` product already assumes) -- but
/// only as far down as \p ValueTy, the type of the value actually being
/// loaded/stored at this access: once the type remaining to peel equals
/// \p ValueTy, this stops descending and leaves the rest of the
/// decomposition to `loadStageIOValue`/`storeStageIOValue`'s own
/// recursion, which starts from the `(Row, Component)` this returns as
/// its own base and decomposes \p ValueTy's own shape on top of it.
///
/// (Roadmap H101c) Before this, this had no \p ValueTy to stop at, and
/// instead always fully descended to a vector (or scalar) leaf -- correct
/// only when \p ValueTy itself was already that same leaf (every
/// previously-reachable shape: a single scalar/vector member, or one
/// already-selected row of a matrix, e.g. `gl_TessLevelOuter[i]`). Once
/// GLSL's own "array of block instances" syntax (`layout(...) out Block {
/// mat4 var; } block[3];`) let a single whole-matrix store's own \p
/// ValueTy be the matrix's own `[Columns x VectorType]` array (not a
/// leaf) -- one instance's whole `mat4` assigned in one SPIR-V `OpStore`
/// -- descending all the way to a vector leaf here computed a `Row`
/// (`Idx_outer * ColumnCount + Idx_inner`) that already accounted for the
/// matrix's own column index, which `storeStageIOValue`'s own array
/// recursion (decomposing that same `[Columns x VectorType]` \p ValueTy)
/// then multiplied and added a *second* time -- double-counting the
/// column dimension into far-out-of-range absolute rows (observed via
/// `dEQP-VK.transform_feedback.fuzz.instance_array_basic_type.mat4.
/// vertex`'s own `feme-graphics-validate-stage` failure, rows 16-19/32-35
/// instead of the correct 4-7/8-11 for instances 1 and 2). Stopping at \p
/// ValueTy fixes this by leaving exactly the outer (instance) index in
/// \p Row and letting `storeStageIOValue` decompose the matrix's own
/// column dimension exactly once, matching how the geometry variant of
/// this same shape's own capture bytes already showed (columns captured,
/// just to the wrong absolute row) versus the vertex variant's own harder
/// failure (a `Row` so far out of range `PromoteMemToReg`'s
/// `validateRow`-checked signature rejected it outright).
/// (Roadmap H101j) True when \p Declared -- a type reached while peeling a
/// struct member's own *declared* type in `resolveRowComponent`'s loop
/// below -- describes the same shape as \p Actual -- the real value type
/// of the load/store instruction actually being rewritten -- even when
/// they are not the identical `Type *`. `SPIRVToLLVMPatterns.cpp`'s
/// "tight vector" retry (see `getStageIORowShape`'s own comment above)
/// only ever changes a struct member's own *declared* LLVM type to
/// reproduce a tightly-packed offset; it never changes what a SPIR-V
/// `spirv.Load`/`spirv.Store`'s own operand actually converts to
/// elsewhere, since that goes through the ordinary, unmodified
/// `spirv::MatrixType`/`spirv::VectorType` `TypeConverter` registrations.
/// So a whole-matrix or whole-array-of-vectors store's own \p Actual is
/// *usually* the real `array<N x vector<M x Scalar>>` shape, even when
/// the member it is stored into declares the *tight*, marker-wrapped
/// `array<N x Marker<array<M x Scalar>>>` stand-in -- this recurses
/// through matching array levels (unwrapping a marker on \p Declared's
/// own side first), treating a declared `array<M x Scalar>` leaf as
/// compatible with an actual `vector<M x Scalar>` leaf.
///
/// (Roadmap L363) A genuinely-declared, *directly authored* 2-level
/// array of a narrow (`mat2`) matrix breaks the "Actual is always the
/// real, unmarked shape" half of that assumption: a `mat2`'s own narrow
/// (8-byte) column needs the same tight-vector ABI substitution a struct
/// member's declared type gets, applied by `SPIRVToLLVMPatterns.cpp`'s
/// own *matrix*-value conversion itself, so a whole-matrix store's own
/// \p Actual here is `array<N x Marker<array<M x Scalar>>>` too, not
/// plain `array<N x vector<M x Scalar>>`. Unwrapping a marker on
/// \p Actual symmetrically (at each matching recursion level, not just
/// the top) fixes this without disturbing any already-working shape.
///
/// (Roadmap L363) That marker only wraps the *narrow* per-column shape
/// one level further down than any outer array dimension does, so a
/// `mat2 var[2][2]`'s own raw, *not* marker-substituted \p Declared
/// (`array<2 x array<2 x vector<2 x float>>>`, a REAL `vector<2 x
/// float>` column -- this member is never itself tight-vector-
/// substituted, only its *value*'s per-store conversion is) only ever
/// reaches a matching level against \p Actual's own marker-unwrapped
/// `array<2 x Scalar>` one level *before* \p DeclArrTy's own element
/// peels down to that vector -- i.e. \p Declared itself is already the
/// vector by the time \p Actual's matching level is the (unwrapped)
/// array. The existing `DeclArrTy`-must-be-an-array requirement above
/// only models the opposite pairing (\p Declared array vs. \p Actual
/// vector); this mirrors it for \p Declared vector vs. \p Actual
/// (unwrapped-marker) array.
bool isShapeCompatible(Type *Declared, Type *Actual) {
  if (Type *Inner = getTightVectorMarkerInnerType(Declared))
    Declared = Inner;
  if (Type *Inner = getTightVectorMarkerInnerType(Actual))
    Actual = Inner;
  if (Declared == Actual)
    return true;
  if (auto *DeclVecTy = dyn_cast<FixedVectorType>(Declared)) {
    if (auto *ActualArrTy = dyn_cast<ArrayType>(Actual))
      return DeclVecTy->getNumElements() == ActualArrTy->getNumElements() &&
             DeclVecTy->getElementType() == ActualArrTy->getElementType();
    return false;
  }
  auto *DeclArrTy = dyn_cast<ArrayType>(Declared);
  if (!DeclArrTy)
    return false;
  if (auto *ActualArrTy = dyn_cast<ArrayType>(Actual))
    return DeclArrTy->getNumElements() == ActualArrTy->getNumElements() &&
           isShapeCompatible(DeclArrTy->getElementType(),
                            ActualArrTy->getElementType());
  if (auto *ActualVecTy = dyn_cast<FixedVectorType>(Actual))
    return DeclArrTy->getNumElements() == ActualVecTy->getNumElements() &&
           DeclArrTy->getElementType() == ActualVecTy->getElementType();
  return false;
}

/// (Roadmap L259/L272) \p UseTightArrayStride is this function's own
/// *fallback* tie-breaker, consulted only in the rare case its own
/// self-discovering stride check (below) cannot tell which of
/// `getPaddedElementSize` (e.g. 16 bytes for `<3 x float>`) and
/// `getPackedElementSize` (12 bytes for the same type) the real byte
/// offset being divided was actually produced with. Both strides are
/// tried directly against \p Residual at each array-peeling level: the
/// one that divides it exactly, landing at an in-range row index, is the
/// real one -- there being no ambiguity to resolve unless \p Residual
/// happens to be an exact multiple of *both* sizes (e.g. 48, a multiple
/// of both 12 and 16) *and* both quotients land in range, which only a
/// large enough array can trigger. \p UseTightArrayStride only matters
/// for that residual tie, and for the degenerate \p Residual == 0 case
/// (both candidates trivially agree on row 0 there, so it never actually
/// changes the answer, but is still consulted for consistency).
///
/// (Roadmap L259) This parameter alone used to be the *entire* mechanism
/// (no self-discovery at all): keyed off `hasXfbBufferDecoration`, on the
/// theory that a Transform-Feedback-captured array (`XfbBuffer`-decorated,
/// SPIR-V-mandated packed `XfbStride`) is the only shape genuinely tight,
/// with every other shape defaulting to padded. That theory held for a
/// `mat4x3`-shaped matrix (`dEQP-VK.glsl.matrix.*`'s own `L259` failures)
/// but not for a plain, non-XFB narrow-vector array: `SPIRVToLLVMPatterns
/// .cpp`'s own SPIR-V -> LLVM conversion (`spirv.AccessChain` -> a
/// structural `llvm.getelementptr`, only later constant-folded to a raw
/// byte offset) turns out to bake *either* stride for what is, at the
/// LLVM-IR level, an *identical* `array<N x vector<M x Scalar>>` global --
/// confirmed empirically (roadmap L272) by comparing two structurally
/// indistinguishable `vec3 var[4]` varyings that folded to 12-byte and
/// 16-byte strides respectively, apparently depending on which of two
/// different `DataLayout`s (the transient SPIR-V-logical one at
/// `spirv.AccessChain` conversion time vs. the final CPU-target one still
/// active for a later whole-aggregate materialization) was active at the
/// specific point *that* particular access got folded -- not on any
/// property of the global itself a caller can predict up front. No
/// static, per-global heuristic (XFB-ness, matrix-vs-plain-array origin,
/// or anything else recoverable once the SPIR-V has already lowered to
/// plain LLVM IR/metadata) can therefore be *generally* correct; this
/// function now discovers the real stride per access instead, using
/// `UseTightArrayStride` only for the residual tie described above.
std::pair<uint64_t, uint64_t>
resolveRowComponent(Type *MemberTy, uint64_t Residual, Type *ValueTy,
                   const DataLayout &DL, bool UseTightArrayStride) {
  Type *PerRowTy = MemberTy;
  uint64_t Row = 0;
  // (Roadmap H101j) Set once the loop below stops at a tight-vector
  // marker (rather than at an ordinary `isShapeCompatible` match): the
  // Component computation after the loop then needs to index into
  // `PerRowTy`'s own (unwrapped) tight array -- via `getPackedElementSize`
  // -- instead of a `FixedVectorType`'s own per-lane `DataLayout` size,
  // since the marker's own inner shape is a real LLVM array, not a
  // vector.
  bool StoppedAtMarker = false;
  while (true) {
    PerRowTy = peelSingleMemberStruct(PerRowTy);
    if (isShapeCompatible(PerRowTy, ValueTy))
      break;
    // \p ValueTy can never itself be shape-compatible with a marker's own
    // *wrapper* (a real SPIR-V value never converts to this codebase's
    // own synthetic marker struct -- only a struct member's declared type
    // is ever substituted this way), so once `isShapeCompatible` above
    // has already failed to match at this level, a marker here can only
    // mean \p ValueTy needs one further (component-axis) dereference this
    // loop does not itself perform -- e.g. a single scalar-component
    // store into one lane of a matrix column/array-of-vectors element,
    // narrower than even the marker's own row-of-components shape.
    if (Type *Inner = getTightVectorMarkerInnerType(PerRowTy)) {
      PerRowTy = Inner;
      StoppedAtMarker = true;
      break;
    }
    auto *ArrTy = dyn_cast<ArrayType>(PerRowTy);
    if (!ArrTy)
      break;
    uint64_t NumElements = ArrTy->getNumElements();
    uint64_t PackedSize = getPackedElementSize(ArrTy->getElementType(), DL);
    uint64_t PaddedSize = getPaddedElementSize(ArrTy->getElementType(), DL);
    // (Roadmap L272) Prefer whichever of the two candidate strides
    // actually divides \p Residual exactly into an in-range row -- see
    // this function's own comment above for why that is a stronger
    // signal than any static per-global heuristic. Falls back to
    // \p UseTightArrayStride only when both candidates agree (Residual
    // == 0), neither divides exactly (e.g. \p PackedSize == \p
    // PaddedSize, the common power-of-two-lane case, where either
    // branch below computes the identical answer), or -- rare -- both
    // divide exactly into distinct in-range rows.
    bool PackedValid = PackedSize && Residual % PackedSize == 0 &&
                       Residual / PackedSize < NumElements;
    bool PaddedValid = PaddedSize && Residual % PaddedSize == 0 &&
                       Residual / PaddedSize < NumElements;
    // (Roadmap L404) The exact-division tests above only ever recognize
    // an access to component 0 of its row as "valid" for a given
    // candidate stride -- any other in-row component (e.g. a `mat3`
    // column's 2nd/3rd lane) leaves a nonzero \p Residual after
    // subtracting that row's own start, which divides *evenly* by
    // \p PackedSize/\p PaddedSize only by coincidence (typically never,
    // since neither stride is 1). \p UseTightArrayStride's caller
    // (resolveOffsetWithinElement) sets this specifically for an
    // ordinary, undecorated `Input`-direction stage-IO global -- never
    // true for the XFB-decorated-Output case L272's own comment above
    // still governs -- which the SPIR-V spec guarantees always folds
    // its GEPs against the tight, ABI-padding-free stride (no
    // `Input`/`Output` interface variable may carry an `ArrayStride`/
    // `MatrixStride` decoration at all), so there is no genuine
    // ambiguity left to resolve for it the way a decorated `Buffer`-
    // backed member's padded-vs-tight stride still can be: recognize
    // *any* in-range packed row here, component included, rather than
    // only a component-0 one. Scoped to \p UseTightArrayStride alone
    // (not applied unconditionally) so the XFB/Buffer-member self-
    // discovery this generalizes stays byte-for-byte unchanged for
    // every other caller. Found via `dEQP-VK.pipeline.pipeline_library.
    // vertex_input.single_attribute.mat3.as_r32g32b32_sfloat_rate_vertex`
    // (and the wider `vertex_input.*` family sharing this matrix/narrow-
    // vector Input-attribute load path), whose `mat3` attribute's 2nd and
    // 3rd column components landed on the wrong row and/or a
    // `component ... out of range` validator error (ValidateStage.cpp)
    // before this fix.
    if (!PackedValid && UseTightArrayStride && PackedSize) {
      uint64_t Idx = Residual / PackedSize;
      if (Idx < NumElements)
        PackedValid = true;
    }
    uint64_t RowSize;
    if (PackedValid != PaddedValid)
      RowSize = PackedValid ? PackedSize : PaddedSize;
    else
      RowSize = UseTightArrayStride ? PackedSize : PaddedSize;
    uint64_t Idx = 0;
    if (RowSize) {
      Idx = Residual / RowSize;
      Residual -= Idx * RowSize;
    }
    Row = Row * NumElements + Idx;
    PerRowTy = ArrTy->getElementType();
  }
  uint64_t Component = 0;
  if (StoppedAtMarker) {
    auto *ArrTy = cast<ArrayType>(PerRowTy);
    uint64_t CompSize = getPackedElementSize(ArrTy->getElementType(), DL);
    if (CompSize)
      Component = Residual / CompSize;
  } else if (!isShapeCompatible(PerRowTy, ValueTy)) {
    if (auto *VecTy = dyn_cast<FixedVectorType>(PerRowTy)) {
      uint64_t CompSize = DL.getTypeAllocSize(VecTy->getElementType());
      if (CompSize)
        Component = Residual / CompSize;
    }
  }
  return {Row, Component};
}

/// (Roadmap H101t, extended by H115) The result of descending from a
/// struct member's own declared type, through zero or more further
/// levels of genuine multi-member nested-struct/array-of-struct nesting
/// (see `isGenuineMultiMemberNestedStruct`), down to the genuine leaf
/// field (a plain scalar/vector/matrix/single-member-wrapper, or a
/// tight-vector marker) a byte offset actually lands in.
struct NestedStageIOField {
  /// This leaf's own starting offset into the enclosing block's own
  /// `IDs`, relative to whatever base index the caller already
  /// accounted for (e.g. `LLVMMember`'s own leading siblings).
  uint32_t IDStart;
  uint64_t Row;
  uint64_t Component;
  /// This leaf's own total `RowCount` accumulated so far (i.e. within
  /// however many array-of-struct levels have already been folded in
  /// below the current recursion level) -- needed by an *enclosing*
  /// array-of-struct level to correctly scale its own instance index
  /// when combining `Row` (see below), since each leaf field can have a
  /// different per-instance `RowCount` of its own (e.g. `blockSa`'s own
  /// `x`/`y` members have `RowCount=1` each per instance, but its `z`
  /// member -- itself a two-element array -- has `RowCount=2`).
  uint32_t RowCount;
  /// (Roadmap L368) Whether this leaf is itself a *whole*, not-yet-
  /// decomposed multi-row value (`ValueTy == Ty` at the leaf, and
  /// `RowCount > 1`) that `storeStageIOValue`/`loadStageIOValue`'s own
  /// generic `ArrayType` branch will *still* need to decompose one row
  /// at a time via its own `Row * RE + R` combination (see that
  /// function's own H101c comment). When true, `Row` above is `0` (no
  /// sub-offset has been resolved yet -- the whole value starts at this
  /// leaf's own row 0) and an *enclosing* array-of-block-instances level
  /// must fold its own instance index into `Row` *additively*
  /// (`Instance + Row`), leaving the multiplicative `* RowCount` scaling
  /// to that same downstream `storeStageIOValue`/`loadStageIOValue` call
  /// -- folding it in *again* here first (`Instance * RowCount + Row`)
  /// would double-scale the instance index by this leaf's own `RowCount`
  /// a second time (e.g. instance 1 of a `vec2 y[2]` member landing on
  /// `Row=4` instead of `Row=2`, a `double free or corruption` heap
  /// overrun `dEQP-VK.transform_feedback.fuzz.random_geometry.
  /// nested_structs_instance_arrays.{2,31}` exposed -- the member's own
  /// declared array dimension and the block's own array-of-instances
  /// dimension are two independent axes that happen to share the same
  /// `RowCount` here only by coincidence of this fuzz case's shape).
  bool DeferRowScale;
  /// The leaf's own per-value `RowCount`, unscaled by any array-of-struct
  /// level; lets an enclosing level count the leaf values one instance
  /// holds when \p DeferRowScale folds instances additively.
  uint32_t LeafRowCount;
};

/// (Roadmap H115) Generalizes the old (roadmap H101t) "genuine
/// multi-member nested struct directly" recursion to also handle that
/// same shape wrapped in one or more outer array dimensions (e.g. `S
/// blockSa[2];`, an *array* of a genuine multi-member nested struct,
/// rather than a lone instance) -- the shape `addStageIOStructMembers`
/// above now also expands, folding each array level's own instance index
/// into the eventual leaf's own `Row` rather than the whole array-of-
/// struct collapsing onto one bogus, opaque row (mixing every leaf's own
/// distinct type and every array instance's own store onto a single
/// shared `ElementID`) the way it did before this milestone.
///
/// For an ordinary array-of-struct level, \p Residual is split into
/// this level's own instance index (\p Residual / one instance's own
/// `DataLayout` size) and the residual *within* that one instance, and
/// the recursive result one level down is combined by folding the
/// instance index into `Row` scaled by that same recursive call's own
/// *leaf-specific* `RowCount` (`Instance * Inner.RowCount + Inner.Row`)
/// -- exactly standard row-major multi-dimensional index flattening.
/// (Using the whole struct's own combined flattened row count here
/// instead of this one leaf's own -- e.g. `getStageIOFlattenedRowCount`
/// applied to the whole `ElemTy` -- would double-count every other
/// sibling leaf's own rows into this one's `Row` value; the leaf-
/// specific `RowCount` returned by the recursive call itself is the only
/// correct scale factor.)
NestedStageIOField resolveNestedStageIOField(Type *Ty, uint64_t Residual,
                                             Type *ValueTy,
                                             const DataLayout &DL,
                                             bool UseTightArrayStride) {
  if (auto *ArrTy = dyn_cast<ArrayType>(Ty)) {
    if (isGenuineMultiMemberNestedStruct(ArrTy->getElementType())) {
      Type *ElemTy = ArrTy->getElementType();
      uint64_t InstanceSize = DL.getTypeAllocSize(ElemTy).getFixedValue();
      uint64_t Instance = InstanceSize ? Residual / InstanceSize : 0;
      uint64_t InnerResidual = Residual - Instance * InstanceSize;
      NestedStageIOField Inner = resolveNestedStageIOField(
          ElemTy, InnerResidual, ValueTy, DL, UseTightArrayStride);
      // (Roadmap L368) See `NestedStageIOField::DeferRowScale`'s own
      // comment: when `Inner` is itself a whole, not-yet-decomposed
      // multi-row leaf, fold this array-of-instances level's own
      // `Instance` index *additively*, not multiplicatively -- the
      // multiplicative scaling by `Inner.RowCount` happens exactly once,
      // downstream, in `storeStageIOValue`/`loadStageIOValue`'s own
      // `ArrayType` decomposition of this same leaf's `RowCount` rows.
      uint64_t InnerValues =
          Inner.LeafRowCount ? Inner.RowCount / Inner.LeafRowCount : 1;
      // A multi-row value (e.g. a matrix) is addressed in units of its own
      // rows downstream, so scale the instance by values, not raw rows.
      uint64_t ValueRows = getStageIOFlattenedRowCount(ValueTy);
      uint64_t InstanceRows = ValueRows > 1 && Inner.RowCount % ValueRows == 0
                                  ? Inner.RowCount / ValueRows
                                  : Inner.RowCount;
      uint64_t Row = Inner.DeferRowScale
                         ? Instance * InnerValues + Inner.Row
                         : Instance * InstanceRows + Inner.Row;
      return {Inner.IDStart, Row, Inner.Component,
              static_cast<uint32_t>(ArrTy->getNumElements()) * Inner.RowCount,
              Inner.DeferRowScale, Inner.LeafRowCount};
    }
    // An ordinary (non-genuine-multi-member) array member -- not this
    // shape; fall through to the plain-leaf path below, which already
    // handles an ordinary array via `resolveRowComponent`'s own
    // array-peeling loop.
  } else if (auto *ST = dyn_cast<StructType>(Ty)) {
    if (isGenuineMultiMemberNestedStruct(ST)) {
      const StructLayout *SL = DL.getStructLayout(ST);
      unsigned Member = SL->getElementContainingOffset(Residual);
      // (Roadmap L105) Same generalized pad-skip as
      // `resolveOffsetWithinElement`'s own `IDStart` loop above -- a
      // genuine multi-member nested struct can carry its own synthetic
      // `[N x i8]` alignment-gap pad field exactly like a top-level
      // block can, and `IDs` has no entry for it.
      uint32_t IDStart = 0;
      for (unsigned I = 0; I != Member; ++I) {
        if (isStageIOPadField(ST->getElementType(I)))
          continue;
        IDStart += getStageIOLeafElementCount(ST->getElementType(I));
      }
      assert(!isStageIOPadField(ST->getElementType(Member)) &&
            "load/store into a nested struct's own synthetic pad field");
      uint64_t InnerResidual = Residual - SL->getElementOffset(Member);
      NestedStageIOField Inner = resolveNestedStageIOField(
          ST->getElementType(Member), InnerResidual, ValueTy, DL,
          UseTightArrayStride);
      Inner.IDStart += IDStart;
      return Inner;
    }
  }
  auto [Row, Component] =
      resolveRowComponent(Ty, Residual, ValueTy, DL, UseTightArrayStride);
  uint32_t RowCount = getStageIORowShape(Ty).RowCount;
  // (Roadmap L368) `ValueTy` names this leaf's own *whole* value (every
  // one of its `RowCount` rows at once, e.g. a `vec2 y[2]` member's
  // whole array) when it spans \p Ty's own full `DL.getTypeAllocSize` --
  // a genuinely *narrower* access (one specific row/component) can only
  // ever be smaller, never equal, since it addresses a strict subset of
  // \p Ty's own bytes. Pointer-equality (`ValueTy == Ty`) is *not*
  // reliable here: `SPIRVToLLVMPatterns.cpp`'s "tight vector" retry (see
  // `getTightVectorMarkerInnerType`'s own comment) may substitute an
  // ABI-aligned `<N x float>` member's own array-of-rows with an
  // equal-size-but-differently-typed `[rows x Marker<[N x float]>]` for
  // the *value* being stored/loaded, even though \p Ty (the global's own
  // declared field type) keeps the natural `[rows x <N x float>]` shape
  // -- same total shape and byte size, different `Type*` identity,
  // which pointer-equality alone misses (`dEQP-VK.transform_feedback.
  // fuzz.random_geometry.nested_structs_instance_arrays.31`'s own
  // shape). When this leaf's full value is being stored/loaded in one
  // call, `storeStageIOValue`/`loadStageIOValue` themselves will still
  // decompose \p Ty's own row dimension(s) one at a time via their own
  // `Row * RE + R` combination (see `NestedStageIOField::DeferRowScale`'s
  // own comment), so this leaf's own `Row` must stay `0` (not yet
  // folded) and the caller must know to defer its own instance-index
  // scaling to that same downstream combination.
  bool DeferRowScale = RowCount > 1 &&
                       DL.getTypeAllocSize(ValueTy) ==
                           DL.getTypeAllocSize(Ty);
  return {0, Row, Component, RowCount, DeferRowScale, RowCount};
}

/// Resolves \p Ptr -- a load/store's pointer operand -- against \p
/// ElementIDs (one entry per stage-IO global, one `ElementID` per struct
/// member for a builtin interface block, a single one for everything
/// else) into a `StageIOAccess`, or `std::nullopt` if \p Ptr does not
/// address a recognized stage-IO global at all.
///
/// The shared tail of `resolveStageIOAccess`'s two entry shapes (an
/// ordinary constant-byte-offset access rooted directly at a stage-IO
/// global, and, roadmap H5b, a dynamically-vertex-indexed one rooted one
/// array dimension in): resolves \p ByteOffset within \p ElemTy -- the
/// stage-IO global's own value type in the former case, or one array
/// element's (one vertex's own) value type in the latter -- into a
/// `StageIOAccess`, exactly as the pre-H5b body of this function did
/// inline. \p Vertex is threaded through unchanged: non-null (the dynamic
/// vertex index) for the H5b path, `nullptr` (the caller's own default,
/// an ordinary constant `i32 0`) for the ordinary one.
///
/// A plain stage-IO global (a single `ElementID`) is addressed exactly
/// like one struct member below: a whole-value access at offset 0 (the
/// common case, \p Row/\p Component left null so `loadStageIOValue`/
/// `storeStageIOValue` decompose \p ValueTy -- itself the global's own
/// array/vector/matrix shape when \p ValueTy names the whole thing --
/// starting from row/component 0), or a single (\p Row, \p Component)
/// selected by \p ByteOffset into \p ElemTy (roadmap H4d:
/// `gl_TessLevelOuter[i]`/`gl_TessLevelInner[i]`'s own per-row write for
/// `i != 0`, exactly the shape a real GLSL-compiled tessellation-control
/// shader takes -- previously rejected here as an unmodeled shape, leaving
/// every such store's global reference unrewritten and undefined at JIT
/// time). A builtin interface block (multiple `ElementID`s) has two
/// addressable shapes instead: (1) the whole block loaded/stored as one
/// aggregate value (\p ValueTy exactly matches \p ElemTy) -- every
/// member's `ElementID`; (2) a single member (or one row/component within
/// it, `gl_ClipDistance`/`gl_CullDistance`'s own per-element access, or
/// `gl_Position`'s own per-component one) selected by \p ByteOffset into
/// \p ElemTy's own `StructLayout`. \p IsOutput (roadmap H2e) lets a caller
/// tell a genuinely-input load from an `Output`-direction read-back.
///
/// (Roadmap H6c-a-a-iii) A multi-`ElementID` builtin interface block is
/// only ever modeled here as a plain (non-arrayed) `StructType` -- the
/// shape every such block took until a mesh entry's arrayed
/// `PerPrimitiveEXT`/`PerVertexEXT` builtin block (e.g. an array-of-struct
/// per-primitive output block, one struct per primitive) reached this far
/// for the first time via H6c-a-a-i's own closing re-run. That shape is
/// simply not modeled yet: gracefully returns `std::nullopt` (leaving the
/// access unrewritten, exactly like any other unrecognized pointer
/// `resolveStageIOAccess` rejects) instead of asserting via
/// `cast<StructType>`, which previously aborted the whole process outright.
std::optional<StageIOAccess>
resolveOffsetWithinElement(Type *ElemTy, ArrayRef<uint32_t> IDs,
                           uint64_t ByteOffset, Type *ValueTy,
                           const DataLayout &DL, bool IsOutput, Value *Vertex,
                           bool AllowBlockArrayInstanceFold = false,
                           bool UseTightArrayStride = false,
                           bool IsNarrowMatrix = false) {
  LLVMContext &Ctx = ElemTy->getContext();
  auto AsConstant = [&](uint64_t V) -> Value * {
    return V ? ConstantInt::get(Type::getInt32Ty(Ctx), V) : nullptr;
  };
  if (IDs.size() == 1) {
    if (ValueTy == ElemTy)
      return StageIOAccess{IDs, nullptr, nullptr, Vertex, IsOutput};
    // (Roadmap L404, narrowed by L419(j)) A genuine SPIR-V matrix's own
    // single-global `Input` access (e.g. a `mat3` vertex attribute, as
    // opposed to a `Buffer`-backed struct member reached by the
    // `IDs.size() != 1` path below, or an ordinary array-of-narrow-vectors
    // varying -- see below) is never subject to any `MatrixStride`
    // decoration at all -- the SPIR-V spec permits that only on a
    // `Block`/`BufferBlock`-decorated struct member, never on a bare
    // `Input`/`Output` interface variable -- so its GEPs always fold
    // against the tight, ABI-padding-free stride, unlike the genuinely
    // ambiguous (sometimes padded) case `UseTightArrayStride`'s own
    // caller-supplied `hasXfbBufferDecoration` value models for an
    // `Output` (see `resolveRowComponent`'s own L272 comment). Force it
    // on here when \p IsNarrowMatrix (`feme.spirv.NarrowMatrix` metadata,
    // attached by `feme::spirv::attachStageIONarrowMatrix`) says so,
    // leaving `Output`'s own XFB-decoration-keyed value (and every other,
    // `IDs.size() != 1` caller) untouched. (Roadmap L419(j)) L404's own
    // original fix forced this unconditionally for *every* `Input`
    // access (`!IsOutput`, with no `IsNarrowMatrix` check at all), on the
    // mistaken assumption that a plain `vec3 var[N]` array-of-narrow-
    // vectors `Input` varying's own GEPs fold tight the same way a
    // matrix's do -- empirically false (see `resolveRowComponent`'s own
    // L272 comment, which predates L404 and already documented this
    // same array case folding to *either* stride depending on
    // `DataLayout` timing): both shapes erase to the identical LLVM
    // `[N x <M x float>]` type with no decoration or type-level signal
    // left to tell them apart from a byte offset alone once erased,
    // which is exactly why this bit must be tracked all the way back at
    // `SPIRVToLLVMPatterns.cpp`'s `spirv` -> `llvm` dialect conversion
    // time, before SPIR-V's own matrix-vs-array distinction (still
    // visible there as `spirv.matrix` vs `spirv.array`) is lost.
    auto [Row, Component] = resolveRowComponent(
        ElemTy, ByteOffset, ValueTy, DL,
        UseTightArrayStride || (IsNarrowMatrix && !IsOutput));
    return StageIOAccess{IDs, AsConstant(Row), AsConstant(Component), Vertex,
                         IsOutput};
  }

  auto *ST = dyn_cast<StructType>(ElemTy);
  uint64_t InstanceResidual = ByteOffset;
  uint64_t BlockInstance = 0;
  if (ST) {
    if (ValueTy == ST)
      return StageIOAccess{IDs, nullptr, nullptr, Vertex, IsOutput};
  } else if (isGenuineMultiMemberNestedStruct(ElemTy)) {
    // (Roadmap L94(i)) `ElemTy` may be a plain array of a genuine
    // multi-member nested struct with *no* block-array-instance folding
    // at all involved: `addElements`' own single-member-`Block` path
    // (`TakeBlockPath` false, since there is only one top-level block
    // member) reaches `addStageIOStructMembers` whenever that one real
    // member is itself such an array (e.g. `struct TestStruct { vec4 a;
    // ivec3 b; }; layout(location=0) out block { TestStruct s[3]; }
    // blk;`'s own `s` member, `dEQP-VK.pipeline.pipeline_library.
    // interface_matching.vector_length.*member_of_array_of_structures_
    // in_block.*`'s own shape), unlike the `Patch`-array-of-whole-block-
    // instances shape the `AllowBlockArrayInstanceFold` branch below
    // models. Each leaf field there already got its own per-instance
    // `RowCount` widened to include this array dimension (roadmap H115's
    // own `addStageIOStructMembers` re-wrapping), so `IDs` here needs no
    // `BlockInstance` splitting first: `resolveNestedStageIOField` (the
    // exact recursion that widening's own doc comment points at) walks
    // `ElemTy`'s array-then-struct levels and this ByteOffset directly
    // into the right leaf `ElementID`/`Row`/`Component` in one call.
    if (ValueTy == ElemTy)
      return StageIOAccess{IDs, nullptr, nullptr, Vertex, IsOutput};
    NestedStageIOField Nested = resolveNestedStageIOField(
        ElemTy, ByteOffset, ValueTy, DL, UseTightArrayStride);
    return StageIOAccess{IDs.slice(Nested.IDStart, 1), AsConstant(Nested.Row),
                         AsConstant(Nested.Component), Vertex, IsOutput};
  } else {
    // (Roadmap H117/H118) `ElemTy` may also be an outer *array* of a
    // genuine multi-member `Block`-decorated struct -- glslang's "array
    // of block instances" syntax for a `patch`-qualified block (e.g.
    // `patch out TheBlock {...} tcBlock[2];`), one array dimension
    // further out than the lone (non-arrayed) instance this function
    // handled before this milestone (see the H6c-a-a-iii comment this
    // generalizes). Each instance occupies its own contiguous
    // `DL.getTypeAllocSize(ST)`-sized span; \p ByteOffset is split into
    // this instance's own index (`BlockInstance`) and the byte offset
    // *within* that one instance (`InstanceResidual`), and
    // `BlockInstance` is folded into the eventual leaf's own `Row`
    // below, scaled by that leaf's own per-instance `RowCount` --
    // exactly the same row-major flattening `resolveNestedStageIOField`'s
    // own array-of-struct branch already applies one level deeper (for a
    // block *member's* own array-of-struct field). A whole-array-of-
    // block-instances aggregate access (\p ValueTy naming the whole
    // array) is not modeled: glslang always compile-time unrolls block-
    // array stores into one per-instance member store at a time in
    // practice, so this shape gracefully falls back to `std::nullopt`,
    // exactly like any other unrecognized pointer this function rejects.
    // (Roadmap H117/H118) This array-of-instances flattening must only
    // run when \p AllowBlockArrayInstanceFold's own caller has confirmed
    // `addElements`' own `TakeBlockPath` construction-side logic actually
    // folded this same array dimension into each member's `RowCount`
    // (only a genuinely `patch`-qualified block array does, see that
    // logic's own comment) -- otherwise this access-side `BlockInstance`
    // math silently disagrees with the (unwidened) storage construction
    // actually allocated, producing a `Row` past the end of that
    // storage's own bounds (`dEQP-VK.transform_feedback.fuzz.
    // random_geometry.all_instance_array.12`'s own out-of-bounds
    // `StageStorage` write/heap corruption, exposed when this whole
    // flattening was unconditional). Falling back to `std::nullopt` here
    // for the non-`Patch` case leaves the access unrewritten, exactly
    // matching this shape's own pre-H117/H118 (imperfect, but non-
    // corrupting) behavior.
    if (!AllowBlockArrayInstanceFold)
      return std::nullopt;
    auto *ArrTy = dyn_cast<ArrayType>(ElemTy);
    auto *InnerST = ArrTy ? dyn_cast<StructType>(ArrTy->getElementType())
                          : nullptr;
    if (!InnerST)
      return std::nullopt;
    if (ValueTy == ElemTy)
      return std::nullopt;
    ST = InnerST;
    uint64_t InstanceSize = DL.getTypeAllocSize(ST).getFixedValue();
    BlockInstance = InstanceSize ? ByteOffset / InstanceSize : 0;
    InstanceResidual = InstanceSize ? ByteOffset % InstanceSize : ByteOffset;
  }

  const StructLayout *SL = DL.getStructLayout(ST);
  unsigned LLVMMember = SL->getElementContainingOffset(InstanceResidual);
  // (Roadmap H101m, generalized by L105) `IDs` (one per real, SPIR-V-
  // declared member -- `addElements`' own `TakeBlockPath` loop,
  // `CanonicalizeStage.cpp`) does not carry an entry for any synthetic
  // `[N x i8]` pad field `layOutStructIfOffsetsMatch`
  // (SPIRVToLLVMPatterns.cpp) may have inserted into \p ST itself,
  // whenever a natural-alignment gap needed materializing between (or
  // before) this block's own real, declared members -- exactly the same
  // pad `getEffectiveStageIOValueType`'s own comment documents for the
  // single-real-member case, just here on a genuinely multi-member block
  // instead. Originally only a *leading* pad (member 0's own declared
  // offset being nonzero) was recognized; a plain, non-`Offset`-decorated
  // I/O block's own *interior* alignment gap (e.g. `vec2 dummy; vec4 v;`,
  // needing an 8-byte pad between them so `v` lands on its own 16-byte
  // natural alignment) produces the identical shape one field further in,
  // which the original leading-only check missed entirely -- silently
  // treating the pad itself as if it were `v`, corrupting every element
  // after it (`dEQP-VK.pipeline.pipeline_library.interface_matching.
  // decoration_mismatch.*member_of_block*`'s own `ArrayRef::slice`
  // assertion crash and "component ... out of range" validation errors,
  // roadmap L105). `isStageIOPadField` recognizes any pad by shape (a
  // real stage-IO member's own type is never itself a raw byte array),
  // so every pad -- leading or interior -- is now skipped uniformly.
  uint32_t IDStart = 0;
  for (unsigned I = 0; I != LLVMMember; ++I) {
    if (isStageIOPadField(ST->getElementType(I)))
      continue;
    // (Roadmap H101t) Each physical field before `LLVMMember` may itself
    // have contributed more than one entry to \p IDs (a genuine
    // multi-member nested-struct field -- see `addStageIOStructMembers`),
    // so the right starting index into \p IDs for `LLVMMember` is the
    // sum of every earlier (non-pad) physical field's own leaf element
    // count, not simply `LLVMMember` as when every field contributed
    // exactly one.
    IDStart += getStageIOLeafElementCount(ST->getElementType(I));
  }
  assert(!isStageIOPadField(ST->getElementType(LLVMMember)) &&
        "store/load into a struct's own synthetic pad field");
  Type *FieldTy = ST->getElementType(LLVMMember);
  uint64_t Residual = InstanceResidual - SL->getElementOffset(LLVMMember);
  // (Roadmap H101t, extended by H115) `FieldTy` may itself be a genuine
  // multi-member nested struct (case `.2`'s own shape), or (roadmap
  // H115) an *array* of one (e.g. `S blockSa[2];`): recurse via
  // `resolveNestedStageIOField` into its own layout, sliced to just its
  // own leaf `IDs` range and (for an array-of-struct level) with that
  // level's own instance index folded into the eventual leaf's own
  // `Row`, until a genuine leaf field (a plain scalar/vector/matrix/
  // single-member-wrapper, or a tight-vector marker) is reached.
  NestedStageIOField Nested = resolveNestedStageIOField(
      FieldTy, Residual, ValueTy, DL, UseTightArrayStride);
  IDStart += Nested.IDStart;
  // (Roadmap H117/H118) Folds this block-array instance's own index
  // into the eventual leaf's own `Row`, scaled by that leaf's own
  // per-instance `RowCount` -- `BlockInstance` is 0 for the (far more
  // common) non-arrayed-block case, leaving `Nested.Row` unchanged.
  // (Roadmap L368) Unless `Nested.DeferRowScale` -- the leaf's own
  // `RowCount` rows are still a whole, not-yet-decomposed value that
  // `storeStageIOValue`/`loadStageIOValue` will themselves decompose via
  // their own multiplicative `Row * RE + R`; pre-multiplying
  // `BlockInstance` by `Nested.RowCount` here too would double-scale it
  // (see `NestedStageIOField::DeferRowScale`'s own comment) -- fold
  // `BlockInstance` in additively instead, leaving the one necessary
  // multiplication to that same downstream call.
  uint64_t Row = Nested.DeferRowScale
                     ? BlockInstance + Nested.Row
                     : BlockInstance * Nested.RowCount + Nested.Row;
  return StageIOAccess{IDs.slice(IDStart, 1), AsConstant(Row),
                       AsConstant(Nested.Component), Vertex, IsOutput};
}

/// (Roadmap H101k) Reproduces `addElements`' own "array of block
/// instances (or a lone block instance) with exactly one real, non-
/// `BuiltIn`-decorated member" recognition -- see the much longer comment
/// on `addElements`' own `XfbBufferArrayStride` computation for the full
/// story -- purely from \p GV's LLVM type and `feme.spirv.
/// MemberDecorations` metadata, to substitute away any leading `[N x i8]`
/// pad `layOutStructIfOffsetsMatch` (SPIRVToLLVMPatterns.cpp) may have
/// synthesized ahead of that one real member, whenever its own declared
/// `Offset` needed a "tight vector" ABI substitution and wasn't already 0.
/// Both `addElements`' own `addElement` call (building this element's
/// `SignatureElement`) and `resolveStageIOAccess`'s own byte-offset
/// resolution (rewriting every actual load/store into it) must agree on
/// the exact same pad-free shape, or the two independently and
/// differently miscount this element's rows -- see
/// `resolveOffsetWithinElement`'s own recursion, which has no way to
/// peel a *2*-member struct the way `peelSingleMemberStruct` peels a
/// genuine 1-member one, and so previously stopped cold on the padded
/// shape, leaving the store's pointer operand unrewritten and the whole
/// global still referenced -- and thus still `external`, still
/// unresolved -- at JIT-link time (the `Symbols not found: [
/// spirv_var_N ]` crash `dEQP-VK.transform_feedback.fuzz.random_geometry.
/// all_instance_array.11` exposed). Returns \p GV's own, unmodified value
/// type for every other global, including a genuinely multi-member block
/// (`TakeBlockPath`'s own concern, entirely unaffected by this).
Type *getEffectiveStageIOValueType(GlobalVariable *GV) {
  Type *ValueTy = GV->getValueType();
  const MDNode *MemberMD = GV->getMetadata("feme.spirv.MemberDecorations");
  if (!MemberMD) {
    // (Roadmap L480) A single-member wrapper that carries no `Block`-level
    // member decorations of its own (so `MemberMD` above is null) whose one
    // real member is itself a genuine multi-member nested struct -- e.g. an
    // `Output` struct `%DataOutput = OpTypeStruct %Data` wrapping `%Data =
    // OpTypeStruct %mat2v4float %v4float %float %float %float %float`, the
    // shape `dEQP-VK.spirv_assembly.instruction.graphics.variable_init.
    // output.struct` uses for its never-explicitly-stored, initializer-only
    // `Output` variable -- is exactly `addElements`' own "single-member
    // `Block` ... whose one real member is itself a genuine multi-member
    // nested struct" case (see its own long comment, guarded by the same
    // `peelSingleMemberStruct`/`isGenuineMultiMemberNestedStruct` pair used
    // here): that construction-side path decomposes `%Data`'s own *six*
    // real members into six separate `SignatureElement`s/`ElementID`s, via
    // `addStageIOStructMembers(..., PeeledContent, ...)`, not one opaque
    // element for the outer wrapper. Returning the unpeeled `ValueTy`
    // (`%DataOutput`, a single-member struct) here left this access-side
    // resolution disagreeing with that: `resolveOffsetWithinElement` would
    // walk `%DataOutput`'s own *one* member while being handed as many
    // `ElementIDs` as `%Data`'s six real members, and `storeStageIOBlockValue`
    // /`loadStageIOBlockValue`'s own per-member loop then indexed
    // `%DataOutput`'s single-element `StructType` out of bounds -- an
    // `ExtractValueInst`/`InsertValueInst` member index crash that shares its
    // underlying type-indexing code (and so its assertion text) with
    // `GetElementPtrInst`'s own (`llvm::checkGEPType`'s "Invalid
    // GetElementPtrInst indices for type!"). Peeling to `%Data` here --
    // exactly the same peeled type `addElements` itself decomposed --
    // restores agreement between the two sides.
    Type *Peeled = peelSingleMemberStruct(ValueTy);
    if (Peeled != ValueTy && isGenuineMultiMemberNestedStruct(Peeled))
      return Peeled;
    return ValueTy;
  }
  auto *ArrTy = dyn_cast<ArrayType>(ValueTy);
  auto *PeekedST =
      dyn_cast<StructType>(ArrTy ? ArrTy->getElementType() : ValueTy);
  if (!PeekedST)
    return ValueTy;
  DenseMap<unsigned, ParsedSPIRVDecorations> MemberDecorations =
      parseSPIRVMemberDecorations(MemberMD);
  if (MemberDecorations.size() != 1 ||
      MemberDecorations.lookup(0).BuiltIn.has_value())
    return ValueTy;
  Type *RealMemberTy = PeekedST->getElementType(PeekedST->getNumElements() - 1);
  if (RealMemberTy == PeekedST)
    return ValueTy; // No leading pad -- already the real member's type.
  return ArrTy ? static_cast<Type *>(
                     ArrayType::get(RealMemberTy, ArrTy->getNumElements()))
               : RealMemberTy;
}

/// (Roadmap H101n) Remaps \p ByteOffset -- a byte offset \p Ptr's own
/// access chain actually resolved against \p GV's *real* (possibly
/// leading-pad'd) LLVM type -- into the corresponding byte offset within
/// `getEffectiveStageIOValueType(GV)`'s own, pad-stripped type, so the two
/// stay consistent with each other the same way `getEffectiveStageIOValueType`
/// already keeps the *type* consistent with `addElements`' own identical
/// substitution.
///
/// Needed only for an *array*-of-block-instances shape (\p EffectiveTy is
/// itself an `ArrayType`): each instance's own leading-pad struct is
/// `Gap` bytes wider than its pad-stripped, tightly-packed replacement, so
/// a raw byte offset from the real (wider, padded) global -- e.g. `k *
/// RealStride + Gap` for instance \p k's own real member -- must become
/// `k * PackedStride` before `resolveRowComponent`'s own array-peeling
/// loop (which walks the *pad-stripped* `EffectiveTy`, one `PackedStride`-
/// wide element per instance) can divide it into the right row at all.
/// Before this, that loop instead divided the *real*, still-padded offset
/// by the *packed* per-row size, since `resolveOffsetWithinElement` is
/// only ever handed `getEffectiveStageIOValueType`'s own pad-stripped
/// type, not \p GV's real one -- rounding every instance past the first to
/// a `Row` far outside the element's own `RowCount`, corrupting host
/// memory beyond `StageStorage.cpp`'s own allocated bounds for that
/// element (`dEQP-VK.transform_feedback.fuzz.random_geometry.
/// nested_structs_instance_arrays.44`'s own out-of-bounds
/// `buildStageStorage` write, found via valgrind, followed by case `.45`'s
/// own heap-corruption crash on the very next allocation).
///
/// A *lone* (non-array) leading-pad instance needs no such remapping:
/// `resolveRowComponent`'s own loop, given a scalar/vector \p ElemTy that
/// already matches the load/store's own value type exactly, never
/// descends into `Residual` at all -- see that function's own
/// `isShapeCompatible` check, which fires immediately for a pad-free
/// single-member element -- so \p ByteOffset never needs remapping there;
/// this function is only ever called for the array case, and asserts that
/// \p EffectiveTy is one.
uint64_t remapByteOffsetPastLeadingPad(GlobalVariable *GV, ArrayType *EffectiveTy,
                                       uint64_t ByteOffset,
                                       const DataLayout &DL) {
  auto *RealArrTy = cast<ArrayType>(GV->getValueType());
  auto *RealST = cast<StructType>(RealArrTy->getElementType());
  // `getPackedElementSize`, not `DL.getTypeAllocSize`, for both the real
  // struct's own per-instance stride and \p Gap: a genuine SPIR-V access
  // chain into this array addresses each instance `getPackedElementSize`
  // bytes apart, the same ABI-alignment-ignoring stride
  // `getPackedElementSize`'s own comment documents for a narrow-vector
  // element -- not `getTypeAllocSize`'s rounded-up one, which
  // over-estimates the real gap between instances whenever \p RealST's
  // own alignment exceeds its packed size (e.g. a `{ <3 x i32> }` single-
  // member wrapper, `getTypeAllocSize` 16 but really addressed 12 bytes
  // apart).
  uint64_t Gap = DL.getStructLayout(RealST)->getElementOffset(
      RealST->getNumElements() - 1);
  uint64_t RealStride = getPackedElementSize(RealST, DL);
  uint64_t PackedStride = getPackedElementSize(EffectiveTy->getElementType(), DL);
  if (!RealStride)
    return ByteOffset;
  uint64_t InstanceIdx = ByteOffset / RealStride;
  uint64_t Residual = ByteOffset % RealStride;
  if (Residual < Gap)
    return ByteOffset; // Should not happen for a real, legalized access.
  return InstanceIdx * PackedStride + (Residual - Gap);
}

/// Resolves \p Ptr -- a load/store's pointer operand -- against \p
/// ElementIDs (one entry per stage-IO global, one `ElementID` per struct
/// member for a builtin interface block, a single one for everything
/// else) into a `StageIOAccess`, or `std::nullopt` if \p Ptr does not
/// address a recognized stage-IO global at all. Tries
/// `getDynamicVertexIndexedAccess`'s dynamically-vertex-indexed shape
/// (roadmap H5b) first, falling back to `getStageIOBaseAndOffset`'s
/// ordinary constant-byte-offset one, and (roadmap H7w)
/// `getDynamicRowIndexedAccess`'s dynamically-row-indexed one last -- see
/// `resolveOffsetWithinElement`'s own comment for how each of the first
/// two resolves from there. (Roadmap H5f) The constant-offset fallback
/// itself peels a per-vertex-arrayed `Input` global's own outer array
/// dimension into `Vertex` too, via
/// `isPerVertexArrayInputGlobal`, so a *constant* `gl_in[k]` index is
/// routed the same way a non-constant one already is, rather than folding
/// into `Row` -- deliberately `Input`-only for every stage but `Mesh`
/// (see that helper's own comment on why a *constant* `Output`-array
/// index is not folded the same way there, roadmap H6b). (Roadmap H6k) A
/// mesh entry's own constant-indexed per-vertex/per-primitive `Output`
/// array access -- e.g. a small, compile-time-unrolled per-vertex output
/// loop, which is exactly the shape real `dEQP-VK.mesh_shader.ext.in_out.*`
/// cases compile mesh entries into -- gets the identical treatment via
/// `isPerVertexArrayMeshOutputGlobal`, using \p Stage to keep the fold
/// scoped to mesh alone. \p OutputGlobals (roadmap H2e) is checked to set
/// the result's `IsOutput`, so a caller can tell a genuinely-input load
/// from an `Output`-direction read-back.
std::optional<StageIOAccess> resolveStageIOAccess(
    IRBuilderBase &B, Value *Ptr, Type *ValueTy, const DataLayout &DL,
    const DenseMap<GlobalVariable *, SmallVector<uint32_t, 1>> &ElementIDs,
    const DenseSet<GlobalVariable *> &OutputGlobals, ShaderStage Stage) {
  if (std::optional<DynamicVertexIndexedAccess> Dyn =
          getDynamicVertexIndexedAccess(Ptr, DL, Stage)) {
    auto It = ElementIDs.find(Dyn->GV);
    if (It == ElementIDs.end())
      return std::nullopt;
    // (Roadmap H92) A second, genuinely dynamic row index (e.g.
    // `loc[pointIdx].elements[elemIdx]`) has nowhere to go in
    // `resolveOffsetWithinElement`'s own byte-offset-based recursion, so
    // build the `StageIOAccess` directly instead: `Dyn->Member` (roadmap
    // H7w) selects which of `It->second`'s signature elements the row
    // index applies to, so a real per-member builtin interface block
    // (e.g. `gl_in[vertNdx].gl_ClipDistance[i]`, `ClipDistance` being
    // `gl_PerVertex`'s second member, not its only one) resolves here too,
    // not just a plain single-element global.
    if (!Dyn->RowTerms.empty()) {
      // (Roadmap H117/H118) The `collectDynamicRowTerms`-delegated shape
      // (e.g. `blockSa[gl_InvocationID].blockSa[j].x`, a genuine
      // multi-member nested struct's own array dimension indexed
      // dynamically *and* followed by one more constant member-select):
      // `Dyn->Member` here is already the flattened leaf `IDStart`
      // `collectDynamicRowTerms` computed, exactly like
      // `DynamicRowIndexedAccess::Member`'s identically-named field.
      if (Dyn->Member >= It->second.size())
        return std::nullopt;
      Value *Row = unscaleDynamicRowForValueTy(
          B, combineDynamicRowTerms(B, Dyn->RowTerms), ValueTy);
      return StageIOAccess{ArrayRef(It->second).slice(Dyn->Member, 1), Row,
                           nullptr, Dyn->VertexIndex,
                           OutputGlobals.contains(Dyn->GV)};
    }
    if (Dyn->RowIndex) {
      if (Dyn->Member >= It->second.size())
        return std::nullopt;
      return StageIOAccess{ArrayRef(It->second).slice(Dyn->Member, 1),
                           Dyn->RowIndex, nullptr, Dyn->VertexIndex,
                           OutputGlobals.contains(Dyn->GV)};
    }
    // (Roadmap L348) A constant vertex/control-point index paired with a
    // genuinely dynamic trailing vector-lane select (e.g.
    // `gl_out[0].myOut[dynamicComponent]`) resolves directly here too,
    // mirroring `DynamicRowIndexedAccess::DynamicComponent`'s identical
    // handling just below for a non-vertex-arrayed global -- there is no
    // further row dimension (`Row` stays null) and no byte-offset
    // recursion needed (this *is* the leaf element already).
    if (Dyn->Component) {
      if (Dyn->Member >= It->second.size())
        return std::nullopt;
      Value *Component = B.CreateZExtOrTrunc(Dyn->Component, B.getInt32Ty());
      return StageIOAccess{ArrayRef(It->second).slice(Dyn->Member, 1),
                           nullptr, Component, Dyn->VertexIndex,
                           OutputGlobals.contains(Dyn->GV)};
    }
    Type *ElemTy = cast<ArrayType>(Dyn->GV->getValueType())->getElementType();
    return resolveOffsetWithinElement(
        ElemTy, It->second, Dyn->ByteOffset, ValueTy, DL,
        OutputGlobals.contains(Dyn->GV), Dyn->VertexIndex,
        /*AllowBlockArrayInstanceFold=*/false,
        hasXfbBufferDecoration(Dyn->GV),
        Dyn->GV->getMetadata("feme.spirv.NarrowMatrix") != nullptr);
  }

  std::optional<std::pair<GlobalVariable *, uint64_t>> BaseAndOffset =
      getStageIOBaseAndOffset(Ptr, DL);
  if (!BaseAndOffset) {
    // (Roadmap H7w) Neither of the above matched -- try a non-constant
    // index into a stage-IO element's own row dimension instead (e.g.
    // `gl_ClipDistance[i]` with a loop-carried `i`, or, roadmap
    // H115/H117/H118, a genuine multi-member nested struct member reached
    // through one or more such indices, e.g. `blockSa[i].z[j]`). Unlike
    // the two paths above, this one resolves directly to a single leaf
    // element, so it builds its own `StageIOAccess` rather than routing
    // through `resolveOffsetWithinElement`'s byte-offset-based recursion,
    // which has no way to represent a non-constant `Row` mid-recursion.
    // (Roadmap L502) `resolveInterpolantAddress`'s own extractelement-
    // based address reconstruction (`SPIRVToLLVMPatterns.cpp`) for a
    // pull-model interpolation of one constant lane/component of a
    // vector-typed element living inside a dynamically row-indexed array
    // (e.g. `interpolateAtCentroid(arr[dynamicIdx].y)`,
    // `dEQP-VK.pipeline.*.multisample_interpolation.
    // nonuniform_interpolant_indexing.*`) produces a *pair* of nested
    // `getelementptr`s rather than one combined access chain: an inner,
    // `[N x i8]`-sourced `getelementptr` selecting the dynamic row (the
    // only shape `getDynamicRowIndexedAccess`'s own `OuterGEP` branch
    // recognizes), wrapped by an *outer*, plain-`i8`-sourced
    // `getelementptr` with one *constant* index giving the leaf
    // component's raw byte offset within that row (`.y` of a `vec2` ->
    // byte offset 4). `getDynamicRowIndexedAccess` itself has no way to
    // turn that raw byte offset back into a lane index (it never sees
    // `ValueTy`), so peel the outer wrapper off here instead -- using
    // `ValueTy`'s own store size (always the scalar leaf type a
    // pull-model interpolation call's own result type names) to convert
    // it -- before letting `getDynamicRowIndexedAccess` resolve what's
    // left exactly like it already does for the one-level shape.
    std::optional<uint64_t> PeeledByteOffset;
    Value *DynPtr = peelConstantComponentGEP(Ptr, PeeledByteOffset);
    std::optional<uint64_t> PeeledComponent;
    if (PeeledByteOffset) {
      uint64_t LaneSize = DL.getTypeStoreSize(ValueTy);
      if (LaneSize && *PeeledByteOffset % LaneSize == 0)
        PeeledComponent = *PeeledByteOffset / LaneSize;
      else
        DynPtr = Ptr; // Not a lane-aligned offset -- do not misattribute.
    }
    if (auto Dyn = getDynamicRowIndexedAccess(DynPtr, DL, Stage)) {
      auto It = ElementIDs.find(Dyn->GV);
      if (It == ElementIDs.end())
        return std::nullopt;
      if (Dyn->Member >= It->second.size())
        return std::nullopt;
      Value *RowIndex = unscaleDynamicRowForValueTy(
          B, combineDynamicRowTerms(B, Dyn->Terms), ValueTy);
      // (Roadmap L138) `Dyn->DynamicComponent` may still carry whatever
      // integer width the original `getelementptr`'s own dynamic index
      // happened to use (e.g. `i64`, matching the real compiled CTS
      // shape this fixes) -- normalize it to `i32` here, exactly like
      // every other `Value*` operand `StageIOAccess`'s consumers
      // (`loadStageIOValue`/`storeStageIOValue`) build `add`/`mul` IR
      // against, which all assume a uniform `i32` width.
      Value *Component = Dyn->DynamicComponent
                             ? B.CreateZExtOrTrunc(Dyn->DynamicComponent,
                                                   B.getInt32Ty())
                             : nullptr;
      // (Roadmap L502) `PeeledComponent` only ever applies to the whole-
      // row shape above (`Dyn->DynamicComponent` null, meaning
      // `getDynamicRowIndexedAccess` selected an entire vector-typed row
      // with no further lane narrowing of its own) -- a case that
      // already set its own `Component` from the *inner* GEP's own
      // dynamic lane select takes precedence and is never overwritten.
      if (!Component && PeeledComponent)
        Component = B.getInt32(static_cast<uint32_t>(*PeeledComponent));
      return StageIOAccess{ArrayRef(It->second).slice(Dyn->Member, 1),
                           RowIndex, Component, nullptr,
                           OutputGlobals.contains(Dyn->GV)};
    }
    return std::nullopt;
  }
  auto [GV, ByteOffset] = *BaseAndOffset;
  auto It = ElementIDs.find(GV);
  if (It == ElementIDs.end())
    return std::nullopt;

  // (Roadmap H5f) A *constant*-indexed `gl_in[k]`-shaped access folds
  // entirely into a plain byte offset above -- `getStageIOBaseAndOffset`'s
  // constant-offset walk has no trouble with a constant array index --
  // landing here rather than `getDynamicVertexIndexedAccess`'s own
  // non-constant path. Peel that same outer per-vertex array dimension
  // for consistency: fold the constant vertex index into `Vertex`, not an
  // ordinary `Row` the way `resolveOffsetWithinElement` below would
  // otherwise read it as (exactly what this global's shape did before
  // this row). (Roadmap H6k) A mesh entry's own constant-indexed
  // per-vertex/per-primitive `Output` array access takes the identical
  // fold, via `isPerVertexArrayMeshOutputGlobal` -- both a plain
  // user-defined varying array *and* a builtin interface block
  // (`gl_MeshVerticesEXT`/`gl_MeshPrimitivesEXT`, e.g. a real
  // `gl_MeshVerticesEXT[k].gl_Position = ...`, glslang's own
  // compile-time-unrolled shape for a small, fixed `max_vertices`):
  // `resolveOffsetWithinElement` below already knows how to pick the
  // right member's own `ElementID` out of a struct-shaped element type,
  // exactly the same way it does for `getDynamicVertexIndexedAccess`'s own
  // non-constant-index counterpart just above, so there is nothing
  // block-specific left to do here. Without this fold, a
  // compile-time-unrolled per-vertex output store's constant index folds
  // into `Row` instead, past that (now correctly peeled, roadmap H6j)
  // element's own `RowCount == 1`, corrupting host memory beyond its
  // storage's own bounds. Left alone for a whole-global aggregate access
  // (\p ValueTy names the entire array, e.g. copying every vertex's value
  // at once), which has no single vertex to peel out.
  unsigned AddrSpace = 0;
  if ((isPerVertexArrayInputGlobal(GV, AddrSpace, Stage) ||
       isPerVertexArrayMeshOutputGlobal(GV, AddrSpace, Stage)) &&
      ValueTy != GV->getValueType()) {
    auto *ArrTy = cast<ArrayType>(GV->getValueType());
    Type *ElemTy = ArrTy->getElementType();
    uint64_t VertexSize = getPackedElementSize(ElemTy, DL);
    if (VertexSize) {
      uint64_t VertexIdx = ByteOffset / VertexSize;
      uint64_t Residual = ByteOffset % VertexSize;
      Value *Vertex =
          ConstantInt::get(Type::getInt32Ty(GV->getContext()), VertexIdx);
      return resolveOffsetWithinElement(
          ElemTy, It->second, Residual, ValueTy, DL,
          OutputGlobals.contains(GV), Vertex,
          /*AllowBlockArrayInstanceFold=*/false, hasXfbBufferDecoration(GV),
          GV->getMetadata("feme.spirv.NarrowMatrix") != nullptr);
    }
  }

  // (Roadmap H101k) `getEffectiveStageIOValueType` -- rather than `GV->
  // getValueType()` directly -- strips away any leading `[N x i8]` pad an
  // array-of-block-instances (or lone-instance) single-real-member
  // global's own LLVM type may have gained from a nonzero-offset "tight
  // vector" member substitution, so this agrees with `addElements`' own
  // identical substitution when it built this global's `SignatureElement`
  // in the first place -- see that helper's own comment for why the two
  // must match. (Roadmap H101n) An array-of-instances shape also needs
  // `ByteOffset` itself remapped past that same pad -- see
  // `remapByteOffsetPastLeadingPad`'s own comment for why.
  Type *EffectiveTy = getEffectiveStageIOValueType(GV);
  if (EffectiveTy != GV->getValueType()) {
    if (auto *EffectiveArrTy = dyn_cast<ArrayType>(EffectiveTy);
        EffectiveArrTy && isa<ArrayType>(GV->getValueType())) {
      ByteOffset =
          remapByteOffsetPastLeadingPad(GV, EffectiveArrTy, ByteOffset, DL);
    } else if (auto *RealST = dyn_cast<StructType>(GV->getValueType())) {
      // (Roadmap L364) The "lone-instance" leading-pad case
      // `getEffectiveStageIOValueType`'s own comment calls out but which
      // this code never actually handled: \p GV's real type here is a
      // single `<{ [Gap x i8], RealMemberTy }>` struct, *not* an array of
      // such structs (that's `remapByteOffsetPastLeadingPad`'s own
      // concern, above) -- so there is no per-instance stride to divide
      // by, just one constant \p Gap to subtract once, unconditionally,
      // before `resolveRowComponent` walks `EffectiveTy` (which starts
      // its own array-peeling loop assuming \p ByteOffset is already
      // relative to array index 0). Left unhandled, a real GEP offset
      // into this member (e.g. `64 + i * TightStride` for a plain
      // `vec3 var[4][2]` output needing this pad, roadmap L364's own
      // `basic_arrays.1`) stayed `Gap` bytes too large, which
      // `resolveRowComponent`'s self-discovering stride still happened
      // to divide "successfully" (since `Gap` here was itself a multiple
      // of the candidate stride), silently landing two rows deeper than
      // the real row 0 -- out of range by the same `Gap`-sized margin
      // once every array index was accounted for, corrupting
      // `StageStorage` past this element's own allocated bounds.
      uint64_t Gap = DL.getStructLayout(RealST)->getElementOffset(
          RealST->getNumElements() - 1);
      if (ByteOffset >= Gap)
        ByteOffset -= Gap;
    }
    // (Roadmap L480) A genuine whole-global store/load (\p ValueTy is the
    // same un-peeled type `GV->getValueType()` names, e.g. the synthesized
    // `store %DataOutput @spirv_var_7's-initializer, ptr @spirv_var_7`
    // `addElements`' own "single-member `Block` ... whose one real member is
    // itself a genuine multi-member nested struct" case
    // (`getEffectiveStageIOValueType`'s own comment) synthesizes for a
    // never-explicitly-stored `Output` global) must have \p ValueTy peeled
    // the same way \p EffectiveTy already was, or the `ValueTy == ST`
    // whole-access shortcut `resolveOffsetWithinElement` depends on below
    // never matches -- for this shape, that shortcut's failure let a
    // single-member-struct-shaped `ValueTy` fall through into this
    // function's own per-member `StructLayout` resolution instead, which
    // returned only the *first* real member's own `ElementID` while \p Val
    // itself (unpeeled by the caller) was still the whole aggregate --
    // `storeStageIOValue` then tried to widen that whole-aggregate
    // (struct-typed) `Val` as if it were one scalar/vector leaf,
    // `ConstantVector::getSplat`'s own "element type of a VectorType must
    // be ... a valid target extension type" assertion in `FunctionWidener::
    // getWidened` (`variable_init.output.struct`'s second crash, exposed
    // only once the first, `checkGEPType`, crash this same roadmap entry
    // fixed stopped masking it). A partial (GEP-reached) access's own \p
    // ValueTy is never equal to `GV->getValueType()` to begin with (it
    // already names just the narrower sub-element being read/written), so
    // this peel is safe to apply unconditionally whenever the two are
    // still equal here.
    if (ValueTy == GV->getValueType())
      ValueTy = EffectiveTy;
  }
  // (Roadmap H117/H118, extended by L366) Mirrors `addElements`' own
  // `TakeBlockPath` construction-side check exactly: a block array's
  // outer dimension only folds into each member's own `RowCount` (and so
  // only `resolveOffsetWithinElement`'s own `BlockInstance` byte-offset
  // math may run here) for a genuinely `patch`-qualified block array, or
  // (roadmap L366) the genuine non-`Patch` multi-member XFB "array of
  // block instances" case `isMultiMemberXfbBlockArrayGlobal` recognizes --
  // never the single-member sub-case (`XfbBufferArrayStride` below
  // already models that one separately) nor any other shape, which still
  // leaves `AllowBlockArrayInstanceFold` false, exactly as before this
  // milestone. See `resolveOffsetWithinElement`'s own
  // `AllowBlockArrayInstanceFold` parameter comment for why passing this
  // unconditionally corrupted `StageStorage`.
  bool AllowBlockArrayInstanceFold =
      isMultiMemberXfbBlockArrayGlobal(GV, Stage);
  if (!AllowBlockArrayInstanceFold) {
    if (const MDNode *MemberMD =
            GV->getMetadata("feme.spirv.MemberDecorations")) {
      for (const auto &KV : parseSPIRVMemberDecorations(MemberMD)) {
        AllowBlockArrayInstanceFold = KV.second.Patch;
        break;
      }
    }
  }
  return resolveOffsetWithinElement(EffectiveTy, It->second, ByteOffset,
                                    ValueTy, DL, OutputGlobals.contains(GV),
                                    /*Vertex=*/nullptr,
                                    AllowBlockArrayInstanceFold,
                                    hasXfbBufferDecoration(GV),
                                    GV->getMetadata("feme.spirv.NarrowMatrix") !=
                                        nullptr);
}

/// (Roadmap L136) Builds the loaded value for a load whose pointer operand
/// is -- directly, or through a chain of `select`s -- one or more
/// resolvable stage-IO accesses: LLVM's own early canonicalization
/// commonly turns a two-arm `if (cond) tmp = a; else tmp = b;` shape, when
/// both arms are a single, side-effect-free load apiece, into one `load
/// ptr (select cond, %a, %b)` instead -- selecting *which address* to
/// read from at the pointer level, not which *value* the read produces
/// (exactly the shape `dEQP-VK.draw.renderpass.output_location.shuffle.
/// inputs-outputs`'s own fragment shader takes: `frag_out0 = cond ?
/// color_in0 : color_in1;`, each of `color_in0`/`color_in1` its own
/// distinct stage-IO global). `resolveStageIOAccess` above only ever
/// walks a `getelementptr`/`ConstantExpr` chain down to a single
/// `GlobalVariable` base (`getStageIOBaseAndOffset`'s own
/// `stripAndAccumulateConstantOffsets`); a `select`-typed pointer has no
/// single base for that walk to find, so it returns `std::nullopt` and
/// (before this fix) left the load -- and both stage-IO globals its
/// selected pointer could still reach -- entirely unconverted, surviving
/// unresolved all the way to JIT-link time as undefined external symbols
/// (`"Symbols not found: [ spirv_var_N, spirv_var_M ]"`). Recurses through
/// a `select`-of-`select` chain (the shape an `if`/`else if`/`else` ladder
/// folds into) to support more than two arms; returns `nullptr` if any
/// leaf fails to resolve to a stage-IO access, leaving the caller free to
/// fall back to its own other, non-stage-IO interpretations exactly as if
/// this helper had never been tried.
Value *resolveSelectedStageIOLoad(
    IRBuilderBase &B, Value *Ptr, Type *ValueTy, const DataLayout &DL,
    const DenseMap<GlobalVariable *, SmallVector<uint32_t, 1>> &ElementIDs,
    const DenseSet<GlobalVariable *> &OutputGlobals, ShaderStage Stage,
    const EntrySignature &Sig, ShadowValueMap &ShadowValues) {
  if (auto *Sel = dyn_cast<SelectInst>(Ptr)) {
    Value *TrueVal =
        resolveSelectedStageIOLoad(B, Sel->getTrueValue(), ValueTy, DL,
                                   ElementIDs, OutputGlobals, Stage, Sig,
                                   ShadowValues);
    if (!TrueVal)
      return nullptr;
    Value *FalseVal =
        resolveSelectedStageIOLoad(B, Sel->getFalseValue(), ValueTy, DL,
                                   ElementIDs, OutputGlobals, Stage, Sig,
                                   ShadowValues);
    if (!FalseVal)
      return nullptr;
    return B.CreateSelect(Sel->getCondition(), TrueVal, FalseVal);
  }
  std::optional<StageIOAccess> Access =
      resolveStageIOAccess(B, Ptr, ValueTy, DL, ElementIDs, OutputGlobals,
                           Stage);
  if (!Access)
    return nullptr;
  Value *Zero = B.getInt32(0);
  Value *Row = Access->Row ? Access->Row : Zero;
  Value *Component =
      Access->Component
          ? Access->Component
          : B.getInt32(resolveElementBaseComponent(Sig, Access->ElementIDs));
  Value *Vertex = Access->Vertex ? Access->Vertex : Zero;
  return loadStageIOBlockValue(B, ValueTy, Access->ElementIDs, Row, Component,
                               Vertex, Ptr->getName(),
                               Access->IsOutput ? &ShadowValues : nullptr);
}

/// Rewrites \p F's already-legalized `llvm.spv.discard`/`.demote.to.helper.
/// invocation`/derivative/quad-read intrinsic calls into their `feme.
/// stage.*` peers (mirroring `canonicalizeDXILStage`'s handling of the same
/// operations' DXIL-derived forms). Unlike the rest of
/// `canonicalizeSPIRVStage`, this rewrite needs no stage-IO/signature
/// context at all -- it is purely a per-intrinsic-call rewrite -- so it is
/// both a part of that function (for a real stage entry point) and, on its
/// own, safe and correct to run on any function whatsoever, including a
/// helper function with no shader-stage attribute of its own (see
/// `CanonicalizeStagePass::run`'s own comment on why that case matters: a
/// GLSL/glslang-sourced helper function containing a discard reached via a
/// function call, rather than inlined into the entry point, would otherwise
/// never have its `llvm.spv.discard` rewritten at all, since
/// `CanonicalizeStagePass::run`'s own dispatch loop only ever visits a
/// function carrying a recognized `feme::getShaderStage` attribute).
bool rewriteSPIRVDiscardAndDerivativeIntrinsics(Function &F) {
  bool Changed = false;

  // `llvm.spv.discard` (SPIR-V's `OpKill`) is unconditional, unlike DXIL's
  // `Discard`/`feme.stage.discard`, which both always take a condition; a
  // constant-true condition preserves that meaning exactly.
  Changed |= forEachIntrinsicCall(F, Intrinsic::spv_discard, [](CallInst &CI) {
    IRBuilder<> B(&CI);
    createStageDiscard(B, B.getTrue());
    CI.eraseFromParent();
    return true;
  });

  // `llvm.spv.demote.to.helper.invocation` (SPIR-V's
  // `OpDemoteToHelperInvocation`, roadmap E11) is likewise unconditional,
  // and -- unlike `llvm.spv.discard`/`OpKill` -- non-terminating: it only
  // narrows the invocation's side-effect mask, matching
  // `feme.stage.demote`'s own semantics exactly (see StageOps.h), so it
  // needs no further adjustment beyond the same constant-true condition.
  Changed |= forEachIntrinsicCall(F, Intrinsic::spv_demote_to_helper_invocation,
                                  [](CallInst &CI) {
                                    IRBuilder<> B(&CI);
                                    createStageDemote(B, B.getTrue());
                                    CI.eraseFromParent();
                                    return true;
                                  });

  // (Roadmap L291) `llvm.spv.is.helper.invocation` (SPIR-V's
  // `OpIsHelperInvocationEXT`, the read-only counterpart to
  // `OpDemoteToHelperInvocation` just above) raises directly into
  // `createStageIsHelper()`, the exact same `feme.stage.is_helper` op
  // DXIL's own `IsHelperLane`(221) opcode and SPIR-V's `BuiltIn
  // HelperInvocation` (`gl_HelperInvocation`, roadmap L270) both already
  // raise to -- a shader may use any of these three forms to read "is this
  // invocation currently a helper invocation" (DXIL has no separate
  // builtin-variable form at all; SPIR-V/GLSL has both a builtin-variable
  // form, `gl_HelperInvocation`, predating `SPV_EXT_demote_to_helper_
  // invocation`, and this instruction form, `helperInvocationEXT()`, added
  // alongside that extension) and all three must observe the exact same
  // runtime value.
  Changed |= forEachIntrinsicCall(F, Intrinsic::spv_is_helper_invocation,
                                  [](CallInst &CI) {
                                    IRBuilder<> B(&CI);
                                    CallInst *New = createStageIsHelper(B);
                                    CI.replaceAllUsesWith(New);
                                    CI.eraseFromParent();
                                    return true;
                                  });

  // SPIR-V's plain `OpDPdx`/`OpDPdy` (raised as `llvm.spv.ddx`/`.ddy`) leave
  // fine-vs-coarse precision to the implementation; this conservatively
  // maps them to the fine variant, matching `feme.stage.derivative.*`'s two
  // *explicit*-precision forms exactly and never coarsening precision the
  // source did not ask for.
  static const std::pair<Intrinsic::ID, StageOpKind> SPIRVDerivativeMappings[] =
      {
          {Intrinsic::spv_ddx, StageOpKind::DerivativeXFine},
          {Intrinsic::spv_ddy, StageOpKind::DerivativeYFine},
          {Intrinsic::spv_ddx_fine, StageOpKind::DerivativeXFine},
          {Intrinsic::spv_ddy_fine, StageOpKind::DerivativeYFine},
          {Intrinsic::spv_ddx_coarse, StageOpKind::DerivativeXCoarse},
          {Intrinsic::spv_ddy_coarse, StageOpKind::DerivativeYCoarse},
      };
  for (const auto &Mapping : SPIRVDerivativeMappings) {
    Intrinsic::ID ID = Mapping.first;
    StageOpKind Kind = Mapping.second;
    Changed |= forEachIntrinsicCall(F, ID, [&](CallInst &CI) {
      IRBuilder<> B(&CI);
      CallInst *New = createStageDerivative(B, Kind, CI.getArgOperand(0));
      CI.replaceAllUsesWith(New);
      CI.eraseFromParent();
      return true;
    });
  }

  static const std::pair<Intrinsic::ID, uint8_t> SPIRVQuadReadMappings[] = {
      {Intrinsic::spv_quad_read_across_x, 0},
      {Intrinsic::spv_quad_read_across_y, 1},
      {Intrinsic::spv_quad_read_across_diagonal, 2},
  };
  for (const auto &Mapping : SPIRVQuadReadMappings) {
    Intrinsic::ID ID = Mapping.first;
    uint8_t Direction = Mapping.second;
    Changed |= forEachIntrinsicCall(F, ID, [&](CallInst &CI) {
      IRBuilder<> B(&CI);
      CallInst *New = createStageQuadRead(B, CI.getArgOperand(0), Direction);
      CI.replaceAllUsesWith(New);
      CI.eraseFromParent();
      return true;
    });
  }

  return Changed;
}

/// (Roadmap H170) Every non-entry, non-declaration function transitively
/// reachable from \p Entry's own direct/indirect calls: a GLSL/glslang-
/// sourced helper function `feme::cpu::InlineHelperFunctionsPass` has not
/// yet inlined away when `canonicalizeSPIRVStage` (below) runs (it runs
/// *before* that pass -- see this pipeline's own ordering comment in
/// `feme::cpu::runPipeline`, Pipeline.cpp), which -- unlike an HLSL/DXIL-
/// sourced entry, always fully inlined by `dxc` well before this pipeline
/// ever sees it -- can itself directly reference a module-scope `Input`/
/// `Output`-storage-class global (GLSL has no notion of passing such a
/// variable "by value" the way `dxc` lowers an HLSL derivative helper's
/// parameter; it simply names the global directly from inside the
/// callee). Without this, `canonicalizeSPIRVStage`'s own single-function
/// walk over \p Entry's instructions never sees such a helper's own direct
/// load/store at all, leaving it a raw, never-converted access to a
/// SPIR-V-derived global with no definition anywhere -- surviving,
/// unconverted, straight through `InlineHelperFunctionsPass`'s later
/// inlining to reach the CPU JIT as a truly external symbol: `JIT session
/// error: Symbols not found: [ spirv_varN ]` at `vkCreateGraphicsPipelines`
/// time (confirmed via `dEQP-VK.glsl.derivate.dfdx.in_function.
/// vec4_highp`, whose helper function reads its `in` varying directly).
/// A depth-first walk of direct call sites, stopping at any recognized
/// entry point (`getShaderStage` -- this milestone assumes a helper is
/// only ever reachable from one real entry per compiled module, the only
/// shape GLSL's own module-scope-global-capturing helpers can take in
/// practice) or a declaration (an external function has no body of its
/// own to scan), and never revisiting the same callee twice (`Seen`
/// guards both correctness for a mutually-recursive-looking call graph a
/// real shader never has and pointless repeat work for a helper called
/// from more than one site).
void collectReachableHelperFunctions(Function &Entry,
                                     SmallVectorImpl<Function *> &Helpers) {
  SmallPtrSet<Function *, 8> Seen;
  SmallVector<Function *, 8> WorkList{&Entry};
  while (!WorkList.empty()) {
    Function *Cur = WorkList.pop_back_val();
    for (Instruction &I : instructions(Cur)) {
      auto *CI = dyn_cast<CallInst>(&I);
      Function *Callee = CI ? CI->getCalledFunction() : nullptr;
      if (!Callee || Callee->isDeclaration() || isShaderEntryPoint(*Callee) ||
          !Seen.insert(Callee).second)
        continue;
      Helpers.push_back(Callee);
      WorkList.push_back(Callee);
    }
  }
}

/// Rewrites \p F's SPIR-V-derived stage IR into `feme.stage.*`: its
/// `Input`/`Output` interface-variable loads/stores (address space 7/8,
/// see `isSPIRVStageIOGlobal`) into `feme.stage.input.load`/
/// `output.store` -- building and attaching this entry's
/// `feme::EntrySignature` along the way, the piece roadmap R19 explicitly
/// deferred to this milestone (see "Signature reflection" in
/// feme/docs/FeMeGraphicsDesign.md) -- its already-legalized
/// `llvm.spv.discard`/derivative/quad-read intrinsic calls into their
/// `feme.stage.*` peers, mirroring `canonicalizeDXILStage`'s handling of the
/// same operations' DXIL-derived forms, and (roadmap H6i) a task entry's
/// bounded payload writes (address space 14, see `isTaskPayloadGlobal`)
/// into `feme.stage.task.payload.store`.
bool canonicalizeSPIRVStage(
    Function &F, ShaderStage Stage, SPIRVCanonicalPhase Phase,
    const DenseSet<GlobalVariable *> &OriginallyUnusedGlobals = {}) {
  bool Changed = false;

  // (Roadmap H170) A GLSL/glslang-sourced entry's own helper function(s)
  // -- unlike an HLSL/DXIL-sourced entry, always fully inlined by `dxc`
  // well before this pipeline ever sees it -- can themselves directly
  // reference a module-scope stage-IO global; every function below
  // (`F` plus any such reachable helper) is walked for discovery and,
  // further down, for the actual load/store rewrite, so a helper's own
  // direct access is converted here rather than surviving, raw, into
  // `feme::cpu::InlineHelperFunctionsPass`'s later inlining (see
  // `collectReachableHelperFunctions`'s own comment for the full story).
  SmallVector<Function *, 4> Helpers;
  collectReachableHelperFunctions(F, Helpers);
  SmallVector<Function *, 4> Functions{&F};
  Functions.append(Helpers.begin(), Helpers.end());

  // Discover this entry's stage-IO globals in two passes -- inputs, then
  // outputs -- so their assigned `ElementID`s land in the same
  // inputs-before-outputs order `feme::dxil::convertEntrySignature` already
  // uses (see `collectElementIDsByDirection`'s comment), keeping the two
  // formats' numbering conventions consistent.
  SmallVector<GlobalVariable *> InputGlobals, OutputGlobals;
  DenseSet<GlobalVariable *> Seen;
  // (Roadmap L339) A pre-scan of every `StoreInst` reachable in \p F /
  // its helpers, so the discovery loop below can tell a genuine
  // per-vertex *write* this phase's own body performs (e.g.
  // `cross_invocation_per_vertex`'s own `in_te_data1`) apart from a
  // genuine cross-invocation *read* of another, already-completed
  // control point's own output (`in_te_data0` in that same shape,
  // `gl_InvocationID + 1`-indexed -- SPIR-V gives that defined behavior
  // once the one barrier this phase sits after has run) -- both are
  // address-space-8, non-`Patch`-decorated, non-captured-value globals,
  // and only this scan tells them apart; `classifySPIRVElement` itself
  // sees one `GlobalVariable*` with no notion of "this particular use".
  DenseSet<GlobalVariable *> StoredInPhase;
  {
    const DataLayout &StoreScanDL = F.getParent()->getDataLayout();
    for (Function *Fn : Functions)
      for (Instruction &I : instructions(Fn))
        if (auto *SI = dyn_cast<StoreInst>(&I)) {
          SmallVector<GlobalVariable *, 2> GVs;
          collectStageIOGlobalsThroughSelect(SI->getPointerOperand(),
                                             StoreScanDL, Stage, GVs);
          for (GlobalVariable *GV : GVs)
            StoredInPhase.insert(GV);
        }
  }
  // (Roadmap L270) `BuiltIn HelperInvocation` (`gl_HelperInvocation`)
  // globals discovered below -- routed to `createStageIsHelper()` by the
  // load-rewriting loop further down, never through the ordinary
  // `InputGlobals`/`SignatureElement` path. See the discovery loop's own
  // comment on why.
  DenseSet<GlobalVariable *> HelperInvocationGlobals;
  const DataLayout &DL = F.getParent()->getDataLayout();
  for (Function *Fn : Functions) {
    for (Instruction &I : instructions(Fn)) {
      // (Roadmap L136) A `select`-typed pointer operand can reach more
      // than one distinct stage-IO global at once (see
      // `collectStageIOGlobalsThroughSelect`'s own comment); collect
      // every one of them here rather than the single `GlobalVariable*`
      // `getStageIOGlobal` alone would resolve to (`nullptr` for a
      // `select`, silently dropping every global it reaches).
      SmallVector<GlobalVariable *, 2> GVs;
      if (auto *LI = dyn_cast<LoadInst>(&I))
        collectStageIOGlobalsThroughSelect(LI->getPointerOperand(), DL, Stage,
                                           GVs);
      else if (auto *SI = dyn_cast<StoreInst>(&I))
        collectStageIOGlobalsThroughSelect(SI->getPointerOperand(), DL, Stage,
                                           GVs);
      else if (auto *CI = dyn_cast<CallInst>(&I)) {
        // (Roadmap L115(b)) A pull-model interpolation marker call's own
        // `Interpolant` pointer operand (its first argument -- see
        // `GLInterpolateAt*Pattern`, SPIRVToLLVMPatterns.cpp) reaches a
        // stage-IO global exactly like an ordinary load's pointer
        // operand does, and must be discovered here the same way, or it
        // would never receive an `ElementID` at all.
        if (getSPIRVInterpolateAtMarkerKind(*CI))
          collectStageIOGlobalsThroughSelect(CI->getArgOperand(0), DL, Stage,
                                             GVs);
      }
      for (GlobalVariable *GV : GVs) {
        unsigned AddrSpace = 0;
        if (!isSPIRVStageIOGlobal(GV, AddrSpace) || !Seen.insert(GV).second)
          continue;
        ParsedSPIRVDecorations D =
            parseSPIRVDecorations(GV->getMetadata("spirv.Decorations"));
        // (Roadmap L270) `HelperInvocation` (`BuiltIn` 23, `gl_
        // HelperInvocation`) is not an ordinary per-invocation *varying*
        // input like `FrontFacing`/`SampleId` just below -- it has no
        // fragment-side `Location` to link against a vertex-stage output
        // at all (glslang never decorates it with one, matching every
        // other `gl_*` builtin), so routing it through the ordinary
        // `addElement`/`SignatureElement::Location` machinery the same
        // way `FrontFacing` is (`getSystemValueForBuiltIn`'s switch, just
        // below in this file) leaves it wrongly classified as a plain,
        // `Location`-less user varying instead of the system value it
        // is -- exactly the `"fragment input element N has no location
        // to link against a vertex output"` `vkCreateGraphicsPipelines`
        // rejection this fixes (`dEQP-VK.glsl.atomic_operations.*`'s own
        // fragment-stage variants: glslang always guards a fragment
        // shader's SSBO/image read-modify-write with `if
        // (!gl_HelperInvocation) { ... }`, so every one of them
        // statically reads this builtin). Instead, skip adding it to
        // `InputGlobals` entirely here -- the load-rewriting loop further
        // down recognizes this same `HelperInvocation` builtin globals set
        // (`HelperInvocationGlobals`, populated right below) and rewrites
        // every one of its loads directly into `createStageIsHelper()`,
        // the same `feme.stage.is_helper` op DXIL's own `IsHelperLane`(221)
        // opcode already raises to just above in this file -- a query the
        // rest of this pipeline (`SIMDize`/`Linearize`/`ReferenceLowering`/
        // `ValidateStage`) already fully supports end to end.
        if (D.BuiltIn && *D.BuiltIn == 23) { // HelperInvocation
          HelperInvocationGlobals.insert(GV);
          continue;
        }
        SPIRVElementInfo Info = classifySPIRVElement(
            Stage, Phase, AddrSpace, D, GV, StoredInPhase.contains(GV));
        (Info.IsOutput ? OutputGlobals : InputGlobals).push_back(GV);
      }
    }
  }

  // (Roadmap L134(d)) A fragment shader can statically use `gl_SampleID`/
  // `gl_SamplePosition` (SPIR-V `BuiltIn SampleId`/`SamplePosition`)
  // purely by referencing the builtin without ever consuming its loaded
  // value (e.g. a bare `gl_SampleID;` expression statement, which
  // `dEQP-VK.draw.*.implicit_sample_shading.sample_{id,position}_static_
  // use` deliberately does) -- per the Vulkan spec, this still counts as
  // "statically uses an input variable decorated with SampleId or
  // SamplePosition" and must force per-sample shading (see
  // `Executor.cpp`'s own `PerSampleShading` check), but the load/store-
  // instruction walk above can never discover it: with no consumer for
  // the loaded value, SPIR-V-to-LLVM import never materializes a load
  // instruction referencing the global's pointer operand at all, so the
  // global is never visited above. Walk every remaining (not yet `Seen`)
  // module-scope stage-IO global directly and add any `SampleId`/
  // `SamplePosition` input found this way too, so it still gets a
  // `SignatureElement` `Executor.cpp`'s `findElement` can see. Narrowly
  // scoped to just these two builtins (rather than every unused stage-IO
  // global) since they are the only ones the spec ties to an implicit
  // pipeline-state change a *later* consumer (the executor, not this
  // entry's own body) must react to.
  for (GlobalVariable &GV : F.getParent()->globals()) {
    if (Seen.contains(&GV))
      continue;
    unsigned AddrSpace = 0;
    if (!isSPIRVStageIOGlobal(&GV, AddrSpace) || AddrSpace != 7)
      continue;
    ParsedSPIRVDecorations D =
        parseSPIRVDecorations(GV.getMetadata("spirv.Decorations"));
    if (!D.BuiltIn || (*D.BuiltIn != 18 && *D.BuiltIn != 19))
      continue;
    Seen.insert(&GV);
    InputGlobals.push_back(&GV);
  }

  // (Roadmap L271) A vertex/geometry/tessellation-evaluation entry's own
  // declared-but-never-written `out` varying (e.g.
  // `dEQP-VK.glsl.atomic_operations.*_vertex`'s own `outData`:
  // `vktShaderExecutor.cpp`'s `ShaderExecutor` framework always declares
  // one `layout(location=...) out` variable per `ShaderSpec::outputs`
  // entry and links the fragment stage's own passthrough input against
  // the same location, but this particular shader body never actually
  // assigns it -- legal per the Vulkan spec, whose value is then simply
  // left undefined for the consuming fragment stage to read) is invisible
  // to the load/store walk above for the same "no instruction to
  // discover through" reason `SampleId`/`SamplePosition` just above is --
  // except here it is the *producing* stage's own output missing an
  // element, not the consuming stage's input, so omitting it instead
  // leaves the fragment stage's own genuinely `Location`-matching input
  // with no vertex output to link against at all
  // (`"fragment input location N has no matching vertex stage output"`,
  // `validateStageInterfaces`). Walk every remaining stage-IO global
  // decorated with an ordinary user `Location` (as opposed to a
  // `BuiltIn`, already exhaustively handled above) and add it too,
  // regardless of direction -- reusing the same `classifySPIRVElement`/
  // `InputGlobals`/`OutputGlobals` path the load/store walk's own
  // discoveries already flow through below, so a matrix/single-member-
  // struct-wrapped varying found only this way is still decomposed the
  // same way.
  //
  // Two things must gate this beyond a plain "not yet `Seen`" check, or
  // it mis-fires on shapes that look identical to a genuinely-never-
  // written global but are not:
  //
  // (Roadmap L271) First, only worth walking on a genuinely first pass
  // over `F`: once `dxil::setEntrySignature` has already attached a
  // signature (`Sig = dxil::getEntrySignature(F).value_or(...)` below
  // reuses it rather than starting fresh), a *second*
  // `canonicalizeSPIRVStage` call over the same, already-rewritten `F`
  // (`GraphicsPipeline.cpp`'s own comment on why
  // `feme::cpu::CompiledStage::create`'s later `CanonicalizeStagePass`
  // invocation is meant to be a no-op repeat) sees every already-
  // canonicalized store/load as gone (raised into a `feme.stage.*` call,
  // not a raw SPIR-V load/store this pass's own instruction walk
  // recognizes), while the underlying `GlobalVariable` declaration --
  // now referenced by nothing at all -- still survives in the module
  // with its original `!spirv.Decorations` metadata intact. Without this
  // guard, this loop would rediscover that now-orphaned declaration on
  // the second pass and append a brand new, spurious duplicate
  // `SignatureElement` for it, corrupting the entry's already-finalized
  // signature (confirmed via
  // `dEQP-VK.glsl.atomic_operations.add_signed_geometry`, which crashed
  // outright once this loop ran unconditionally).
  //
  // (Roadmap L271) Second, this fallback must never fire for either hull
  // canonicalization phase (`SPIRVCanonicalPhase::HullControlPoint`/
  // `HullPatchConstant`): `splitBarrierlessTessellationControlEntry`
  // clones a barrierless mixed-frequency hull entry into separate
  // control-point/patch-constant functions sharing the *same*
  // `GlobalVariable`s, each pruning the other phase's own stores
  // (`pruneStageIOStoresByFrequency`) -- and, by the time the second
  // phase's own `canonicalizeSPIRVStage` call runs, the first phase's
  // call has already rewritten (and erased) its own surviving stores to
  // any shared global, leaving a genuine per-control-point output the
  // *patch-constant* phase's own prune removed every store to with zero
  // uses anywhere in the module -- indistinguishable, from `use_empty()`
  // alone, from a truly-never-written global. It is not one: it belongs
  // solely to its control-point sibling's already-built signature.
  // Restricting to `SPIRVCanonicalPhase::Ordinary` (every stage but
  // hull's two split phases) sidesteps this entirely, since no other
  // stage's `canonicalizeSPIRVStage` call ever shares a `GlobalVariable`
  // with a sibling function the way hull's own two phases do (regression
  // covered by `HullStageDoesNotPeelPatchTessFactorOutputRowCount`).
  //
  // (Roadmap L484) A live `GV.use_empty()` check is *also* wrong whenever
  // this module holds more than one recognized-stage entry point at once
  // -- a single combined SPIR-V module naming every stage's entry `main`
  // (CTS's own `dEQP-VK.spirv_assembly.instruction.graphics.module.
  // same_module*`, `vktSpvAsmGraphicsShaderTestUtil.cpp`'s
  // `createCombinedModule`), not just hull's own two split phases above.
  // `CanonicalizeStagePass::run` canonicalizes every entry in one module
  // in turn (module iteration order, e.g. vertex before fragment); once
  // an earlier entry's own pass over `F` rewrites its loads/stores into
  // `feme.stage.*` calls, that earlier entry's own stage-IO globals
  // (e.g. a vertex entry's own `Location 0` input) go `use_empty()` too
  // -- live, not from this fallback's own *second-pass* guard above,
  // which only ever re-examines the *same* function `F`. Queried live,
  // that makes a later sibling entry (e.g. the fragment one) adopt the
  // earlier entry's now-orphaned globals as if they were its own
  // never-touched varyings, corrupting its signature with spurious
  // elements at a colliding `Location` the real fragment input/output
  // never declared (`GraphicsPipeline.cpp`'s `validateStageInterfaces`
  // then fails outright, "fragment input location N has no matching
  // vertex stage output", confirmed via `same_module`'s own direct
  // `FEME_DEBUG_DUMP_SIGNATURES=1` repro). `CanonicalizeStagePass::run`
  // instead snapshots every global's `use_empty()` once, before
  // canonicalizing *any* entry in the module, into
  // `OriginallyUnusedGlobals`; membership there (not a live re-query)
  // is what this fallback must test, since it reflects whether the
  // global was genuinely dead from the very start, not merely rendered
  // moot by an earlier sibling entry's own, unrelated rewrite.
  bool AlreadyCanonicalized = dxil::getEntrySignature(F).has_value();
  if (!AlreadyCanonicalized && Phase == SPIRVCanonicalPhase::Ordinary) {
    for (GlobalVariable &GV : F.getParent()->globals()) {
      if (Seen.contains(&GV) || !OriginallyUnusedGlobals.contains(&GV))
        continue;
      unsigned AddrSpace = 0;
      if (!isSPIRVStageIOGlobal(&GV, AddrSpace))
        continue;
      ParsedSPIRVDecorations D =
          parseSPIRVDecorations(GV.getMetadata("spirv.Decorations"));
      // (Roadmap L419(k)) A `BuiltIn`-decorated global this phase's own
      // body never loads or stores (`use_empty()` above) is ordinarily
      // excluded here -- unlike a plain `Location`-decorated varying,
      // nothing links a builtin output by position, so a genuinely
      // never-written one (no `OpStore`, no `initial_value`) needs no
      // signature element of its own at all (`Executor.cpp`'s own
      // `FSDepthOut`/`FSStencilRefOut`-null fallback -- the rasterizer's
      // interpolated depth / the pipeline's static stencil reference --
      // is exactly the correct behavior for it). A real `initial_value`
      // (`gl_FragDepth`/`gl_FragStencilRefARB` declared `= 0.2`/`= 1`
      // rather than conditionally stored at runtime, e.g. every CTS
      // `depth_stencil_write_conditions.*_initialize_*` case) changes
      // that: per the SPIR-V/Vulkan spec, that literal *is* the
      // variable's value from the start of the invocation, exactly as
      // if an implicit store had executed before the entry point's
      // first instruction, so this phase must still build a signature
      // element for it (StageIOGlobalVariablePattern.cpp now preserves
      // that literal as the new `llvm.mlir.global`'s own initializer,
      // but it still needs a real `SignatureElement`/`ElementID` for
      // `FSOutput` to allocate storage against and
      // `resolveSelectedStageIOLoad`'s own late-depth/stencil read to
      // find).
      bool HasRealInitializer =
          GV.hasInitializer() && !isa<UndefValue>(GV.getInitializer());
      if ((D.BuiltIn && !HasRealInitializer) || (!D.BuiltIn && !D.Location))
        continue;
      Seen.insert(&GV);
      SPIRVElementInfo Info =
          classifySPIRVElement(Stage, Phase, AddrSpace, D, &GV);
      (Info.IsOutput ? OutputGlobals : InputGlobals).push_back(&GV);
      // (Roadmap L419(k)) Registering a `SignatureElement`/`ElementID`
      // above is not, by itself, enough to make this global's literal
      // `initial_value` reach `Executor.cpp`'s `FSOutput` storage at
      // runtime: with zero real `OpStore`s to rewrite, the ordinary
      // store-rewriting walk further down this function (which converts
      // every genuine `StoreInst` it finds into a `feme.stage.output.
      // store` call) never visits this global at all. Synthesizing one
      // real `StoreInst` here -- at the very top of the entry block, so
      // it always executes before any discard/demote decision the real
      // body might make, matching the spec's own "value from the start
      // of the invocation" semantics for an `initial_value` -- lets that
      // same, already-correct walk pick it up and lower it exactly like
      // any other output write, rather than duplicating its full
      // struct/array/vector-decomposition logic here.
      if (HasRealInitializer) {
        IRBuilder<> EntryBuilder(
            &*F.getEntryBlock().getFirstInsertionPt());
        // (Roadmap L480) `GV`'s own declared value type may itself be a
        // single-member wrapper whose one real member is a genuine
        // multi-member nested struct (`getEffectiveStageIOValueType`'s own
        // comment) -- `%DataOutput = OpTypeStruct %Data` wrapping `%Data`'s
        // six real members, `variable_init.output.struct`'s own shape.
        // `resolveStageIOAccess`'s own access-side resolution peels through
        // exactly this wrapper (to agree with `addElements`' construction-
        // side decomposition of `%Data`'s six members into six separate
        // `SignatureElement`s), so the real `StoreInst` synthesized here
        // must store that same peeled-down constant, not the unpeeled outer
        // wrapper: storing the latter left `storeStageIOBlockValue`'s own
        // per-member `CreateExtractValue` loop walking six `ElementIDs`
        // against a `Val` whose LLVM type had only one real member,
        // indexing `ExtractValueInst` out of its one-member struct's own
        // bounds -- an invalid-index crash that (like a literal GEP) routes
        // through `llvm::checkGEPType`'s own assertion.
        Constant *Init = GV.getInitializer();
        Type *EffTy = getEffectiveStageIOValueType(&GV);
        while (Init->getType() != EffTy) {
          auto *InitST = dyn_cast<StructType>(Init->getType());
          if (!InitST || InitST->getNumElements() != 1)
            break;
          Init = Init->getAggregateElement(0u);
        }
        EntryBuilder.CreateStore(Init, &GV);
      }
    }
  }

  DenseMap<GlobalVariable *, SmallVector<uint32_t, 1>> ElementIDs;
  // (Roadmap L206) The subset of `ElementIDs`' own values whose global is
  // a genuinely signed 16-bit integer (`feme.spirv.Int16Signed` metadata,
  // attached by `feme::spirv::attachStageIOInt16Signedness`) -- consulted
  // only by the store-rewriting loop below, to widen such an element with
  // `sext` rather than every other narrow-scalar element's own `zext`;
  // see `storeStageIOValue`'s own comment for why only this one case
  // needs it.
  DenseSet<uint32_t> SignedInt16ElementIDs;
  // Hoisted out of the `if` below (rather than left a block-local, as
  // every other `Sig` in this file is) so the element-building loop
  // further down can append to it directly.
  EntrySignature Sig;
  if (!InputGlobals.empty() || !OutputGlobals.empty()) {
    Sig = dxil::getEntrySignature(F).value_or(EntrySignature{});
    uint32_t NextID = Sig.Elements.size();
    // Appends one `SignatureElement` for \p GV (or one of its struct
    // members, for a builtin interface block -- see the `addElements`
    // lambda below), sourced from \p D's decorations and \p ValueTy's own
    // scalar/vector/matrix/single-member-struct shape. (Roadmap H5f) \p
    // RowCountIsVertexArray records whether \p ValueTy's own outer array
    // dimension (folded into `RowCount` below by `getStageIORowShape`) is
    // actually a geometry entry's per-vertex array rather than a real
    // matrix's row dimension -- true only for a whole (non-block)
    // per-vertex-arrayed `Input` global (`isPerVertexArrayInputGlobal`),
    // never for a builtin interface block's own per-member element, whose
    // `ValueTy` has already had that same dimension peeled off by the
    // caller before it ever reaches here. (Roadmap H6j) A mesh entry's own
    // plain per-vertex/per-primitive `Output` global gets the same
    // peeled-`ValueTy`/default-`false` treatment as a builtin block's own
    // member (see `addElements`'s own comment on why, unlike `Input`, that
    // array dimension cannot just be folded into `RowCount` and flagged
    // here instead).
    auto addElement = [&](GlobalVariable *GV, unsigned AddrSpace,
                          const ParsedSPIRVDecorations &D, Type *ValueTy,
                          bool RowCountIsVertexArray = false,
                          uint32_t XfbBufferArrayStride = 0) {
      // (Roadmap L339) This is the *final* per-element classification --
      // unlike the coarse discovery-time call above (which only decides
      // the `InputGlobals`/`OutputGlobals` ordering bucket, and for a
      // block-typed global sees block-level decorations that can differ
      // from a member's own), this call's `Info.Direction` is what
      // actually lands in the built `SignatureElement`. It must see the
      // same `HasStoreInPhase` the discovery-time call above computed for
      // \p GV (not the default `false`), or every genuine per-vertex
      // output store the discovery loop correctly bucketed into
      // `OutputGlobals` would still be built as an `Input` element here,
      // silently discarding that bucketing decision.
      SPIRVElementInfo Info = classifySPIRVElement(
          Stage, Phase, AddrSpace, D, GV, StoredInPhase.contains(GV));
      SignatureElement Elt;
      Elt.ElementID = NextID;
      Elt.Direction = Info.Direction;
      Elt.Location = D.Location;
      Elt.Index = D.Index;
      if (D.BuiltIn)
        Elt.SystemValue = getSystemValueForBuiltIn(*D.BuiltIn);

      // (Roadmap H21a) `XfbBuffer`'s presence is what makes `XfbStride`
      // meaningful (see `verifySignature`'s own `checkXfbCapture`); a
      // captured variable's `XfbBuffer`/`XfbStride` are always decorated
      // together (the Vulkan spec requires it), so defaulting `XfbStride`
      // to 0 when `XfbBuffer` is absent matches every element that
      // captures nothing. (Roadmap L419(p)) `XfbOffset`, unlike
      // `XfbStride`, is *not* folded to a default when absent: glslang
      // emits `XfbBuffer`/`XfbStride` (establishing the buffer's layout)
      // on every scalar sharing a `Component`-packed `Location`, even one
      // with no explicit `xfb_offset` of its own -- that element is a
      // deliberate "hole", not captured at offset 0, so `D.XfbOffset`'s
      // own absence must propagate through rather than default to 0 (see
      // `SignatureElement::XfbOffset`'s own comment and
      // `captureTransformFeedback`'s matching skip).
      Elt.XfbBuffer = D.XfbBuffer;
      Elt.XfbOffset = D.XfbBuffer ? D.XfbOffset : std::nullopt;
      Elt.XfbStride = D.XfbStride.value_or(0);
      // (Roadmap H173) A geometry entry point's own `Stream` decoration
      // (absent -- and every non-geometry stage's own element -- means
      // stream 0, `SignatureElement::Stream`'s own documented default).
      Elt.Stream = D.Stream.value_or(0);

      StageIORowShape Shape = getStageIORowShape(ValueTy);
      std::tie(Elt.ComponentType, Elt.BitWidth) =
          getComponentType(Shape.Scalar);
      Elt.FirstComponent = D.Component.value_or(0);
      Elt.ComponentCount = Shape.ComponentCount;
      Elt.RowCount = Shape.RowCount;
      Elt.RowCountIsVertexArray = RowCountIsVertexArray;
      Elt.XfbBufferArrayStride = XfbBufferArrayStride;
      if (D.XfbBuffer) {
        Elt.XfbInstanceRows = D.XfbInstanceRows;
        Elt.XfbInstanceStride = D.XfbInstanceStride;
      }
      Elt.Interpolation = getInterpolationMode(D);
      Elt.Frequency = Info.Frequency;
      Elt.FromInputPatch = Info.FromInputPatch;
      Elt.CapturedSelfIndex =
          GV->getMetadata("feme.captured.self.index") != nullptr;

      // (Roadmap L206) See `SignedInt16ElementIDs`' own declaration
      // comment: `GV`'s presence of this metadata means it was originally
      // an `OpTypeInt 16 1`-typed (signed) leaf scalar/vector/array
      // element, not just a plain `i16` whose true signedness LLVM's own
      // type system cannot otherwise distinguish.
      if (GV->getMetadata("feme.spirv.Int16Signed"))
        SignedInt16ElementIDs.insert(NextID);

      Sig.Elements.push_back(Elt);
      ElementIDs[GV].push_back(NextID);
      ++NextID;
    };
    auto addElements = [&](ArrayRef<GlobalVariable *> Globals) {
      for (GlobalVariable *GV : Globals) {
        unsigned AddrSpace = 0;
        [[maybe_unused]] bool IsStageIO = isSPIRVStageIOGlobal(GV, AddrSpace);
        assert(IsStageIO &&
               "expected previously-collected SPIR-V stage-IO global");
        // (Roadmap H2d) A builtin interface block (e.g. `gl_PerVertex`)
        // carries no whole-variable decoration of its own -- SPIR-V
        // decorates each of its struct members individually -- so it
        // decomposes into one `SignatureElement` per member instead of
        // the single one every other stage-IO global gets. (Roadmap
        // H5b/H6b) A geometry entry's own per-vertex block
        // (`gl_in[]`-shaped) or a mesh entry's own per-vertex/
        // per-primitive block (`gl_MeshVerticesEXT[]`/
        // `gl_MeshPrimitivesEXT[]`-shaped) is this same shape one array
        // dimension further out -- the block type itself, not the array
        // wrapping `VerticesPerPrimitive`/`OutputVertices`/
        // `OutputPrimitivesEXT`-many of it, is what carries one
        // `ElementID` per member; the array dimension is the
        // dynamically-indexed `Vertex` operand instead
        // (`getDynamicVertexIndexedAccess`'s own peeling on the access
        // side), never folded into any member's own `RowCount`.
        const MDNode *MemberMD =
            GV->getMetadata("feme.spirv.MemberDecorations");
        Type *PeekedBlockTy = MemberMD ? GV->getValueType() : nullptr;
        // (Roadmap H117/H118) `BlockArrayCount`, when non-zero, records
        // this outer array's own element count -- glslang's "array of
        // block instances" syntax for a genuinely multi-member block
        // (e.g. `patch out TheBlock {...} tcBlock[2];`, or a plain
        // XFB-captured `out BlockB {...} blockB[3];`, as opposed to a
        // lone, non-arrayed instance) -- so each member's own storage
        // below can be widened to hold every instance's own copy,
        // back-to-back, the same way `addStageIOStructMembers`'s own
        // `ArrayType` branch already widens a *member*'s array-of-struct
        // storage one level further in. Every block-array instance
        // shares the same base `Location`(s) (SPIR-V attaches only one
        // `Location` decoration to the whole variable regardless of this
        // array dimension, exactly like a lone instance would), so
        // `NextMemberLocation`'s own per-member bookkeeping below is
        // deliberately left unmultiplied.
        //
        // A genuine per-vertex/per-primitive dynamically-indexed I/O
        // array (address space 7's `gl_in[]`-shaped `Input` -- never
        // ambiguous with a static "array of block instances", since
        // transform feedback only ever captures an `Output` variable --
        // `isPerVertexArrayMeshOutputGlobal`'s own
        // `gl_MeshVerticesEXT[]`/`gl_MeshPrimitivesEXT[]`-shaped `Output`,
        // or -- this milestone's own gap -- a Hull control-point stage's
        // own per-invocation `Output` block, e.g. `per_vertex_block`,
        // indexed by `gl_InvocationID`) wraps the *same* genuine
        // multi-member struct shape in an outer array too, but that
        // array is the dynamically-indexed `Vertex` operand the big
        // comment above already describes -- never a `BlockArrayCount`
        // to fold into `RowCount`. Folding it here regardless (this
        // check's own original gap) wrongly multiplied every member's
        // storage by the per-vertex array's own size, desynchronizing
        // this stage's own element/row count from the consuming stage's
        // (which never folds a per-vertex array this way at all), and
        // surfaced downstream as `vkQueueSubmit`'s own "producer/consumer
        // element disagree on component/row count" rejection.
        //
        // A Hull `Output` block array is otherwise indistinguishable
        // from this same genuinely dynamic shape by address space and
        // stage alone (both are address space 8, and a genuine
        // `patch`-qualified block-array can occur in a Hull entry too),
        // so it's disambiguated the same way `isDynamicIndexedArrayGlobal`
        // already does: only a genuinely `patch`-qualified block's own
        // members ever carry a `Patch` decoration (GLSL's `patch`
        // qualifier applies to a whole block, so every member carries an
        // identical one) -- a Hull `Output` array without one is the
        // dynamically-indexed per-invocation shape instead.
        //
        // The outer `ArrayType` layer is still peeled off `PeekedBlockTy`
        // in *every* case below, though -- only whether `BlockArrayCount`
        // itself gets set (widening each member's own storage) differs.
        // `TakeBlockPath`'s own per-member decomposition (multiple
        // `ElementID`s, one per real struct member) is needed regardless
        // of whether the array folds into `RowCount` or is left to the
        // dynamically-indexed `Vertex` operand instead: leaving
        // `PeekedBlockTy` as the *array* type (this fix's own original
        // mistake, skipping `TakeBlockPath` entirely for the dynamic
        // case) fell through to the plain (non-block) path instead, which
        // has no notion of a genuine multi-member nested struct and
        // silently collapsed every member onto one shared, wrongly-typed
        // shadow value -- the `isAllocaPromotable`/`PromoteMemToReg`
        // assertion crash `dEQP-VK.tessellation.user_defined_io.
        // per_vertex_block` hit.
        uint32_t BlockArrayCount = 0;
        // (Roadmap L366) Set when this block array turns out to be the
        // genuine, non-`Patch`, *multi*-member XFB "array of block
        // instances" case (see the long comment below) -- as opposed to
        // the `Patch`/ordinary-struct-array cases, which pack every
        // instance's rows back-to-back into one buffer, this shape
        // instead needs each instance routed to its own `XfbBuffer + k`,
        // exactly like the single-member `XfbBufferArrayStride`
        // mechanism below already does. `AddBlockElement`'s own closure
        // reads this to decide whether to pass a nonzero
        // `XfbBufferArrayStride` down to `addElement` for each member.
        bool XfbBlockArrayOfInstances = false;
        if (PeekedBlockTy) {
          if (auto *ArrTy = dyn_cast<ArrayType>(PeekedBlockTy)) {
            bool ArrayMembersArePatch = false;
            DenseMap<unsigned, ParsedSPIRVDecorations> ProbeMemberDecorations;
            if (MemberMD) {
              ProbeMemberDecorations = parseSPIRVMemberDecorations(MemberMD);
              ArrayMembersArePatch = !ProbeMemberDecorations.empty() &&
                                     ProbeMemberDecorations.begin()->second.Patch;
            }
            // (Roadmap H117/H118) Only a genuinely `patch`-qualified
            // multi-member block array (H117's own `per_patch_block_
            // array`, and its Domain-side mirror reading a Hull
            // patch-constant function's own matching `Output`) folds
            // this outer array dimension into `BlockArrayCount`
            // (widening each member's own storage to hold every
            // instance's own copy back-to-back) here. Every other
            // multi-member block array -- a genuine per-vertex/
            // per-primitive dynamically-indexed array (`gl_in[]`-shaped
            // `Input`, a Mesh entry's own per-vertex/per-primitive
            // `Output`, or this milestone's own Hull per-invocation
            // `Output`, e.g. `per_vertex_block`) *and* a genuine,
            // non-`Patch` XFB "array of block instances" (glslang's
            // `layout(xfb_buffer=0, ...) out Block {...} block[3];` for
            // a *multi*-member `Block`, as opposed to the single-member
            // sub-case `XfbBufferArrayStride` already models below) --
            // leaves `BlockArrayCount` at 0 (no fold) here, exactly
            // matching this array dimension's own pre-H117/H118
            // handling (this whole `BlockArrayCount`/`AddBlockElement`
            // mechanism is new to this milestone; only the `Patch` case
            // ever needed it). Folding it for the latter, non-`Patch`
            // multi-member XFB case too (this fix's own first attempt)
            // wrongly conflated `BlockArrayCount`'s "pack every instance's
            // rows back-to-back" semantics with a *separate*, pre-
            // existing, single-member-only mechanism
            // (`XfbBufferArrayStride`, below) that instead routes each
            // instance to its own `XfbBuffer + k` -- the two disagreed on
            // this element's own storage size, silently corrupting
            // `StageStorage`'s heap allocation (`dEQP-VK.
            // transform_feedback.fuzz.random_geometry.all_instance_
            // array.12`'s own "corrupted size vs. prev_size while
            // consolidating" crash, newly exposed by this fix touching
            // this shape for the first time). A genuine multi-member
            // XFB "array of block instances" is therefore left with the
            // same (pre-existing, imperfect) handling it had before this
            // milestone -- fixing it a proper `XfbBufferArrayStride`-like
            // mechanism for the multi-member case is out of scope here.
            //
            // (Roadmap L366) ...was out of scope for H117/H118; picked up
            // here. The regression the comment above describes came from
            // conflating the *single*-member sub-case's own
            // `XfbBufferArrayStride` mechanism (below, keyed off
            // `PeekedMemberDecorations.size() == 1`) with this
            // `BlockArrayCount` fold -- applying both at once to the same
            // single-member shape double-widened it. The fix is not to
            // leave the genuine multi-member case unfolded forever, but
            // to tell the two shapes apart *before* folding, using the
            // same `ProbeMemberDecorations.size()` proxy `TakeBlockPath`'s
            // own dispatch (below) already relies on for exactly this
            // real-member-count distinction: a multi-member block
            // (`size() > 1`) can safely fold here (`XfbBlockArrayOfInstances`),
            // since the single-member mechanism's own `size() == 1` guard
            // means it can never fire for this shape anyway. Folding here
            // widens each member's own storage via `AddBlockElement`
            // exactly like the `Patch`/ordinary-array cases already do;
            // `XfbBlockArrayOfInstances` additionally tells
            // `AddBlockElement` to pass a nonzero `XfbBufferArrayStride`
            // (that member's own per-instance row count) down to
            // `addElement`, so `Executor.cpp`'s existing, already-general
            // `XfbBufferArrayStride != 0` capture logic (written for the
            // single-member case, but shaped generically per `Signature.h`'s
            // own comment) routes each instance to its own `XfbBuffer + k`
            // for a multi-member block the same way it already does for a
            // single-member one. Fixes `dEQP-VK.transform_feedback.fuzz.
            // random_geometry.nested_structs_instance_arrays.{2,31}`.
            //
            // (Roadmap L94(j)) A fourth shape needs the same fold, not
            // covered by any of the three above: an *ordinary*, entirely
            // undecorated-beyond-`Location` genuine multi-member struct
            // array declared directly as a whole stage-IO variable's own
            // type -- no `Block`/`Patch` (not a block at all -- glslang
            // emits this for a plain `layout(location=0) in/out struct {
            // float dummy; vec4 v; } testStructArray[3];`, `dEQP-VK.
            // pipeline.pipeline_library.interface_matching.vector_length.
            // *member_of_array_of_structures.*`'s own non-`_in_block`
            // shape's Fragment/Vertex-side declaration), no `XfbBuffer`,
            // and not a per-vertex/per-primitive dynamically-indexed
            // array either. Every stage-IO global lives in address space
            // 7 (`Input`) or 8 (`Output`) regardless of stage
            // (`isSPIRVStageIOGlobal`'s own contract), so telling this
            // ordinary shape apart from a genuine per-vertex/per-
            // invocation block needs two complementary checks, not one:
            // `isPerVertexArrayInputGlobal`'s/`isPerVertexArrayMeshOutputGlobal`'s/
            // this same `PerInvocationOutputArray` condition (below)'s
            // own `Stage`-based recognition of every *real* per-vertex/
            // per-invocation shape this compiler emits (Hull/Domain/
            // Geometry `Input`, Hull/Mesh `Output`) -- covering even a
            // compile-time-*constant* vertex index into one of those
            // (`FoldsConstantVertexIndexIntoInterfaceBlockArrayMemberVertexOperand`'s
            // own `gl_in[2]`-shaped access, a real, valid GLSL pattern
            // that must still resolve through the `Vertex` operand,
            // never folded into `Row`) -- *and* a scan of `GV`'s own
            // actual accesses for a non-constant outer array index, to
            // also catch a unit test that tags a synthetic per-vertex-
            // shaped global with an unrelated `Stage` purely to exercise
            // this resolution logic in isolation
            // (`ThreadsDynamicVertexIndexIntoInterfaceBlockArrayMemberLoad`'s
            // own `"vertex"`-tagged `gl_in[]`-shaped global). Before this
            // fix, this ordinary shape's outer array dimension was
            // silently dropped entirely (`BlockArrayCount` left at 0,
            // `AddBlockElement` leaving each leaf's own type unwrapped),
            // undersizing every leaf's own `RowCount` to 1 instead of the
            // real array extent -- surfaced as `ValidateStage.cpp`'s own
            // "row N is out of range for element M" once a later
            // store/load actually indexed a non-zero array element.
            unsigned ProbeAddrSpace = AddrSpace;
            ParsedSPIRVDecorations ProbeD =
                parseSPIRVDecorations(GV->getMetadata("spirv.Decorations"));
            bool IsPerVertexDynamicShape =
                isPerVertexArrayInputGlobal(GV, ProbeAddrSpace, Stage) ||
                isPerVertexArrayMeshOutputGlobal(GV, ProbeAddrSpace, Stage) ||
                (Stage == ShaderStage::Hull && AddrSpace == 8 && !ProbeD.Patch);
            bool HasDynamicOuterIndex = false;
            for (const User *U : GV->users()) {
              const auto *GEP = dyn_cast<GetElementPtrInst>(U);
              if (!GEP || GEP->getNumIndices() < 2)
                continue;
              if (!isa<ConstantInt>(GEP->getOperand(2))) {
                HasDynamicOuterIndex = true;
                break;
              }
            }
            bool FoldOrdinaryArray = !ArrayMembersArePatch &&
                                     !IsPerVertexDynamicShape &&
                                     !HasDynamicOuterIndex && !ProbeD.XfbBuffer;
            // (Roadmap L366) The genuine multi-member XFB array-of-
            // instances case: `isMultiMemberXfbBlockArrayGlobal` is the
            // single shared recognizer also used by `resolveStageIOAccess`
            // below (via `AllowBlockArrayInstanceFold`) -- the two *must*
            // agree on exactly this shape, or `resolveOffsetWithinElement`'s
            // own byte-offset math silently disagrees with whatever
            // storage `addElement` actually allocated, corrupting
            // `StageStorage` the same way roadmap H117/H118's own comment
            // already documents for the `Patch` case.
            XfbBlockArrayOfInstances =
                isMultiMemberXfbBlockArrayGlobal(GV, Stage);
            PeekedBlockTy = ArrTy->getElementType();
            if (ArrayMembersArePatch || FoldOrdinaryArray ||
                XfbBlockArrayOfInstances)
              BlockArrayCount = static_cast<uint32_t>(ArrTy->getNumElements());
          }
        }
        auto *PeekedST =
            PeekedBlockTy ? dyn_cast<StructType>(PeekedBlockTy) : nullptr;
        DenseMap<unsigned, ParsedSPIRVDecorations> PeekedMemberDecorations;
        if (PeekedST)
          PeekedMemberDecorations = parseSPIRVMemberDecorations(MemberMD);
        // (Roadmap H101b) A *single*-member struct whose one member has no
        // `BuiltIn` of its own -- whether or not the struct is wrapped in
        // an outer array dimension -- is left to the plain (non-block)
        // path below exactly as before this milestone's own
        // `buildMemberDecorationsAttr` change (which now attaches
        // `feme.spirv.MemberDecorations` unconditionally whenever a
        // struct has any `Offset`, single-member or not). There's nothing
        // to disambiguate between multiple members when there's only one,
        // and taking this branch for one would wrongly treat a genuine
        // *array-of-block-instances* shape (e.g. `layout(...) out BlockB {
        // uvec4 a; } blockB[3];`, GLSL's own syntax for 3 independently-
        // captured XFB streams sharing one interface-block type) as if the
        // array dimension were the same `gl_in[]`/`gl_MeshVerticesEXT[]`-
        // style per-vertex dimension H5b/H6b peel off above -- silently
        // discarding it instead, producing a single, wrongly-shaped 1-row
        // element and (observed via this milestone's own regression sweep)
        // heap corruption downstream in `Executor.cpp`'s XFB capture. This
        // shape isn't otherwise modeled by this milestone; leaving it on
        // the plain path preserves this fix's own pre-existing (if
        // imperfect) behavior for it rather than introducing a new crash.
        // A single-member struct whose one member *is* `BuiltIn`-decorated
        // (e.g. a `gl_PerVertex`-shaped block carrying only `gl_Position`,
        // as
        // `FoldsConstantVertexIndexIntoSingleMemberInterfaceBlockOutputStore`
        // exercises) still needs this branch -- only it maps `SystemValue`
        // from a member's own `BuiltIn`, never the plain path -- so the
        // single-member exclusion above only applies when there's no
        // `BuiltIn` to preserve.
        //
        // (Roadmap H101k) `PeekedST->getNumElements()` counts the
        // *LLVM*-level struct's own fields, which is not always the same
        // as the real, SPIR-V-declared member count: a single real
        // member whose own `Offset` isn't a multiple of its natural ABI
        // alignment (e.g. a `mat3x4` member declared at `xfb_offset =
        // 44`, requiring the H101i/H101j "tight vector" column
        // substitution) gets an LLVM-level leading `[N x i8]` padding
        // field synthesized ahead of it by
        // `convertOffsetStructTypeIgnoringDecorations` purely to
        // reproduce that offset in a real, naturally-laid-out LLVM
        // struct -- a compiler artifact, not a second declared GLSL
        // member. Counting *that* padded field count here wrongly took
        // this branch for a genuinely single-member, array-of-block-
        // instances-shaped block (e.g. `layout(...) out BlockC { mat3x4
        // d; } blockC[2];`), whose real member count is 1: the per-
        // member loop below then walked LLVM field index 0 (the padding)
        // and 1 (the real member) against `MemberDecorations`, itself
        // keyed by the *real* SPIR-V member index (always 0 for a
        // single-member struct) -- so the padding field spuriously
        // picked up the real member's own decorations at index 0 while
        // the real member's own lookup at index 1 found nothing, and
        // neither dead-ends into a store rewrite `resolveStageIOAccess`
        // can recognize, leaving every store to the global unrewritten
        // and the global itself live (and undefined) at JIT-link time --
        // the `Symbols not found: [ spirv_var_N ]` crash `dEQP-VK.
        // transform_feedback.fuzz.random_geometry.all_instance_array.11`
        // exposed. `PeekedMemberDecorations`'s own entry count is the
        // right proxy instead: it's keyed by real SPIR-V member index,
        // and (per H101b's own `buildMemberDecorationsAttr` fix) every
        // real member of an explicitly-offset (`Block`-decorated) struct
        // gets at least its own `Offset` entry, so its size always
        // matches the true declared member count regardless of any
        // LLVM-level padding fields the real members' own types needed.
        bool TakeBlockPath =
            MemberMD && PeekedST &&
            (PeekedMemberDecorations.size() > 1 ||
             PeekedMemberDecorations.lookup(0).BuiltIn.has_value());
        if (TakeBlockPath) {
          StructType *ST = PeekedST;
          DenseMap<unsigned, ParsedSPIRVDecorations> MemberDecorations =
              std::move(PeekedMemberDecorations);
          // (Roadmap H101b) A builtin interface block (e.g.
          // `gl_PerVertex`) carries no whole-variable `Location`/
          // `XfbBuffer`/`XfbOffset`/`XfbStride` of its own -- SPIR-V
          // matches those members by `BuiltIn` instead -- but a plain
          // user-defined XFB-captured block (e.g. `layout(location = 0,
          // xfb_buffer = 0, xfb_offset = 0) out BlockB { vec2 a; ivec2
          // b[3]; } blockB;`) decorates *only* the block variable itself
          // with `Location`/`XfbBuffer`/`XfbOffset`/`XfbStride`; its
          // members carry nothing but their own `Offset` (byte position
          // within the block, reused by `parseSPIRVDecorations` as
          // `XfbOffset` since SPIR-V shares decoration code 35 between
          // the two uses) and are never individually `Location`-
          // decorated at all. Every such member's real `Location` is the
          // block's own base `Location` plus however many locations the
          // *preceding* members already consumed (`getStageIORowShape`'s
          // own `RowCount`, one location per row, mirroring GLSL's own
          // sequential interface-location assignment for block members),
          // and its real `XfbOffset` is the block's own base `XfbOffset`
          // plus its own relative `Offset` -- both computed below only as
          // a fallback when the member has no explicit decoration of its
          // own, so a real per-member-decorated block (e.g. a mesh
          // entry's `PerVertexEXT`/`PerPrimitiveEXT` output block, which
          // SPIR-V does decorate per member with `Location`) is
          // unaffected. A genuinely `BuiltIn`-decorated member (e.g.
          // `gl_PerVertex`'s own `gl_Position`/`gl_PointSize`/...) is
          // matched downstream by `SystemValue`, never `Location`, so a
          // fabricated `Location` for it could collide with a real,
          // separately-declared user-defined variable's own `Location`
          // 0 -- that half of the synthesis below stays gated on
          // `!MemberD.BuiltIn`. (Roadmap L372) It *can*, however, still
          // carry a real `XfbBuffer`/`XfbOffset`/`XfbStride` of its own
          // in practice (`gl_PointSize` XFB-captured via a whole-variable
          // `xfb_buffer`/`xfb_stride` plus its own member `Offset`, e.g.
          // `dEQP-VK.transform_feedback.*.xfb_pointsize_*`) -- that half
          // of the synthesis is *not* gated on `BuiltIn`-ness below, fixing
          // an earlier version of this milestone that incorrectly skipped
          // it for every `BuiltIn` member unconditionally, leaving a real
          // captured builtin silently uncaptured.
          ParsedSPIRVDecorations WholeVarD =
              parseSPIRVDecorations(GV->getMetadata("spirv.Decorations"));
          uint32_t NextMemberLocation = WholeVarD.Location.value_or(0);
          // (Roadmap H101m, generalized by L105) `layOutStructIfOffsetsMatch`
          // (SPIRVToLLVMPatterns.cpp) synthesizes a `[N x i8]` pad
          // wherever a natural-alignment gap needs materializing between
          // (or before) a non-`Offset`-decorated stage-IO struct's own
          // real, SPIR-V-declared members -- not only a *leading* one
          // (a struct's first declared member having a nonzero offset),
          // as originally assumed here: a plain multi-member I/O block
          // with no per-member `Offset`/`xfb_offset` at all (e.g. `out
          // block { vec2 dummy; layout(location=1) vec4 v; } blk;`) can
          // just as well need an *interior* pad (8 bytes between `dummy`
          // and `v`, so `v` lands on its own 16-byte natural alignment),
          // which the original `HasLeadingPad`/`I + 1 : I` positional
          // mapping had no way to express -- silently reading every
          // member from and after the gap off by one physical field,
          // corrupting `ElementIDs[GV]`'s own construction order (the
          // `ArrayRef::slice` assertion crash and "component ... out of
          // range" validation errors this milestone fixes, roadmap L105).
          // `NonPadPhysicalIndices` lists every one of \p ST's own
          // physical fields that is *not* a synthetic pad, in ascending
          // order -- declared member `I`'s real physical field is simply
          // `NonPadPhysicalIndices[I]`, generalizing the old leading-only
          // special case to any number of pads at any position.
          SmallVector<unsigned, 8> NonPadPhysicalIndices;
          for (unsigned K = 0, KE = ST->getNumElements(); K != KE; ++K)
            if (!isStageIOPadField(ST->getElementType(K)))
              NonPadPhysicalIndices.push_back(K);
          // (Roadmap H101p) `layOutStructIfOffsetsMatch`
          // (SPIRVToLLVMPatterns.cpp) now lays a struct's members out in
          // *physical* (ascending byte-offset) order, which need not
          // match their own *declared* SPIR-V member order once a block's
          // members are declared out of ascending-offset order (GLSL's
          // own `all_unordered_and_instance_array` fuzz-test family
          // deliberately emits exactly this shape). `MemberDecorations`
          // is keyed by declared member index, and its own `XfbOffset`
          // (parsed from that member's `Offset` decoration) directly
          // gives its true declared byte offset, so
          // `DL.getStructLayout(ST)->getElementContainingOffset` finds
          // its real physical LLVM field without needing to replicate
          // MLIR's own permutation logic at all -- this sidesteps
          // declared-order assumptions entirely, unlike the (still
          // correct, for the no-reordering case) `NonPadPhysicalIndices[I]`
          // positional fallback below, which this generalizes rather
          // than replaces (kept for `BuiltIn` members, which carry no
          // `Offset` decoration in practice, so have no offset to look
          // up).
          //
          // `addElement`'s own call order populates `ElementIDs[GV]`
          // (read back by `resolveOffsetWithinElement`'s own positional
          // `IDs.slice(Member, 1)`), so this loop is split into two
          // passes: pass 1 (declared order) computes each member's
          // decorations/type/physical-index -- required, since GLSL's
          // sequential `Location` assignment for undecorated block
          // members counts *preceding declared* members' rows, not
          // preceding *physical* ones -- and pass 2 (sorted by physical
          // index) actually calls `addElement`, so `ElementIDs[GV]` ends
          // up indexed by physical struct-field position, matching what
          // `resolveOffsetWithinElement`'s own positional slice assumes.
          // This reordering is a no-op (byte-for-byte identical call
          // order) for every already-ascending-offset-declared shape.
          struct PendingMember {
            ParsedSPIRVDecorations D;
            Type *Ty;
            unsigned PhysicalIndex;
          };
          const DataLayout &DL = GV->getDataLayout();
          SmallVector<PendingMember, 8> Pending;
          Pending.reserve(MemberDecorations.size());
          for (unsigned I = 0, E = MemberDecorations.size(); I != E; ++I) {
            ParsedSPIRVDecorations MemberD = MemberDecorations.lookup(I);
            unsigned PhysicalIndex = I < NonPadPhysicalIndices.size()
                                        ? NonPadPhysicalIndices[I]
                                        : I;
            // (Roadmap L372) A `BuiltIn` member can carry a real `Offset`
            // decoration too, same as any other member, whenever its
            // enclosing block is genuinely XFB-captured and its members
            // are declared out of ascending-physical-offset order (e.g.
            // `xfb_clipdistance_*`'s own shape: `gl_PointSize` declared
            // first at `Offset=28` but physically laid out *after* the
            // 7-row `gl_ClipDistance` array declared second at
            // `Offset=0`) -- no longer excluded from this remap, which
            // used to leave such a member's `PhysicalIndex` at its
            // (wrong) declared-order default, silently swapping which
            // physical field each of a `BuiltIn`/non-`BuiltIn` pair's own
            // `SignatureElement` resolved to.
            if (MemberD.XfbOffset)
              PhysicalIndex =
                  DL.getStructLayout(ST)->getElementContainingOffset(
                      *MemberD.XfbOffset);
            Type *MemberTy = ST->getElementType(PhysicalIndex);
            // (Roadmap H101t) A genuine multi-member nested struct (see
            // `isGenuineMultiMemberNestedStruct`) expands to more than
            // one `Location`-consuming `SignatureElement` below --
            // `getStageIOFlattenedRowCount` sums each of its own real
            // members' own row counts instead of `getStageIORowShape`'s
            // single-element answer of 1, so a later block member's own
            // `Location` still starts where this member's own leaves
            // actually end.
            uint32_t RowCount = getStageIOFlattenedRowCount(MemberTy);
            if (!MemberD.BuiltIn) {
              if (!MemberD.Location)
                MemberD.Location = NextMemberLocation;
            }
            // (Roadmap L372) Unlike `Location` just above -- which must
            // stay unsynthesized for a `BuiltIn` member to avoid
            // colliding with a real user-defined variable's own
            // `Location` 0 -- a `BuiltIn` member can genuinely be
            // transform-feedback-captured too: `gl_PerVertex { float
            // gl_PointSize; }` decorated `layout(xfb_buffer=N,
            // xfb_offset=0)` (`dEQP-VK.transform_feedback.*.
            // xfb_pointsize_*`, `simple`/`simple_fast_gpl`/
            // `simple_optimized_gpl` groups) is exactly this shape, and
            // the Vulkan spec places no restriction against XFB-capturing
            // a `BuiltIn` output. Thread `XfbBuffer`/`XfbOffset`/
            // `XfbStride` down to *every* member regardless of
            // `BuiltIn`-ness -- required for this real captured-builtin
            // case, where previously every one of `Elt.XfbBuffer`/
            // `XfbOffset`/`XfbStride` was silently left unset despite the
            // SPIR-V genuinely declaring all three, so the executor's XFB
            // capture loop (keyed on `XfbBuffer.has_value()`) skipped this
            // element outright and the capture buffer kept its original,
            // uninitialized contents. (Roadmap L419(b) tightens this:
            // see the next comment below for why this inheritance must
            // additionally be gated on the member's *own* `Offset`
            // decoration already being present, not merely on the whole
            // variable's `XfbBuffer`/`XfbStride`.)
            // (Roadmap L419(b)) Only a member that is *itself* explicitly
            // `Offset`-decorated is actually XFB-captured: glslang also
            // unconditionally stamps the whole `gl_PerVertex` variable
            // with `XfbBuffer`/`XfbStride` (but no per-member `Offset`
            // at all) whenever *any* output in the entry point is
            // XFB-captured, even when gl_PerVertex's own members
            // (`gl_Position`/`gl_PointSize`/`gl_ClipDistance`/
            // `gl_CullDistance`) are never written and never meant to be
            // captured (`dEQP-VK.transform_feedback.simple.basic_*`'s
            // own vertex-shader-only shape, reduced from the 188-case
            // `L419(b)` cluster: every one of its captured buffers was
            // silently zeroed by this fallback incorrectly treating all
            // four uncaptured builtin members as captured-at-offset-0,
            // each writing 0 straight over the one real `idx_out`
            // element's own correctly-captured value). Only inherit
            // `WholeVarD`'s `XfbBuffer`/`XfbStride` -- and only then
            // resolve `MemberD.XfbOffset`'s optional into its final
            // `uint32_t` -- once `MemberD.XfbOffset` is already known to
            // be present (a genuine per-member `Offset`, as
            // `xfb_pointsize_*`/`xfb_clipdistance_*` always carry).
            if (MemberD.XfbOffset) {
              if (!MemberD.XfbBuffer)
                MemberD.XfbBuffer = WholeVarD.XfbBuffer;
              MemberD.XfbOffset =
                  WholeVarD.XfbOffset.value_or(0) + *MemberD.XfbOffset;
              if (!MemberD.XfbStride)
                MemberD.XfbStride = WholeVarD.XfbStride;
            }
            // (Roadmap L419(r)) `Stream` (`VK_EXT_transform_feedback`'s
            // `geometryStreams` feature) is, like `XfbBuffer`/`XfbStride`
            // just above, a whole-*variable* decoration in SPIR-V: a
            // geometry shader's `layout(stream = s) out gl_PerVertex
            // {...};` block only ever carries `OpDecorate
            // %gl_PerVertex_var Stream s` once, on the block instance
            // itself, never repeated per member -- so `MemberD.Stream`
            // (parsed from *this* member's own decoration list) is
            // always absent for every `gl_PerVertex` member in a
            // multi-stream geometry shader, unlike a plain top-level
            // output variable (e.g. `layout(location=0) out vec4
            // color;`), which the same `layout(stream=s) out;` default
            // qualifier decorates directly and so reaches `addElement`
            // with its own correct `D.Stream` already set. Without this
            // inheritance, every `BuiltIn` block member (`gl_Position`,
            // `gl_PointSize`, ...) silently defaulted to stream 0
            // (`addElement`'s own `D.Stream.value_or(0)`) regardless of
            // the block's real declared stream, so `Executor.cpp`'s
            // per-stream `GSOutputElementsByStream` split
            // `gl_Position` into stream 0's bucket while the
            // rasterization-selected non-zero stream's own flattened
            // output silently carried no position data at all --
            // `dEQP-VK.transform_feedback.simple.streams_*`'s "max
            // difference = (255, 0, 255, 0)" whole-image mismatch (a
            // degenerate/garbage position, not a subtle rounding error).
            if (!MemberD.Stream)
              MemberD.Stream = WholeVarD.Stream;
            Pending.push_back({MemberD, MemberTy, PhysicalIndex});
            NextMemberLocation += RowCount;
          }
          llvm::stable_sort(Pending, [](const PendingMember &A,
                                        const PendingMember &B) {
            return A.PhysicalIndex < B.PhysicalIndex;
          });
          for (const PendingMember &PM : Pending) {
            // (Roadmap H101t) A genuine multi-member nested struct
            // member (e.g. `all_unordered_and_instance_array.2`'s own
            // `!spirv.struct<(mat3x3, vector<4xsi32>)>`) cannot become
            // one `SignatureElement` -- its own real members can have
            // distinct scalar types `SignatureElement`'s single
            // `ComponentType`/`BitWidth` pair has no room for -- so
            // expand it into one `addElement` call per leaf field
            // instead, mirroring this same loop's own top-level
            // per-member decomposition one level deeper.
            // (Roadmap H117/H118) When the whole block itself is
            // further wrapped in an outer array (`BlockArrayCount > 1`,
            // e.g. `patch out TheBlock {...} tcBlock[2];`), each leaf's
            // own type is re-wrapped in that same outer array dimension
            // before reaching `addElement`, so its own
            // `getStageIORowShape` call folds this array level into the
            // leaf's `RowCount` -- widening its storage to hold every
            // block-array instance's own copy back-to-back -- exactly
            // mirroring `addStageIOStructMembers`'s own `ArrayType`
            // branch one level further in (for a *member's* own array-
            // of-struct field, e.g. `S blockSa[2]`).
            // (Roadmap L371) L366's own claim just above (superseded by
            // this fix) that this genuine multi-member XFB "array of
            // block instances" case must *not* also set
            // `XfbBufferArrayStride` was wrong: dEQP binds this shape's
            // `N` array instances the exact same way it binds the
            // single-member sub-case's own `N` instances -- as `N`
            // *separate* transform-feedback buffer bindings, each one
            // `XfbStride`-many bytes further into the same underlying
            // buffer object (confirmed by direct comparison against
            // `dEQP-VK.transform_feedback.fuzz.instance_array_basic_
            // type.mat4.vertex`'s own passing single-member `block[3]`
            // shape, which binds identically and is captured correctly
            // today) -- never "every instance packed back-to-back within
            // one shared record" as this comment previously assumed.
            // Leaving `XfbBufferArrayStride` at 0 here left every
            // instance past the first silently uncaptured (`Executor.cpp`'s
            // no-stride path only ever advances within `BaseBufIdx`'s own
            // single buffer, never reaching `BaseBufIdx + Instance`) --
            // the `nested_structs_instance_arrays.{2,31}` "received 0"
            // failure this fixes.
            //
            // L366's own regression came from a *different* mistake than
            // "setting a nonzero stride at all": an earlier attempt
            // passed `BlockArrayCount` itself (the instance *count*, e.g.
            // 2) as the stride, rather than this leaf's own *per-instance
            // row count* (e.g. 1 for a scalar/vector leaf, 2 for a
            // `mat2x2`, 3 for a `mat3x3`) -- exactly the distinction the
            // single-member mechanism's own `XfbBufferArrayStride`
            // computation (`getStageIORowShape(RealMemberTy).RowCount`,
            // above) already gets right. `Executor.cpp`'s capture loop
            // recovers `(Instance, InnerRow) = (Row / Stride, Row %
            // Stride)`; using the instance count as `Stride` instead of
            // the per-instance row count scrambles that split for any
            // leaf whose own row count differs from the instance count
            // (every leaf here but a lucky coincidence), routing rows to
            // out-of-range buffer indices -- the prior session's "double
            // free or corruption" crash. `getStageIORowShape(EltTy)
            // .RowCount` below (computed on the *un*-widened per-instance
            // leaf type, mirroring the single-member case's own
            // `RealMemberTy`) avoids repeating that mistake.
            auto AddBlockElement = [&](GlobalVariable *EltGV,
                                       unsigned EltAddrSpace,
                                       const ParsedSPIRVDecorations &EltD,
                                       Type *EltTy) {
              uint32_t EltXfbBufferArrayStride = 0;
              Type *WrappedTy = EltTy;
              if (BlockArrayCount > 1) {
                if (XfbBlockArrayOfInstances)
                  EltXfbBufferArrayStride =
                      getStageIORowShape(EltTy).RowCount;
                WrappedTy = ArrayType::get(EltTy, BlockArrayCount);
              }
              addElement(EltGV, EltAddrSpace, EltD, WrappedTy,
                        /*RowCountIsVertexArray=*/false,
                        /*XfbBufferArrayStride=*/EltXfbBufferArrayStride);
            };
            if (isGenuineMultiMemberNestedStruct(PM.Ty)) {
              uint32_t NestedLocation = PM.D.Location.value_or(0);
              addStageIOStructMembers(AddBlockElement, GV, AddrSpace, PM.D,
                                      PM.Ty, DL, NestedLocation);
              continue;
            }
            AddBlockElement(GV, AddrSpace, PM.D, PM.Ty);
          }
          continue;
        }
        // (Roadmap H5f/L94(h)) A plain (non-block) per-vertex-arrayed
        // `Input` global's outer per-vertex array dimension is peeled off
        // (see this function's own `RowCountIsVertexArray` peeling, below)
        // before `getStageIORowShape` computes this element's `RowCount`:
        // `Elt.RowCountIsVertexArray` marks that this element's real
        // per-vertex value is addressed separately, through the `Vertex`
        // operand (`resolveOffsetWithinElement`'s own threading, whether
        // constant-folded the way H5b originally read or genuinely
        // dynamic), rather than folded into `RowCount` as one more row.
        // `RowCount` here is therefore always this element's own real
        // (per-vertex) shape, matching what a cross-stage link
        // (`StageLink.cpp`'s `linkStageElements`) compares it against --
        // unlike H5b's original design, where a genuinely arrayed
        // per-vertex varying's real array extent got silently folded
        // together with the per-vertex dimension into one combined
        // `RowCount`, only correct by coincidence for an unarrayed one.
        //

        // (Roadmap H6j) A mesh entry's own plain per-vertex/per-primitive
        // `Output` global (e.g. a user-defined `PerVertexEXT`/
        // `PerPrimitiveEXT` varying such as `layout(location=0) out vec4
        // v_color[];`) cannot take the same "leave it folded in, flag it"
        // treatment: unlike `Input`, this element's `RowCount` *is*
        // linked, by `Location`, against the fragment stage's
        // corresponding (unarrayed, one-per-fragment-invocation) input --
        // `feme::graphics::executeDraws`/`GraphicsPipeline.cpp`'s own
        // `validateStageInterfaces` -- and neither consults
        // `RowCountIsVertexArray` when comparing the two. Left folded in,
        // this element's `RowCount` would wrongly be `OutputVertices`/
        // `OutputPrimitivesEXT` instead of the fragment-visible per-vertex
        // shape (e.g. 1 for a `vec4`), disagreeing with the fragment
        // input's own `RowCount` despite both sides sharing the same
        // `layout(location=...)` -- exactly the `vkQueueSubmit`-time
        // "disagree on component/row count or type" mismatch this row
        // fixes. A mesh stage has no ordinary, unindexed output to write a
        // real matrix into to begin with (every mesh `Output` write is
        // through this same per-vertex/per-primitive array), so this
        // dimension is never a genuine matrix row count to preserve --
        // peel it off the same way a builtin block's own array dimension
        // already is above, leaving `RowCountIsVertexArray` at its default
        // `false` to match.
        unsigned UnusedAddrSpace = 0;
        ParsedSPIRVDecorations D =
            parseSPIRVDecorations(GV->getMetadata("spirv.Decorations"));
        // (Roadmap H101l) A single-real-member `Block`-decorated struct
        // (`PeekedST`/`MemberMD`, computed above, before `TakeBlockPath`
        // was checked false) whose one member's own `xfb_offset` is
        // nonzero has that offset encoded *only* as the member's own
        // `Offset` decoration (SPIR-V decoration code 35, reused by
        // `parseSPIRVDecorations` as `XfbOffset` for either use) --
        // glslang never repeats it as a second, whole-variable-level
        // `Offset`/`XfbOffset` decoration of its own for this shape,
        // unlike `XfbBuffer`/`XfbStride`/`Location`, which it always
        // attaches directly to the variable regardless of member count.
        // `D.XfbOffset` above, sourced only from the whole-variable's own
        // decorations, therefore silently defaulted to 0 for any such
        // block whose real `xfb_offset` isn't 0 (e.g. `layout(location =
        // 4, xfb_buffer = 0, xfb_offset = 44, xfb_stride = 92) out BlockC
        // { mat3x4 d; } blockC[2];`) -- wrongly capturing this element at
        // byte 0 of its buffer instead of byte 44, silently overwriting
        // whatever a *different*, genuinely offset-0 element sharing the
        // same `XfbBuffer` (here, `BlockB`, this shader's own sibling
        // block) had already captured there. Folding in
        // `PeekedMemberDecorations.lookup(0).XfbOffset` -- present
        // whenever this member has its own `Offset` decoration, which
        // roadmap H101b's own `buildMemberDecorationsAttr` fix guarantees
        // for any real member of an explicitly-offset struct -- exactly
        // mirrors `TakeBlockPath`'s own analogous per-member `XfbOffset`
        // synthesis just above, applied here to this element as a whole
        // rather than to one of several sibling members (there being only
        // one). Left untouched (the `!D.XfbOffset` guard) whenever the
        // whole variable already carries its own explicit `Offset`
        // decoration, so a shape that *does* redundantly repeat it there
        // is never double-counted.
        if (PeekedST && MemberMD && !D.XfbOffset)
          D.XfbOffset = PeekedMemberDecorations.lookup(0).XfbOffset;
        // (Roadmap L134(c)) A single-real-member `Block`-decorated
        // interface block whose one member is decorated directly (e.g.
        // `layout(location = 3) in InterfaceBlock { layout(location = 3)
        // noperspective vec4 in_color_noperspective; } ifb;`, one member
        // of a `multiple_interpolation.structured.*` CTS shader's own
        // per-interpolation-qualifier interface block) carries its
        // `Location`/`Component`/`NoPerspective`/`Flat`/`Centroid`/
        // `Sample`/`PerPrimitive`/`Index` only on the member itself, the
        // same way `XfbOffset` above can -- glslang never repeats any of
        // these at the whole-variable level for this shape (unlike
        // `XfbBuffer`/`XfbStride`, always whole-variable). `TakeBlockPath`
        // above only decomposes a block into several `SignatureElement`s
        // when it has more than one real member (or a `BuiltIn`-decorated
        // one), so a single-real-member block always reaches this plain
        // path instead (roadmap H101b) -- leaving `D` with none of the
        // member's own decorations folded in left every such element's
        // `Location` unset (`std::nullopt`), the exact
        // "fragment input element N has no location to link against a
        // vertex output" `vkCreateGraphicsPipelines` rejection this
        // milestone's own CTS sweep isolated for this shader shape. Fold
        // every decoration `D` itself lacks in from the member's own
        // parsed decorations, exactly mirroring the `XfbOffset` fold just
        // above, one field at a time so any decoration the whole variable
        // *does* already carry (never observed for this shape, but not
        // structurally impossible) is never overwritten.
        if (PeekedST && MemberMD) {
          const ParsedSPIRVDecorations &MemberD =
              PeekedMemberDecorations.lookup(0);
          if (!D.Location)
            D.Location = MemberD.Location;
          if (!D.Component)
            D.Component = MemberD.Component;
          if (D.Index == 0)
            D.Index = MemberD.Index;
          D.NoPerspective |= MemberD.NoPerspective;
          D.Flat |= MemberD.Flat;
          D.Centroid |= MemberD.Centroid;
          D.Sample |= MemberD.Sample;
          D.PerPrimitive |= MemberD.PerPrimitive;
        }
        Type *ValueTy = GV->getValueType();
        bool RowCountIsVertexArray =
            isPerVertexArrayInputGlobal(GV, UnusedAddrSpace, Stage);
        // (Roadmap L94(h)) Peel exactly the outer per-vertex array
        // dimension off \p ValueTy here, before `getStageIORowShape`
        // (inside `addElement`, below) folds every remaining array
        // dimension into `RowCount`: that outer dimension is already
        // addressed separately, as `feme.stage.input.load`/`.store`'s own
        // `Vertex` operand (`resolveOffsetWithinElement`'s
        // `getDynamicVertexIndexedAccess` path, roadmap H5b) and
        // `StageStorage::readRaw`/`writeRaw`'s own `Invocation` parameter,
        // not as one more `Row`. Before this peel, an ordinary per-vertex
        // scalar/vector/matrix varying's `RowCount` still came out
        // correct by coincidence (`StageLink.cpp`'s `effectiveRowCount`
        // simply flattened any per-vertex-arrayed consumer down to `1`,
        // which happened to already equal that varying's own real row
        // count), but a genuinely arrayed one -- e.g. `layout(location=1)
        // in float looseVar[3];`, one of `dEQP-VK.pipeline.
        // pipeline_library.interface_matching.shader_layout_component_
        // matching.*.multiple_locations.*`'s own shapes -- got its real
        // 3-row shape folded together with the outer per-vertex dimension
        // into a bogus combined `RowCount` (e.g. 32 (patch control
        // points) * 3 = 96), which then disagreed with its producer's own
        // genuine, unfolded `RowCount` (3) at `vkQueueSubmit` time
        // ("disagree on component/row count or type").
        if (RowCountIsVertexArray)
          if (auto *ArrTy = dyn_cast<ArrayType>(ValueTy))
            ValueTy = ArrTy->getElementType();
        // (Roadmap H101g) `PeekedST`/`MemberMD` (computed above, before
        // `TakeBlockPath` was checked false) being non-null means `GV`'s
        // whole value type is a single-member, non-`BuiltIn` `Block`-
        // decorated struct -- optionally wrapped in one outer array
        // dimension, already peeled off into `PeekedST` above. When that
        // outer array dimension is genuinely present (`ValueTy` really is
        // `ArrayType` of `PeekedST`, as opposed to `PeekedST` itself with
        // no array at all) and this element is transform-feedback-
        // captured (`D.XfbBuffer` present), that array dimension is GLSL's
        // own "array of block instances" syntax (`layout(...) out BlockB
        // { ... } blockB[N];`): each `blockB[k]` is an independently-
        // captured stream, one per `XfbBuffer + k` (the GLSL/SPIR-V
        // transform-feedback spec's own model for this shape), not
        // `RowCount`-many rows packed back-to-back within one buffer the
        // way a real matrix or a block member's own array member already
        // is. `XfbBufferArrayStride` -- the block's one member's own row
        // count (`getStageIORowShape` on `PeekedST`'s own single member,
        // ignoring the outer array `PeekedST` itself already had peeled
        // off; 1 for a plain scalar/vector member, or a real matrix's own
        // row count, e.g. 4 for `mat4`) -- records this so `Executor.cpp`'s
        // `captureTransformFeedback` can recover each instance's own
        // `(Instance, InnerRow)` split and route it to its own buffer
        // instead of packing every row into one -- see that field's own
        // comment (`Signature.h`) for the full story, including the
        // `dEQP-VK.transform_feedback.fuzz.random_geometry.
        // all_unordered_and_instance_array.28` and `dEQP-VK.
        // transform_feedback.fuzz.instance_array_basic_type.mat4.*` cases
        // that exposed this.
        // (Roadmap H101k) `PeekedMemberDecorations.size() == 1` (rather
        // than `PeekedST->getNumElements() == 1`) is the correct "one
        // real declared member" test here for the same reason it is for
        // `TakeBlockPath` above: `PeekedST`'s own LLVM field count grows
        // to 2 (a leading `[N x i8]` pad plus the real member) whenever
        // that one real member's own `Offset` needed a "tight vector"
        // ABI substitution and isn't naturally aligned to 0 -- e.g.
        // `layout(..., xfb_offset = 44) out BlockC { mat3x4 d; }
        // blockC[2];` -- without ever gaining a second genuine GLSL
        // member. `PeekedST->getElementType(PeekedST->getNumElements() -
        // 1)` (the *last* field, rather than always field 0) recovers
        // that one real member's own type either way: with no leading
        // pad, it is (and always was) the struct's only field; with one,
        // `layOutStructIfOffsetsMatch`'s own comment (SPIRVToLLVMPatterns.
        // cpp) guarantees it is prepended, never appended, so the real
        // member is always the last (and, but for the pad, only) field.
        uint32_t XfbBufferArrayStride = 0;
        if (PeekedST && PeekedMemberDecorations.size() == 1 && MemberMD &&
            D.XfbBuffer && !RowCountIsVertexArray) {
          if (auto *ArrTy = dyn_cast<ArrayType>(ValueTy))
            if (ArrTy->getElementType() == PeekedST) {
              Type *RealMemberTy =
                  PeekedST->getElementType(PeekedST->getNumElements() - 1);
              XfbBufferArrayStride = getStageIORowShape(RealMemberTy).RowCount;
              // (Roadmap H101k) `getStageIORowShape`/`peelSingleMemberStruct`
              // below (via the `addElement` call closing this block) only
              // know how to peel through a genuine single-member
              // `StructType`; `PeekedST` itself no longer looks like one
              // once a leading `[N x i8]` pad field is present (2 elements
              // total, not 1), so passing `ValueTy` -- the *whole*,
              // still-padded `[NumInstances x PeekedST]` -- through
              // unchanged left the real member's own row/component shape
              // unrecognized (a bogus, unrepresentable "scalar" leaf,
              // exactly the under-sizing `peelSingleMemberStruct`'s own
              // comment already describes for a related shape), silently
              // corrupting `StageStorage`'s allocation for this element.
              // Rebuilding `ValueTy` here as a pad-free `[NumInstances x
              // RealMemberTy]` -- bit-for-bit the same shape this branch
              // already produced before any leading pad was possible --
              // sidesteps that without teaching the lower-level, widely-
              // shared `peelSingleMemberStruct` helper a new, narrowly-
              // scoped padding convention it has no other reason to know
              // about.
              if (RealMemberTy != PeekedST)
                ValueTy = ArrayType::get(RealMemberTy, ArrTy->getNumElements());
            }
        }
        // (Roadmap L365) A *lone* (non-array-of-instances) single-real-
        // member struct's own leading `[N x i8]` pad field (the same
        // `layOutStructIfOffsetsMatch` artifact the array-of-instances
        // case just above already strips) is left unstripped here when
        // `ValueTy` itself -- not wrapped in any outer array -- still
        // *is* `PeekedST` (2 LLVM fields: pad + real member). Two
        // separate, compounding bugs follow from that: (1)
        // `isGenuineMultiMemberNestedStruct(PeeledContent)` below sees
        // `PeekedST`'s own raw field count (2) rather than its real,
        // decoration-derived member count (`PeekedMemberDecorations.
        // size()`, already known to be 1 here), wrongly takes the
        // per-member-decomposition path (`addStageIOStructMembers`)
        // instead of the plain single-element path meant for exactly
        // this shape; (2) that decomposition's own `FieldD.XfbOffset =
        // BaseD.XfbOffset.value_or(0) + SL->getElementOffset(I)`
        // re-derives the real member's byte position from `ST`'s own
        // LLVM layout *on top of* `BaseD.XfbOffset`, which this
        // function's own H101l fix (just above, `D.XfbOffset =
        // PeekedMemberDecorations.lookup(0).XfbOffset`) already set to
        // that exact same declared offset -- double-counting the pad
        // (e.g. a real `xfb_offset = 64` member landing at a wrongly
        // computed `XfbOffset = 128`), captured one buffer slot too deep
        // and silently corrupting whatever a different element or the
        // next vertex's own record already occupied there. Stripping the
        // pad here, exactly like the array-of-instances case, sidesteps
        // both: `isGenuineMultiMemberNestedStruct` sees the real,
        // pad-free member type (never 2 fields for a scalar/vector/
        // matrix leaf), and `addElement`'s own plain path uses `D.
        // XfbOffset` -- the correct, already-adjusted value -- directly,
        // with no decomposition (and no second offset add) in between.
        // Unlike the array-of-instances case, this fix is not gated on
        // `D.XfbBuffer`: the pad is an LLVM-level ABI artifact, not an
        // XFB-only concept, so an `Input`/non-captured-`Output` lone
        // padded struct needs the same strip to avoid the same
        // misclassification (even though it has no `XfbOffset` to
        // double-count, `isGenuineMultiMemberNestedStruct`'s own
        // misclassification would still wrongly decompose it).
        if (PeekedST && PeekedMemberDecorations.size() == 1 && MemberMD &&
            ValueTy == PeekedST && PeekedST->getNumElements() > 1) {
          Type *RealMemberTy =
              PeekedST->getElementType(PeekedST->getNumElements() - 1);
          if (RealMemberTy != PeekedST)
            ValueTy = RealMemberTy;
        }
        //
        // (Roadmap H29g) A hull entry's own plain per-control-point
        // `Output` global (e.g. `layout(location=0) out vec4 vtxColor[];`
        // against `layout(vertices = N) out;`) is the same shape for the
        // same reason: its outer array dimension is the output patch's own
        // control point count, not a matrix row count, and the domain
        // stage links against it by `Location` expecting the single
        // control point each of its own inputs describes.
        //
        // (Roadmap L24(b)) `D.Patch` excludes a genuinely patch-frequency
        // output -- above all `gl_TessLevelOuter`/`gl_TessLevelInner`
        // (`BuiltIn TessLevelOuter`/`TessLevelInner`, always `Patch`-
        // decorated, always a `[4 x float]` global regardless of tess
        // domain) -- from this same peeling. Those two are not shaped
        // like a per-control-point array at all: every one of their (up
        // to four) rows is a genuine, independently meaningful tess
        // factor for the whole patch, and `extractTessFactors` reads them
        // back by `Row` (`feme::graphics::TessFactors::Edges`/`Inside`).
        // Before this fix, an isoline patch constant function's second
        // `gl_TessLevelOuter[1]` store (`SV_TessFactor[1]`, the per-line
        // detail/segment-count factor) was silently unreadable: this
        // peeling collapsed the whole 4-element builtin down to
        // `RowCount == 1`, so `extractTessFactors`'s `Row != Elt.RowCount`
        // loop bound only ever visited `Row == 0`, leaving
        // `TessFactors::Edges[1]` at its untouched default of `1.0`
        // (one segment) instead of the real authored value -- exactly
        // the "masked"-looking gap `Graphics/IsolineDomainTessellation.
        // test` (Roadmap L24(b)) surfaced.
        //
        // (Roadmap L345) A `feme.captured.self.index`-marked global (see
        // its own metadata comment near where `patchconst.capture.N`
        // globals are created, above) is a synthetic, per-invocation
        // *scalar* capture -- its own invocation addressing is handled
        // entirely by that separate lane/invocation-index dimension
        // (`getFlatInvocationIndex`, `lowerPatchConstantInputLoad`'s
        // `CapturedSelfIndex` case), never by folding an "array of per-
        // invocation values" dimension into `Row`. Its `ValueTy` is
        // whatever HLSL/IR type the captured SSA value itself has --
        // e.g. a plain `mat4x3` (`[4 x <3 x float>]`) -- which just
        // happens to *structurally* look like an array, exactly like a
        // genuine per-control-point output array this peeling exists
        // for. Before this exclusion, such a captured matrix's outer
        // (column) array dimension was wrongly peeled here as if it
        // were that unrelated per-invocation dimension, collapsing its
        // `RowCount` from the correct `4` (one row per matrix column)
        // down to `1` -- undersizing its `buildStageStorage` allocation
        // and causing JIT-emitted stores for columns 1-3 to run past
        // the end of the allocated block (observed as glibc heap-
        // corruption / out-of-bounds writes for
        // `cross_invocation_per_patch_mat4x3`, since a `vec3`-shaped,
        // one-row element both looks plausible at a glance and matches
        // this case's own `ComponentCount == 3`).
        bool PerInvocationOutputArray =
            (Stage == ShaderStage::Mesh || Stage == ShaderStage::Hull) &&
            AddrSpace == 8 && !D.Patch &&
            !GV->getMetadata("feme.captured.self.index");
        if (PerInvocationOutputArray) {
          if (auto *ArrTy = dyn_cast<ArrayType>(ValueTy))
            ValueTy = ArrTy->getElementType();
          RowCountIsVertexArray = false;
        }
        // (Roadmap L94(i)) A single-member `Block` (`PeekedST`/`MemberMD`
        // above, `TakeBlockPath` false since there is only one top-level
        // member) whose one real member is itself a genuine multi-member
        // nested struct -- optionally wrapped in one or more array
        // dimensions, e.g. `struct TestStruct { vec4 a; ivec3 b; };
        // layout(location=0) out block { TestStruct s[3]; } blk;`'s own
        // `structArrayInBlock` member (`dEQP-VK.pipeline.pipeline_
        // library.interface_matching.vector_length.*member_of_array_of_
        // structures_in_block.*`'s own shape) -- cannot become one
        // `SignatureElement` any more than `TakeBlockPath`'s own
        // multi-member case can: `TestStruct`'s two real fields have
        // distinct scalar types no single `ComponentType`/`ComponentCount`
        // pair can hold. Left on the plain `addElement` path below (this
        // gap's own original bug), `getStageIORowShape`'s `peelSingleMember
        // Struct`/`ArrayType` peeling ran out of both single-member
        // wrappers and array levels once it reached `TestStruct` itself (2
        // real members, not 1), so it silently treated the whole struct as
        // an opaque scalar `ComponentCount=1` leaf -- one`SignatureElement`
        // undersized relative to what the compiled stores into it actually
        // write, surfaced as `ValidateStage.cpp`'s own "component N is out
        // of range" (or, once past that, `StageStorage`-level corruption).
        // `peelSingleMemberStruct` recovers the same real content
        // `PeekedST`/`PeekedBlockTy` above already peeled through single-
        // member wrapping to find (re-derived here rather than reusing
        // `PeekedBlockTy` directly, since that variable is only set when
        // `MemberMD` names a `Block`-decorated struct at all, whereas this
        // check must apply to a plain, non-`Block` single-member wrapper
        // too); `addStageIOStructMembers` (this same milestone's own
        // pre-existing per-member decomposition, already used by
        // `TakeBlockPath`'s per-member loop above) is reused unchanged: it
        // already understands the array-of-struct wrapping this shape's
        // own outer `[3 x TestStruct]` dimension needs (Roadmap H115).
        //
        // (Roadmap L94(j)) This decomposition also applies when
        // `RowCountIsVertexArray` is set (e.g. a Domain-stage `Input`
        // reading a Hull-stage per-control-point `Output` array of this
        // same genuine multi-member struct shape,
        // `dEQP-VK.pipeline.pipeline_library.interface_matching.
        // vector_length.out_vec4_in_vec4_member_of_array_of_structures_
        // vert_tesc_out_tese_in_frag`'s own consuming side) -- excluding
        // it here (this guard's own original condition) instead fell
        // through to the single opaque `addElement` call below,
        // undersizing/mistyping this element the same way excluding
        // `XfbBufferArrayStride != 0` does. `addStageIOStructMembers`'s
        // own generic `AddElement` callback signature has no room for
        // either flag, silently defaulting every leaf it adds to
        // `RowCountIsVertexArray=false`/`XfbBufferArrayStride=0` -- wrong
        // for this element's own leaves, which must each inherit this
        // whole element's own values for both (the two are mutually
        // exclusive by construction, so at most one is ever non-default
        // for a given element). `AddDecomposedElement` below forwards
        // both through to every leaf `addElement` call in place of the
        // bare `addElement` reference `TakeBlockPath`'s own call above
        // gets away with passing directly (its own leaves are never
        // vertex-array/XFB-array elements to begin with).
        Type *PeeledContent = peelSingleMemberStruct(ValueTy);
        if (XfbBufferArrayStride == 0 &&
            isGenuineMultiMemberNestedStruct(PeeledContent)) {
          uint32_t NestedLocation = D.Location.value_or(0);
          auto AddDecomposedElement =
              [&](GlobalVariable *EltGV, unsigned EltAddrSpace,
                  const ParsedSPIRVDecorations &EltD, Type *EltTy) {
                addElement(EltGV, EltAddrSpace, EltD, EltTy,
                           /*RowCountIsVertexArray=*/RowCountIsVertexArray,
                           /*XfbBufferArrayStride=*/0);
              };
          addStageIOStructMembers(AddDecomposedElement, GV, AddrSpace, D,
                                  PeeledContent, GV->getDataLayout(),
                                  NestedLocation);
        } else {
          addElement(GV, AddrSpace, D, ValueTy,
                     /*RowCountIsVertexArray=*/RowCountIsVertexArray,
                     /*XfbBufferArrayStride=*/XfbBufferArrayStride);
        }
      }
    };
    addElements(InputGlobals);
    addElements(OutputGlobals);
    dxil::setEntrySignature(F, Sig);
    Changed = true;
  } else if (Stage == ShaderStage::Mesh ||
             ((Stage == ShaderStage::Vertex || Stage == ShaderStage::Fragment ||
               Stage == ShaderStage::Geometry) &&
              !dxil::getEntrySignature(F))) {
    // (Roadmap H5e-d) A geometry entry compiled from an `emit`-count shape
    // that ends its primitive without ever emitting on that particular
    // stream/count combination (e.g. a CTS `dEQP-VK.geometry.emit.*_emit_
    // 0_end_1` case) calls only `EndPrimitive` -- lowered to a masked
    // stream-cut op by `SPIRVToLLVMPatterns` -- and neither reads nor
    // writes a single stage-IO global, so the discovery loop above finds
    // both `InputGlobals`/`OutputGlobals` empty and the branch above never
    // runs, leaving this entry with no `!feme.signature` metadata at all.
    // `feme::cpu::GeometryWrapperPass` (`GeometryWrapper.cpp`) cannot
    // tolerate that absence the way `loadInput`/`storeOutput` resolution
    // elsewhere does: any geometry entry that uses so much as one stage op
    // -- a stream cut included -- hard-requires an attached signature to
    // look element IDs up in, so it errors out instead of quietly treating
    // a missing one as empty. Attach an explicit empty signature here.
    //
    // (Roadmap H91) A mesh entry that calls `SetMeshOutputsEXT(0, 0)` --
    // i.e. genuinely emits zero vertices/primitives, the real shape a CTS
    // `properties.{mesh,task}_{payload,shared_memory,payload_and_shared_
    // memory}_size` case's own mesh shader takes when its only real work
    // is reading a task payload and/or shared memory back and writing a
    // pass/fail flag into an ordinary storage-buffer resource, never a
    // single per-vertex/per-primitive `Output` -- hits the exact same
    // "discovery loop found nothing, branch above never ran" gap
    // `GeometryStreamCutOnlyEntryStillGetsASignature` already covers for
    // geometry's own analogous stream-cut-only shape.
    // `feme::cpu::MeshOutputWrapperPass` (`MeshOutputWrapper.cpp`) is
    // exactly as strict about requiring an attached signature as
    // `GeometryWrapperPass` is (any mesh entry it wraps, `SetMeshOutputsEXT`
    // included, hard-requires one to look element IDs up in), so it hits
    // the identical "requires attached feme.signature metadata" diagnostic
    // this row's own missing-mesh-case left unhandled.
    //
    // (Roadmap L131) A Fragment (or Vertex) entry with genuinely zero
    // stage-IO globals of its own -- e.g. a fragment shader that only
    // reads a push constant and writes a bound storage image via
    // `imageStore`, never a real `in`/`out` interface variable
    // (`dEQP-VK.pipeline.monolithic.push_constant.graphics_pipeline.
    // overwrite`'s own shape) -- hits this identical gap for the same
    // reason: the discovery loop above finds both `InputGlobals`/
    // `OutputGlobals` empty, so the main `if` branch's own
    // `dxil::setEntrySignature` call never runs, leaving the entry with no
    // `!feme.signature` metadata at all; `feme::cpu::FragmentWrapperPass`'s
    // `lowerFragmentStageOps` (`FragmentWrapper.cpp`) is exactly as strict
    // as `GeometryWrapperPass`/`MeshOutputWrapperPass` about requiring one
    // once an entry uses any stage op at all -- and every fragment entry
    // unconditionally does, via the masked-output-store/return-masks calls
    // `SPIRVToLLVMPatterns` always emits for helper-invocation/quad
    // semantics, regardless of whether the shader has any real interface
    // I/O -- so it hits the identical "requires attached feme.signature
    // metadata" diagnostic.
    //
    // Unlike Geometry/Mesh (only ever routed through this SPIR-V-only
    // function, so no DXIL-origin ambiguity to preserve), a genuine
    // DXIL-origin Vertex/Fragment entry is *also* dispatched here (this
    // function runs unconditionally for every Vertex/Fragment entry,
    // alongside `canonicalizeDXILStage`) -- attaching a fresh empty
    // signature to one unconditionally would silently clobber its real,
    // already-correct signature (attached far earlier, by
    // `feme::dxil::MetadataRaisingPass`, from the entry's own `!dx.
    // entryPoints` metadata) with an incorrectly-empty one, exactly the
    // ambiguity roadmap H4g's own rejected fix ran into. The
    // `!dxil::getEntrySignature(F)` guard above sidesteps this safely:
    // `MetadataRaisingPass` unconditionally calls `dxil::setEntrySignature`
    // for every DXIL-origin entry it processes (even one with a trivially
    // empty signature), so by the time this pass runs, a real DXIL-origin
    // entry always already has one attached (`getEntrySignature` returns
    // non-`nullopt`) -- only a SPIR-V-origin entry (never touched by the
    // DXIL metadata-raising path at all) can still be signature-less here,
    // making the guard an exact origin discriminator, not merely a
    // best-effort heuristic.
    Sig = dxil::getEntrySignature(F).value_or(EntrySignature{});
    dxil::setEntrySignature(F, Sig);
    Changed = true;
  }

  // (Roadmap H2e) An `Output`-direction global's own read-back load (see
  // `ShadowValueMap`'s own comment) is routed through a per-leaf-scalar
  // shadow alloca instead of a wrong-direction `feme.stage.input.load`;
  // `OutputGlobalSet` lets `resolveStageIOAccess` tell the two apart.
  DenseSet<GlobalVariable *> OutputGlobalSet(OutputGlobals.begin(),
                                             OutputGlobals.end());

  // (Roadmap H7w) Every successful rewrite below erases the load/store it
  // replaces, but not the `GetElementPtrInst` that computed its pointer
  // operand: that GEP's own result is now unused, but -- unlike a
  // constant-index GEP, which `SPIRVToLLVMTranslator` folds into a
  // `ConstantExpr` with no separate instruction of its own to begin with
  // -- a GEP with a genuinely non-constant index (`getDynamicVertexIndexed
  // Access`/`getDynamicRowIndexedAccess`'s own shapes) must be a real
  // `Instruction`, so it survives as dead code in its own basic block
  // unless explicitly cleaned up. Left alone, `feme::cpu`'s JIT still has
  // to resolve the external SPIR-V-derived global that dead GEP
  // references -- which is never actually defined anywhere (canonical-
  // ization having just proven no real memory access to it remains) --
  // failing with a raw `"Symbols not found: [ spirv_varN ]"` link error.
  auto EraseIfNowDead = [](Value *V) {
    if (auto *I = dyn_cast<Instruction>(V))
      RecursivelyDeleteTriviallyDeadInstructions(I);
  };

  // (Roadmap H170) The actual load/store rewrite -- and its own
  // `ShadowValueMap`/dead-GEP sweep/`PromoteMemToReg` cleanup -- runs once
  // per function in `Functions` (the entry, plus any reachable helper):
  // unlike `ElementIDs`/`OutputGlobalSet`/`Sig` (module-/entry-wide state
  // shared across every function), `ShadowValueMap` places its own shadow
  // allocas in *its* function's entry block (see its own comment), so a
  // helper's own `Output` read-back must get one scoped to the helper
  // itself -- reusing the entry's own `ShadowValueMap` for a helper's
  // instructions would leave a helper-local load/store referencing an
  // alloca that lives in a wholly different function, invalid IR
  // `verifyModule` would reject outright.
  for (Function *Fn : Functions) {
    ShadowValueMap ShadowValues(
        *Fn, Sig,
        /*SeedFromOutputLoad=*/Stage == ShaderStage::Hull &&
            Phase == SPIRVCanonicalPhase::HullPatchConstant);

    // `AtomicCmpXchgInst`'s own `{ old, i1 }` result is only ever consumed
    // through `ExtractValueInst` users, which necessarily sit *later* in
    // `Fn`'s instruction list than the `cmpxchg` itself (a use can't precede
    // its def). `llvm::make_early_inc_range`'s outer loop below only
    // guards against erasing the *current* `I` it is visiting (it caches
    // the next iterator just before yielding `I`) -- eagerly erasing those
    // still-unvisited `ExtractValueInst` users from inside the `cmpxchg`
    // branch would invalidate that cached "next" iterator the moment it
    // happened to point at one of them, a use-after-free the very next
    // time the outer loop advances (observed as a `SIGSEGV` inside this
    // function on `dEQP-VK.glsl.atomic_operations.comp_swap_*_task_payload`,
    // roadmap L275). Defer their erasure to after the outer loop below has
    // finished walking every instruction in `Fn`.
    SmallVector<Instruction *, 8> DeadExtractValues;

    for (Instruction &I : llvm::make_early_inc_range(instructions(Fn))) {
      IRBuilder<> B(&I);
      Value *Zero = B.getInt32(0);
      if (auto *LI = dyn_cast<LoadInst>(&I)) {
        Value *Ptr = LI->getPointerOperand();
        // (Roadmap L270) A `HelperInvocation`-decorated global's load
        // never goes through `resolveStageIOAccess`/`ElementIDs` at all
        // (it was deliberately excluded from `InputGlobals` above) --
        // rewrite it directly into the same `feme.stage.is_helper` op
        // DXIL's own `IsHelperLane` opcode raises to, matching its `i1`
        // result type exactly (SPIR-V's `HelperInvocation` builtin is
        // itself `bool`-typed, so no widening is needed, unlike an
        // ordinary narrow-scalar stage-IO element).
        if (!HelperInvocationGlobals.empty()) {
          if (GlobalVariable *GV = getStageIOGlobal(Ptr, DL, Stage);
              GV && HelperInvocationGlobals.contains(GV)) {
            Value *New = createStageIsHelper(B);
            LI->replaceAllUsesWith(New);
            LI->eraseFromParent();
            EraseIfNowDead(Ptr);
            Changed = true;
            continue;
          }
        }
        std::optional<StageIOAccess> Access = resolveStageIOAccess(
            B, Ptr, LI->getType(), DL, ElementIDs, OutputGlobalSet, Stage);
        if (!Access) {
          // (Roadmap L136) A `select`-typed pointer operand (LLVM's own
          // fold of a two-arm "load a different stage-IO global per
          // branch" `if`/`else` into one shared load) resolves no
          // `StageIOAccess` above either -- try rewriting it into a
          // value-level select between the two independently-resolved
          // loads instead, before falling through to the task-payload
          // read fallback below (which cannot handle it: a `select`
          // pointer has no single constant byte offset for
          // `getStageIOBaseAndOffset` to recover). See
          // `resolveSelectedStageIOLoad`'s own comment.
          if (isa<SelectInst>(Ptr)) {
            if (Value *New = resolveSelectedStageIOLoad(
                    B, Ptr, LI->getType(), DL, ElementIDs, OutputGlobalSet,
                    Stage, Sig, ShadowValues)) {
              LI->replaceAllUsesWith(New);
              LI->eraseFromParent();
              EraseIfNowDead(Ptr);
              Changed = true;
              continue;
            }
          }
          // (Roadmap L30) A mesh entry's bounded payload read -- the
          // load-side counterpart of the task entry's own payload write
          // fallback below -- an ordinary load through a (possibly GEP'd)
          // address-space-14 global resolves no `StageIOAccess` either, for
          // the same reason (it is raw task-defined memory, not a signature
          // element). `getStageIOBaseAndOffset` still recovers its constant
          // byte offset, letting it canonicalize into
          // `feme.stage.task.payload.load` by that offset directly, rather
          // than being left an unrewritten raw load referencing a SPIR-V-
          // derived global name feme's own host runtime never defines (the
          // JIT-link failure this fixes). (Roadmap L39)
          // `loadTaskPayloadValue` fully decomposes a struct/array/vector-
          // typed read (e.g. a `float3`/`float4` payload member) into one
          // scalar load per leaf first, matching every other `feme.stage.*`
          // call's scalar-only operand/result convention -- see its own
          // comment for why. (Roadmap L47) A payload read through one
          // dynamically-indexed array member (e.g.
          // `payload.branch[gl_LocalInvocationIndex]`) resolves no constant
          // offset either -- `getTaskPayloadDynamicOffsetAccess` recognizes
          // that one additional shape instead, computing a real dynamic
          // byte-offset `Value*` in its place.
          if (auto BaseAndOffset = getStageIOBaseAndOffset(Ptr, DL)) {
            if (isTaskPayloadGlobal(BaseAndOffset->first)) {
              Value *New = loadTaskPayloadValue(
                  B, LI->getType(), B.getInt32(BaseAndOffset->second), DL);
              LI->replaceAllUsesWith(New);
              LI->eraseFromParent();
              EraseIfNowDead(Ptr);
              Changed = true;
            }
          } else if (auto Dyn = getTaskPayloadDynamicOffsetAccess(B, Ptr, DL)) {
            Value *New =
                loadTaskPayloadValue(B, LI->getType(), Dyn->second, DL);
            LI->replaceAllUsesWith(New);
            LI->eraseFromParent();
            EraseIfNowDead(Ptr);
            Changed = true;
          }
          continue;
        }
        // A scalar interface variable is one `feme.stage.input.load`; a
        // vector/matrix/single-member-struct-wrapped one is decomposed one
        // scalar at a time and rebuilt with `insertelement`/`insertvalue`,
        // matching both the `feme.stage.*` family's own per-(row, component)
        // operands and the scalar shape DXIL's `loadInput` always produces --
        // and, in turn, what `feme::cpu::SIMDizePass` widens (a whole
        // divergent aggregate/vector value has no widened form there). A
        // builtin interface block routes each of its own members through
        // its own `ElementID` first (roadmap H2d). See
        // `loadStageIOBlockValue`/`loadStageIOValue`/`getStageIORowShape`'s
        // shared type recursion. An `Output`-direction load (roadmap H2e) is
        // a read-back rather than a genuine input, so it is routed through
        // `ShadowValues` instead.
        Value *Row = Access->Row ? Access->Row : Zero;
        // (Roadmap L94(h)) `Access->Component` is only ever set when
        // `resolveOffsetWithinElement` peels into a sub-range of the
        // element (e.g. one row of a matrix or vector); a whole-variable
        // access carries none, but must still seed its own `FirstComponent`
        // (SPIR-V's `Component` decoration) rather than assuming 0 -- see
        // `resolveElementBaseComponent`'s own comment.
        Value *Component = Access->Component
                               ? Access->Component
                               : B.getInt32(resolveElementBaseComponent(
                                     Sig, Access->ElementIDs));
        // (Roadmap H5b) A dynamically-indexed `gl_in[i]`-shaped access
        // threads its own vertex index through as the `Vertex` operand in
        // place of the ordinary constant `Zero` every other stage-IO access
        // uses.
        Value *Vertex = Access->Vertex ? Access->Vertex : Zero;
        Type *LoadTy =
            getPackedScalarStageIOType(LI->getType(), Access->ElementIDs, Sig);
        Value *New = loadStageIOBlockValue(
            B, LoadTy, Access->ElementIDs, Row, Component, Vertex,
            LI->getName(), Access->IsOutput ? &ShadowValues : nullptr);
        if (LoadTy != LI->getType())
          New = B.CreateBitCast(New, LI->getType());
        LI->replaceAllUsesWith(New);
        LI->eraseFromParent();
        EraseIfNowDead(Ptr);
        Changed = true;
      } else if (auto *SI = dyn_cast<StoreInst>(&I)) {
        Value *Ptr = SI->getPointerOperand();
        Value *Val = SI->getValueOperand();
        std::optional<StageIOAccess> Access = resolveStageIOAccess(
            B, Ptr, Val->getType(), DL, ElementIDs, OutputGlobalSet, Stage);
        if (!Access) {
          // (Roadmap H6i) A task entry's bounded payload write -- an
          // ordinary store through a (possibly GEP'd) address-space-14
          // global, `TaskPayloadGlobalVariablePattern`'s own import shape
          // (roadmap H6h) -- resolves no `StageIOAccess` at all (it is raw
          // task-defined memory, not a signature element), so it falls
          // through to here instead. `getStageIOBaseAndOffset` (already
          // generic over any address space) still recovers its constant
          // byte offset, letting it canonicalize into
          // `feme.stage.task.payload.store` by that offset directly, rather
          // than being left an unrewritten raw store the way a genuinely
          // unresolvable stage-IO access is. (Roadmap L39)
          // `storeTaskPayloadValue` fully decomposes a struct/array/vector-
          // typed write (e.g. a `float3`/`float4` payload member) into one
          // scalar store per leaf first, matching every other
          // `feme.stage.*` call's scalar-only operand/result convention --
          // see its own comment for why. (Roadmap L47) A payload write
          // through one dynamically-indexed array member (e.g.
          // `payload.branch[gl_LocalInvocationIndex] = ...`) resolves no
          // constant offset either -- `getTaskPayloadDynamicOffsetAccess`
          // recognizes that one additional shape instead, computing a real
          // dynamic byte-offset `Value*` in its place. This is the exact
          // shape that used to leave the raw `addrspace(14)` store on the
          // imported global entirely unconverted, surviving all the way to
          // JIT link time as an unresolved external symbol reference.
          if (auto BaseAndOffset = getStageIOBaseAndOffset(Ptr, DL)) {
            if (isTaskPayloadGlobal(BaseAndOffset->first)) {
              storeTaskPayloadValue(B, Val, Val->getType(),
                                    B.getInt32(BaseAndOffset->second), DL);
              SI->eraseFromParent();
              EraseIfNowDead(Ptr);
              Changed = true;
            }
          } else if (auto Dyn = getTaskPayloadDynamicOffsetAccess(B, Ptr, DL)) {
            storeTaskPayloadValue(B, Val, Val->getType(), Dyn->second, DL);
            SI->eraseFromParent();
            EraseIfNowDead(Ptr);
            Changed = true;
          }
          continue;
        }
        Value *Row = Access->Row ? Access->Row : Zero;
        // (Roadmap L94(h)) See the load-side mirror of this above.
        Value *Component = Access->Component
                               ? Access->Component
                               : B.getInt32(resolveElementBaseComponent(
                                     Sig, Access->ElementIDs));
        // (Roadmap L24) A `SignatureSystemValue::Position` output (`gl_
        // Position`/`SV_POSITION`) is stored as-is here, with no compensating
        // Y negation: `feme::graphics::Executor::executeDraws`'s viewport
        // transform (`projectVertex`) already implements the Vulkan-spec
        // NDC-to-window-space mapping directly (roadmap L24's own fix), so
        // every producer's raw clip-space Y reaches it unmodified. This pass
        // used to negate a single-element (but, inconsistently, not a
        // whole-`gl_PerVertex`-block) Position store here to compensate for
        // `projectVertex`'s own extra, erroneous flip -- a real `offloader`
        // re-run of `Graphics/QuadDomainTessellation.test` (a genuine
        // per-element domain-stage `SV_POSITION` store, unlike most simple
        // vertex shaders' whole-`gl_PerVertex`-block `return o;` idiom, which
        // this negation never actually reached) confirmed that compensating
        // negation is itself now the bug, doubly wrong once `projectVertex`'s
        // own flip is corrected.
        // Every store this pass resolves is to an `Output`-direction global
        // (an `Input` one is never written to in SPIR-V); also tracking it
        // through `ShadowValues` (roadmap H2e) lets a later read-back of the
        // same element resolve to it.
        // (Roadmap H6b) A dynamically-indexed mesh-entry per-vertex/
        // per-primitive `Output`-array store (`getDynamicVertexIndexedAccess`'s
        // own store-side counterpart to H5b's `Input`-side one) threads its
        // own per-vertex/per-primitive index through as the `Vertex` operand
        // the same way the load path above already does, in place of the
        // ordinary constant `Zero` every other stage-IO store still uses.
        Value *Vertex = Access->Vertex ? Access->Vertex : Zero;
        // (Roadmap L208) `Val`'s own LLVM type is normally a reliable
        // stand-in for this element's declared type, but a plain identity
        // bitcast whose sole use is this store (e.g.
        // `FConvertRoundingModePattern`'s bit-manipulation-based `f16`
        // result, materialized as `bitcast i16 %X to half`) is exactly the
        // shape InstCombine's own "push a bitcast into its one store" fold
        // canonicalizes away earlier in this pipeline -- rewriting `store
        // half (bitcast i16 %X to half), ptr` into `store i16 %X, ptr`
        // (valid, with opaque pointers, since there is no pointee type to
        // preserve). That leaves `Val` typed `i16` here even though this
        // element's own signature `ComponentType` is genuinely `Float`,
        // indistinguishable below from a real 16-bit *integer* leaf
        // (`storeStageIOValue`'s own same-width `isIntegerTy(16)` widening
        // path) unless undone first. Restore `Val`'s true float type here,
        // before either `storeStageIOBlockValue` or its own scalar-leaf
        // widening ever sees it.
        if (Access->ElementIDs.size() == 1 &&
            Val->getType()->getScalarType()->isIntegerTy()) {
          unsigned ValBits = Val->getType()->getScalarSizeInBits();
          for (const SignatureElement &Elt : Sig.Elements) {
            if (Elt.ElementID != Access->ElementIDs[0])
              continue;
            if (Elt.ComponentType == SignatureComponentType::Float &&
                Elt.BitWidth == ValBits) {
              Type *FloatTy = ValBits == 16   ? B.getHalfTy()
                              : ValBits == 32 ? B.getFloatTy()
                              : ValBits == 64 ? B.getDoubleTy()
                                              : nullptr;
              if (FloatTy) {
                if (auto *VecTy = dyn_cast<VectorType>(Val->getType()))
                  FloatTy = VectorType::get(FloatTy, VecTy);
                Val = B.CreateBitCast(Val, FloatTy);
              }
            }
            break;
          }
        }
        Type *StoreTy =
            getPackedScalarStageIOType(Val->getType(), Access->ElementIDs, Sig);
        if (StoreTy != Val->getType())
          Val = B.CreateBitCast(Val, StoreTy);
        storeStageIOBlockValue(B, Val, Val->getType(), Access->ElementIDs, Row,
                               Component, Vertex, &ShadowValues,
                               SignedInt16ElementIDs);
        SI->eraseFromParent();
        EraseIfNowDead(Ptr);
        Changed = true;
      } else if (auto *RMW = dyn_cast<AtomicRMWInst>(&I)) {
        // (Roadmap L275) A task/mesh entry's own atomic RMW against its
        // bounded payload storage (e.g. GLSL `atomicAdd(payload.counter,
        // 1)`) -- unlike an ordinary `LoadInst`/`StoreInst`, this never
        // resolved a `StageIOAccess` in the first place (this pass never
        // even looked, before this), so it was left as a raw
        // `atomicrmw`/`getelementptr` chain against the imported
        // address-space-14 global, surviving all the way to JIT link time
        // as an unresolved external symbol reference (`spirv_var_N`) --
        // the sibling bug `TaskPayloadStore`/`TaskPayloadLoad` above
        // already fixed for a plain load/store, just never extended to an
        // atomic RMW. Mirrors the store case immediately above exactly,
        // just producing `feme.stage.task.payload.atomicrmw` (whose result
        // is the value already stored at `Offset`, matching
        // `AtomicRMWInst`'s own "result is the old value" convention)
        // instead of the store's void result.
        Value *Ptr = RMW->getPointerOperand();
        if (auto BaseAndOffset = getStageIOBaseAndOffset(Ptr, DL)) {
          if (isTaskPayloadGlobal(BaseAndOffset->first)) {
            Value *New = createStageTaskPayloadAtomicRMW(
                B, BaseAndOffset->second, RMW->getOperation(),
                RMW->getValOperand());
            RMW->replaceAllUsesWith(New);
            RMW->eraseFromParent();
            EraseIfNowDead(Ptr);
            Changed = true;
          }
        } else if (auto Dyn = getTaskPayloadDynamicOffsetAccess(B, Ptr, DL)) {
          Value *New = createStageTaskPayloadAtomicRMW(
              B, Dyn->second, RMW->getOperation(), RMW->getValOperand());
          RMW->replaceAllUsesWith(New);
          RMW->eraseFromParent();
          EraseIfNowDead(Ptr);
          Changed = true;
        }
      } else if (auto *CX = dyn_cast<AtomicCmpXchgInst>(&I)) {
        // (Roadmap L275) The compare-and-swap counterpart of the
        // `AtomicRMWInst` case just above (GLSL `atomicCompSwap`), for the
        // identical reason. `AtomicCmpXchgInst`'s own result is a
        // `{ old, i1 success }` pair -- unlike `feme.stage.task.payload.
        // atomicrmw`'s plain scalar result -- so this only rewrites the
        // pair's own `extractvalue` users, not the (never itself directly
        // used) aggregate result: index 0 (the old value) becomes the new
        // call's own scalar result directly; index 1 (`success`) is
        // reconstructed as `icmp eq` between that same old value and the
        // `compare` operand, exactly matching `cmpxchg`'s own "succeeded
        // iff the old value matched compare" semantics.
        Value *Ptr = CX->getPointerOperand();
        Value *Compare = CX->getCompareOperand();
        Value *NewVal = CX->getNewValOperand();
        std::optional<uint64_t> ConstOffset;
        Value *DynOffset = nullptr;
        if (auto BaseAndOffset = getStageIOBaseAndOffset(Ptr, DL)) {
          if (isTaskPayloadGlobal(BaseAndOffset->first))
            ConstOffset = BaseAndOffset->second;
        } else if (auto Dyn = getTaskPayloadDynamicOffsetAccess(B, Ptr, DL)) {
          DynOffset = Dyn->second;
        }
        if (ConstOffset || DynOffset) {
          Value *OldVal =
              ConstOffset
                  ? createStageTaskPayloadAtomicCmpXchg(B, *ConstOffset,
                                                        Compare, NewVal)
                  : createStageTaskPayloadAtomicCmpXchg(B, DynOffset, Compare,
                                                        NewVal);
          for (User *U : CX->users()) {
            auto *EV = cast<ExtractValueInst>(U);
            if (EV->getIndices()[0] == 0) {
              EV->replaceAllUsesWith(OldVal);
            } else {
              Value *Success = B.CreateICmpEQ(OldVal, Compare);
              EV->replaceAllUsesWith(Success);
            }
            // Not erased here -- see `DeadExtractValues`'s own comment
            // above: `EV` is a still-unvisited instruction from the outer
            // loop's perspective, so erasing it now risks invalidating
            // that loop's own cached "next" iterator.
            DeadExtractValues.push_back(EV);
          }
          // `CX` itself can't be erased yet either: its result (the
          // `{ old, i1 }` aggregate) is still referenced by the very
          // `ExtractValueInst` uses just deferred above -- `Value`'s own
          // destructor asserts no uses remain, so `CX` must outlive them.
          // Defer it into the same worklist, appended *after* its own
          // users, so the post-loop sweep below erases each `EV` first.
          DeadExtractValues.push_back(CX);
          EraseIfNowDead(Ptr);
          Changed = true;
        }
      } else if (auto *CI = dyn_cast<CallInst>(&I)) {
        // (Roadmap L115(b)) A `feme.spirv.interpolate_at_*` marker call
        // (see `getSPIRVInterpolateAtMarkerKind`'s own comment) resolves
        // its own `Interpolant` operand (argument 0) exactly like an
        // ordinary load's pointer operand, then decomposes into one real
        // `feme.stage.interpolate.at.*` call per component via
        // `interpolateStageIOValue` -- the pull-model-interpolation
        // counterpart of the `LoadInst` case above.
        std::optional<StageOpKind> Kind = getSPIRVInterpolateAtMarkerKind(*CI);
        if (!Kind)
          continue;
        Value *Ptr = CI->getArgOperand(0);
        std::optional<StageIOAccess> Access = resolveStageIOAccess(
            B, Ptr, CI->getType(), DL, ElementIDs, OutputGlobalSet, Stage);
        if (!Access)
          continue;
        // (Roadmap L138) See the load-side mirror of this above -- an
        // `Interpolant` that is itself an array (e.g. `in vec2 v[2];`)
        // needs its accessed row threaded through exactly like an
        // ordinary load's `Row` operand, or every `InterpolateAt*` call
        // silently reads row 0 regardless of which array element the
        // source SPIR-V op actually indexed.
        Value *Row = Access->Row ? Access->Row : B.getInt32(0);
        // (Roadmap L94(h)) See the load-side mirror of this above.
        Value *Component = Access->Component
                               ? Access->Component
                               : B.getInt32(resolveElementBaseComponent(
                                     Sig, Access->ElementIDs));
        Value *ExtraOperand0 = nullptr;
        Value *ExtraOperand1 = nullptr;
        if (*Kind == StageOpKind::InterpolateAtSample) {
          ExtraOperand0 = CI->getArgOperand(1);
        } else if (*Kind == StageOpKind::InterpolateAtOffset) {
          ExtraOperand0 = CI->getArgOperand(1);
          ExtraOperand1 = CI->getArgOperand(2);
        }
        // `Interpolant` is always a single scalar/vector-typed Input
        // variable (never an interface-block member), so it always
        // resolves to exactly one ElementID -- see
        // `interpolateStageIOValue`'s own comment for why no
        // `loadStageIOBlockValue`-style multi-member fan-out is needed
        // here.
        Value *New = interpolateStageIOValue(
            B, CI->getType(), *Kind, Access->ElementIDs[0], Row, Component,
            ExtraOperand0, ExtraOperand1, CI->getName());
        CI->replaceAllUsesWith(New);
        CI->eraseFromParent();
        EraseIfNowDead(Ptr);
        Changed = true;
      }
    }

    // Now that the outer loop above has finished walking every instruction
    // in `Fn` (so no cached "next" iterator can still be pointing at one of
    // these), it is safe to actually erase the `AtomicCmpXchgInst`
    // `ExtractValueInst` users deferred above -- see `DeadExtractValues`'s
    // own comment for why erasing them any earlier is not.
    for (Instruction *EV : DeadExtractValues)
      EV->eraseFromParent();

    // (Roadmap H115/H117/H118) A `GetElementPtrInst` addressing a stage-IO
    // global that never had a load/store consumer at all -- e.g. a real
    // compiled tessellation-control shader's own dead per-invocation address
    // computation into a `Block` member on some unreachable-in-practice (but
    // not dead-code-eliminated by the SPIR-V producer) control-flow path --
    // is never visited by the loop above (which only ever calls
    // `EraseIfNowDead` on a load/store's own pointer operand immediately
    // after successfully rewriting that exact load/store), so it survives
    // as a genuinely unused instruction that still references the same
    // never-actually-defined SPIR-V-derived global at JIT-link time,
    // surfacing as a raw `"Symbols not found: [ spirv_varN ]"` link failure
    // with no compile-time diagnostic at all -- exactly the shape a real
    // `dEQP-VK.tessellation.user_defined_io.per_patch_block` (and sibling
    // `per_patch_block_array`/`per_vertex_block`) case's own array-of-struct
    // `Block` member compiled into. Sweep once more for any such GEP left
    // with no uses at all once every load/store above has been rewritten.
    for (Instruction &I : llvm::make_early_inc_range(instructions(Fn))) {
      auto *GEP = dyn_cast<GetElementPtrInst>(&I);
      if (!GEP || !GEP->use_empty())
        continue;
      unsigned AddrSpace = 0;
      if (isSPIRVStageIOGlobal(
              dyn_cast<GlobalVariable>(GEP->getPointerOperand()), AddrSpace)) {
        GEP->eraseFromParent();
        Changed = true;
      }
    }

    // Every read-back load above still points at its own leaf's shadow
    // alloca; `PromoteMemToReg` resolves each to the dominance-correct
    // reaching store now that every instruction has been rewritten,
    // inserting a `phi` for any real control-flow join the source's own
    // read-modify-write straddles (e.g. `gl_Position.y += 1.0f` guarded by an
    // `if`) -- exactly the SSA construction a compiler's own `mem2reg` does
    // for a local variable, which a linear "last stored value" scan could
    // not do correctly in general.
    if (!ShadowValues.empty()) {
      DominatorTree DT(*Fn);
      SmallVector<AllocaInst *, 8> Allocas = ShadowValues.takeAllocas();
      PromoteMemToReg(
          SmallVector<Instruction *, 8>(Allocas.begin(), Allocas.end()), DT);
      Changed = true;
    }
  }

  Changed |= rewriteSPIRVDiscardAndDerivativeIntrinsics(F);

  return Changed;
}

bool canonicalizeSPIRVHullStage(Function &F) {
  if (!usesSPIRVStageIO(F))
    return false;
  Function *PatchConstantPhase = nullptr;
  if (!splitTessellationControlEntry(F, PatchConstantPhase))
    return false;
  bool Changed = canonicalizeSPIRVStage(F, ShaderStage::Hull,
                                        SPIRVCanonicalPhase::HullControlPoint);
  if (PatchConstantPhase)
    Changed |= canonicalizeSPIRVStage(*PatchConstantPhase, ShaderStage::Hull,
                                      SPIRVCanonicalPhase::HullPatchConstant);
  return Changed || PatchConstantPhase;
}

} // namespace

PreservedAnalyses CanonicalizeStagePass::run(Module &M,
                                             ModuleAnalysisManager &AM) {
  bool Changed = false;
  SmallVector<Function *, 16> WorkList;
  for (Function &F : M)
    WorkList.push_back(&F);

  // (Roadmap L484) Snapshotted once, before canonicalizing *any* entry
  // below -- see `canonicalizeSPIRVStage`'s own "never-read/never-
  // written varying" fallback comment for why a *live* `use_empty()`
  // re-query there is wrong for a module holding more than one
  // recognized-stage entry point (`createCombinedModule`'s single,
  // multi-entry-point `module.same_module*` shape): canonicalizing an
  // earlier entry in this same loop (e.g. vertex) rewrites its own
  // loads/stores away, which would make its own stage-IO globals look
  // just as "never touched" to a later sibling entry (e.g. fragment) as
  // a genuinely dead varying the earlier entry never touched to begin
  // with. Querying this frozen-at-the-top snapshot instead tells the two
  // apart correctly either way.
  DenseSet<GlobalVariable *> OriginallyUnusedGlobals;
  for (GlobalVariable &GV : M.globals())
    if (GV.use_empty())
      OriginallyUnusedGlobals.insert(&GV);

  for (Function *F : WorkList) {
    std::optional<ShaderStage> Stage = getShaderStage(*F);
    if (!Stage ||
        (*Stage != ShaderStage::Vertex && *Stage != ShaderStage::Fragment &&
         *Stage != ShaderStage::Hull && *Stage != ShaderStage::Domain &&
         *Stage != ShaderStage::Geometry && *Stage != ShaderStage::Mesh &&
         *Stage != ShaderStage::Amplification &&
         *Stage != ShaderStage::Compute)) {
      // Not a recognized shader-stage entry point -- most commonly a
      // GLSL/glslang-sourced helper function a real entry point calls
      // (rather than has inlined into it, unlike `dxc`'s own HLSL/DXIL
      // output, which always fully inlines helpers before this pipeline
      // ever sees it -- see `feme::cpu::InlineHelperFunctionsPass`'s own
      // header comment for that difference, and roadmap H101a for the
      // bug this exact gap caused: a helper function's own
      // `llvm.spv.discard`, reached only via a function call, was never
      // rewritten at all, since this loop skipped straight past it,
      // leaving the raw, un-legalized intrinsic to survive
      // `InlineHelperFunctionsPass`'s later inlining and reach
      // instruction selection unconverted). This rewrite needs no
      // stage-IO/signature context (see
      // `rewriteSPIRVDiscardAndDerivativeIntrinsics`'s own comment), so
      // it is correct and safe to run on any non-declaration function,
      // recognized entry point or not.
      if (!F->isDeclaration())
        Changed |= rewriteSPIRVDiscardAndDerivativeIntrinsics(*F);
      continue;
    }

    // (roadmap L69) `ShaderStage::Compute` joins this list so a compute
    // entry's own `llvm.spv.ddx`/`.ddy`/discard/quad-read intrinsics get
    // the same `feme.stage.derivative.*`/`feme.stage.discard`/... rewrite
    // below that every other stage already gets -- previously, a compute
    // entry using `VK_KHR_compute_shader_derivatives` (`dFdx`/`dFdy`, or
    // any implicit-LOD `texture()` call that needs one internally) left
    // its raw `llvm.spv.ddx`/`.ddy` calls unconverted, which nothing later
    // in this CPU target's own pipeline (`feme::cpu::SIMDizePass`/
    // `WaveLowering.cpp`) recognizes, since both only ever look for the
    // canonical `feme.stage.derivative.*` call this rewrite produces --
    // the actual cause of `vkCreateComputePipelines` failing outright on
    // any such shader, not a gap in the derivative math itself (see
    // `WaveLowering.cpp`'s `lowerDerivative`, which is already stage-
    // agnostic). A compute entry has no stage-IO globals of its own
    // (`InputGlobals`/`OutputGlobals` below are always empty for one), so
    // every other branch this loop takes for a "real" graphics stage
    // simply never fires for it; only the signature-independent discard/
    // derivative/quad-read/helper-lane rewrite at the bottom of
    // `canonicalizeSPIRVStage` applies.
    //
    // An absent signature (e.g. a hand-written test exercising only the
    // signature-independent rewrites below) is treated as an empty one:
    // `loadInput`/`storeOutput` then simply fail to resolve (left
    // unmodified, for `feme::graphics::ValidateStagePass` to diagnose),
    // while discard/derivative/quad-read/helper-lane rewriting -- which
    // needs no signature at all -- still proceeds.
    EntrySignature Sig = dxil::getEntrySignature(*F).value_or(EntrySignature{});
    if (*Stage == ShaderStage::Vertex || *Stage == ShaderStage::Fragment ||
        *Stage == ShaderStage::Geometry || *Stage == ShaderStage::Hull ||
        *Stage == ShaderStage::Domain || *Stage == ShaderStage::Mesh ||
        *Stage == ShaderStage::Amplification) {
      // DXIL MS/AS payloads become task payload ops before DispatchMesh
      // drops its payload operand.
      if (*Stage == ShaderStage::Mesh || *Stage == ShaderStage::Amplification)
        Changed |= canonicalizeDXILPayload(*F, *Stage);
      Changed |= canonicalizeDXILStage(*F, Sig, *Stage);
    } else if (*Stage == ShaderStage::Compute) {
      Changed |= canonicalizeDXILDerivatives(*F);
      Changed |= canonicalizeDXILQuadReads(*F);
    }
    if (*Stage == ShaderStage::Hull)
      Changed |= canonicalizeSPIRVHullStage(*F);
    else
      Changed |= canonicalizeSPIRVStage(*F, *Stage,
                                        SPIRVCanonicalPhase::Ordinary,
                                        OriginallyUnusedGlobals);
  }
  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}
