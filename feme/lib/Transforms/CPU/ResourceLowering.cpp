//===- ResourceLowering.cpp - CPU target resource canonicalization -------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Transforms/CPU/ResourceLowering.h"

#include "feme/Core/ShaderStage.h"
#include "feme/Transforms/CPU/ImageCalls.h"
#include "feme/Transforms/CPU/LinAlgLowering.h"
#include "feme/Transforms/CPU/ResourceCalls.h"
#include "feme/Transforms/CPU/RootConstantLowering.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/DXILResource.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/IntrinsicsDirectX.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/VersionTuple.h"

#include <array>
#include <optional>

using namespace llvm;
using namespace feme::cpu;

namespace {

/// The buffer kinds this pass canonicalizes, distinguished by the
/// `target("dx.")` handle type's name (see the header comment for the
/// kinds this milestone doesn't yet cover).
enum class Family { Typed, Raw, Constant };

/// One `llvm.dx.resource.handlefromheap` call this pass will rewrite,
/// together with everything needed to rewrite its accesses.
struct HandleInfo {
  CallInst *Handle;
  Family Kind;
  /// The stride (in bytes) of a `Raw`-family structured buffer's element, or
  /// 0 for an unstructured `ByteAddressBuffer`. Constant buffers use the
  /// declared element byte size instead. Unused for `Typed`.
  uint64_t Stride = 0;
};

/// Returns the intrinsic ID of the call \p V is, or `not_intrinsic`.
Intrinsic::ID getIntrinsicID(const Value *V) {
  const auto *CI = dyn_cast<CallInst>(V);
  const Function *Callee = CI ? CI->getCalledFunction() : nullptr;
  return Callee ? Callee->getIntrinsicID() : Intrinsic::not_intrinsic;
}

/// Checks that every use of \p Handle is a typed- or raw-buffer access this
/// pass knows how to rewrite (see `hasOnlySupportedUses` in
/// feme::amdgpu::ResourceLoweringPass for the analogous check on the
/// register-bound side): a load's result must only be consumed by
/// `extractvalue`, since the raised intrinsic returns a `{value, checkbit}`
/// pair with no canonical-call counterpart of its own (the canonical load
/// always succeeds, reporting an out-of-bounds access as a zero result
/// instead -- see "Bounds checking"); a store's resource operand must be
/// \p Handle itself, not its stored value.

/// Returns whether \p RMW is a shape `lowerAtomicAccess` below knows how to
/// rewrite into a canonical `feme.cpu.resource.atomic.*` call: a scalar
/// `i32` value directly against \p Ptr (never a further-indirected
/// pointer), using one of the opcodes every `createAtomicXxxRaw`/
/// `createAtomicXxxTyped` builder pair covers -- mirrors
/// `hasOnlySupportedPointerUses`'s identical `AtomicRMWInst` check in
/// `SPIRVResourceLowering.cpp` (this file's SPIR-V-origin counterpart,
/// whose already-proven atomic support this reuses almost verbatim; see
/// that file's own doc for why no ordering/syncscope check is needed --
/// the CPU runtime's own locking discipline does not distinguish them).
bool isSupportedAtomicRMW(const AtomicRMWInst &RMW, const Value &Ptr,
                          bool AllowI64) {
  Type *Ty = RMW.getValOperand()->getType();
  if (RMW.getPointerOperand() != &Ptr ||
      !(Ty->isIntegerTy(32) || (AllowI64 && Ty->isIntegerTy(64))))
    return false;
  switch (RMW.getOperation()) {
  case AtomicRMWInst::Add:
  case AtomicRMWInst::Sub:
  case AtomicRMWInst::And:
  case AtomicRMWInst::Or:
  case AtomicRMWInst::Xor:
  case AtomicRMWInst::Max:
  case AtomicRMWInst::Min:
  case AtomicRMWInst::UMax:
  case AtomicRMWInst::UMin:
  case AtomicRMWInst::Xchg:
    return true;
  default:
    return false;
  }
}

/// Returns whether \p CmpXchg is a shape `lowerAtomicAccess` below knows
/// how to rewrite into a canonical `feme.cpu.resource.atomic.
/// compare_exchange.*` call: a scalar `i32` comparator directly against
/// \p Ptr, whose result is read only through a single `extractvalue ...,
/// 0` picking out the original value -- `raiseAtomicCompareExchange`
/// (OpRaising.cpp) already synthesizes exactly that one extract for every
/// raised `dx.op.atomicCompareExchange` call, so this never needs to
/// reject any other shape in practice, but the check stays defensive
/// (mirroring `hasOnlySupportedPointerUses`'s identical `AtomicCmpXchgInst`
/// check in `SPIRVResourceLowering.cpp`) in case a future IR producer
/// constructs this same `getpointer`+`cmpxchg` shape some other way.
bool isSupportedAtomicCmpXchg(const AtomicCmpXchgInst &CmpXchg,
                              const Value &Ptr, bool AllowI64) {
  Type *Ty = CmpXchg.getCompareOperand()->getType();
  if (CmpXchg.getPointerOperand() != &Ptr ||
      !(Ty->isIntegerTy(32) || (AllowI64 && Ty->isIntegerTy(64))))
    return false;
  for (const User *U : CmpXchg.users()) {
    const auto *EV = dyn_cast<ExtractValueInst>(U);
    if (!EV || EV->getIndices() != ArrayRef<unsigned>{0})
      return false;
  }
  return true;
}

/// Returns whether every use of a raised `llvm.dx.resource.getpointer` call
/// \p GetPtr (an atomic access's own address, see `raiseAtomicBinOp` in
/// OpRaising.cpp) is a shape `lowerAtomicAccess` below can rewrite: either
/// a supported `atomicrmw`/`cmpxchg` directly on \p GetPtr's result (the
/// common, scalar-element-type case -- a `RWStructuredBuffer<uint>`/
/// `RWByteAddressBuffer`'s whole-element `InterlockedAdd`/
/// `InterlockedCompareExchange`), or a single byte-level `getelementptr`
/// off it (a genuine `StructuredBuffer`'s own intra-element byte offset,
/// see `raiseAtomicBinOp`'s own doc) whose sole user is, in turn, a
/// supported `atomicrmw`/`cmpxchg`.
bool hasOnlySupportedAtomicUses(const CallInst &GetPtr, bool AllowI64) {
  auto IsSupportedAtomic = [AllowI64](const User &U, const Value &Ptr) {
    if (const auto *RMW = dyn_cast<AtomicRMWInst>(&U))
      return isSupportedAtomicRMW(*RMW, Ptr, AllowI64);
    if (const auto *CmpXchg = dyn_cast<AtomicCmpXchgInst>(&U))
      return isSupportedAtomicCmpXchg(*CmpXchg, Ptr, AllowI64);
    return false;
  };

  for (const User *U : GetPtr.users()) {
    if (isa<AtomicRMWInst>(U) || isa<AtomicCmpXchgInst>(U)) {
      if (!IsSupportedAtomic(*U, GetPtr))
        return false;
      continue;
    }
    const auto *GEP = dyn_cast<GetElementPtrInst>(U);
    if (!GEP || GEP->getPointerOperand() != &GetPtr ||
        !GEP->getSourceElementType()->isIntegerTy(8) ||
        GEP->getNumIndices() != 1 || !GEP->hasOneUser())
      return false;
    const User *GEPUser = *GEP->user_begin();
    if (!isa<AtomicRMWInst>(GEPUser) && !isa<AtomicCmpXchgInst>(GEPUser))
      return false;
    if (!IsSupportedAtomic(*GEPUser, *GEP))
      return false;
  }
  return true;
}

bool hasOnlySupportedUses(const CallInst &Handle, Family Kind) {
  Intrinsic::ID LoadID = Kind == Family::Typed
                             ? Intrinsic::dx_resource_load_typedbuffer
                             : Intrinsic::dx_resource_load_rawbuffer;
  Intrinsic::ID StoreID = Kind == Family::Typed
                              ? Intrinsic::dx_resource_store_typedbuffer
                              : Intrinsic::dx_resource_store_rawbuffer;

  for (const User *U : Handle.users()) {
    const auto *CI = dyn_cast<CallInst>(U);
    if (!CI)
      return false;
    if (isRaisedLinAlgCall(*CI)) {
      if (Kind != Family::Raw)
        return false;
      continue;
    }
    Intrinsic::ID ID = getIntrinsicID(CI);
    if (ID == Intrinsic::dx_resource_updatecounter) {
      auto *RawType = dyn_cast<dxil::RawBufferExtType>(Handle.getType());
      auto *Delta = dyn_cast<ConstantInt>(CI->getArgOperand(1));
      if (Kind != Family::Raw || !RawType || !RawType->isWriteable() ||
          CI->getArgOperand(0) != &Handle || !Delta ||
          (!Delta->isOne() && !Delta->isMinusOne()))
        return false;
      continue;
    }
    if (ID == Intrinsic::dx_resource_getdimensions_x) {
      if (CI->getArgOperand(0) != &Handle)
        return false;
      if (Kind == Family::Raw) {
        auto *RawType = dyn_cast<dxil::RawBufferExtType>(Handle.getType());
        if (!RawType)
          return false;
        Type *ElemTy = RawType->getTypeParameter(0);
        if (!ElemTy->isSized())
          return false;
        TypeSize Size =
            Handle.getModule()->getDataLayout().getTypeStoreSize(ElemTy);
        if (Size.isScalable() || Size.getFixedValue() == 0 ||
            Size.getFixedValue() > 0xffffffffULL)
          return false;
      }
      continue;
    }
    if (ID == StoreID) {
      if (CI->getArgOperand(0) != &Handle)
        return false;
      continue;
    }
    if (ID == Intrinsic::dx_resource_getpointer) {
      if (CI->getArgOperand(0) != &Handle ||
          !hasOnlySupportedAtomicUses(*CI, Kind != Family::Constant))
        return false;
      continue;
    }
    if (ID != LoadID)
      return false;
    for (const User *LoadUser : CI->users())
      if (!isa<ExtractValueInst>(LoadUser))
        return false;
  }
  return true;
}

/// Classifies \p Handle's resource kind from its `target("dx.")` handle
/// type, returning `std::nullopt` for a kind this pass doesn't canonicalize
/// (see the header comment): anything
/// `feme::dxil::OpRaisingPass` doesn't reconstruct a `handlefromheap` for in
/// the first place (textures, samplers).
std::optional<HandleInfo> classifyHandle(CallInst &Handle,
                                         const DataLayout &DL) {
  auto *HandleTy = dyn_cast<TargetExtType>(Handle.getType());
  if (!HandleTy)
    return std::nullopt;

  if (auto Size = getCBufferAccessExtent(HandleTy)) {
    if (!collectCBufferRowLoads(Handle))
      return std::nullopt;
    return HandleInfo{&Handle, Family::Constant, *Size};
  }

  if (HandleTy->getName() == "dx.TypedBuffer") {
    if (!hasOnlySupportedUses(Handle, Family::Typed))
      return std::nullopt;
    return HandleInfo{&Handle, Family::Typed, /*Stride=*/0};
  }

  if (HandleTy->getName() == "dx.RawBuffer") {
    if (!hasOnlySupportedUses(Handle, Family::Raw))
      return std::nullopt;
    // An unstructured `ByteAddressBuffer` always carries a literal `i8`
    // element type parameter (see `raiseResourceHandleFromHeap` in
    // OpRaising.cpp); a `StructuredBuffer`'s is instead an opaque
    // size/alignment placeholder whose store size is never 1 byte as a
    // scalar `i8` (it is at minimum a single-element `[1 x i8]` array, a
    // distinct type) -- so the two are unambiguous to tell apart.
    Type *ElemTy = HandleTy->getTypeParameter(0);
    uint64_t Stride = ElemTy->isIntegerTy(8) ? 0 : DL.getTypeStoreSize(ElemTy);
    return HandleInfo{&Handle, Family::Raw, Stride};
  }

  return std::nullopt; // Textures and samplers use the separate image path.
}

/// Returns whether \p HandleTy is one of the texture/sampler handle kinds
/// `feme::dxil::OpRaisingPass` reconstructs (see Design.md's "Decision:
/// texture and sampler handle kinds") but this file's buffer-oriented
/// `classifyHandle` does not classify: these are not "unsupported" in the
/// sense that bails a function's buffer lowering entirely, since
/// `lowerImageAccesses` (roadmap R30) handles their accesses in a separate
/// pass over the same function.
bool isImageOrSamplerHandleType(const TargetExtType &HandleTy) {
  StringRef Name = HandleTy.getName();
  return Name == "dx.Texture" || Name == "dx.MSTexture" ||
         Name == "dx.FeedbackTexture" || Name == "dx.Sampler";
}

/// Collects every `handlefromheap` call \p F contains that this pass can
/// rewrite, or `std::nullopt` if any of them uses a resource kind or access
/// pattern it cannot model -- in which case \p F is left entirely
/// unmodified rather than partially rewritten (see the header comment).
/// Texture/sampler handles are skipped here (neither collected nor cause a
/// bail): they are `lowerImageAccesses`'s concern, not this buffer-oriented
/// collection's.
std::optional<SmallVector<HandleInfo, 4>> collectHandles(Function &F) {
  const DataLayout &DL = F.getDataLayout();
  SmallVector<HandleInfo, 4> Handles;
  for (Instruction &I : instructions(F)) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (!CI || getIntrinsicID(CI) != Intrinsic::dx_resource_handlefromheap)
      continue;
    if (auto *HandleTy = dyn_cast<TargetExtType>(CI->getType()))
      if (isImageOrSamplerHandleType(*HandleTy))
        continue;
    std::optional<HandleInfo> Info = classifyHandle(*CI, DL);
    if (!Info)
      return std::nullopt;
    Handles.push_back(*Info);
  }
  return Handles;
}

/// Builds \p F's replacement: the same function with the eight trailing
/// resource/root-constant/image ABI parameters "Lowering" describes
/// appended (roadmap R30 added the trailing `image_heap`/
/// `image_heap_count` pair to the original six), in that order. The body
/// is moved across (not cloned), so every instruction -- including the
/// handles `collectHandles` already found -- stays valid and belongs to
/// the new function afterwards, exactly as
/// feme::amdgpu::ResourceLoweringPass's `addBindingArguments` does for its
/// own (differently-shaped) parameter list.
Function *addResourceEnvParams(Function &F, ResourceCallEnv &Env) {
  LLVMContext &Ctx = F.getContext();
  Type *PtrTy = PointerType::get(Ctx, 0);
  Type *I32Ty = Type::getInt32Ty(Ctx);

  SmallVector<Type *, 8> ParamTypes(F.getFunctionType()->params());
  ParamTypes.append({PtrTy, I32Ty, PtrTy, I32Ty, PtrTy, I32Ty, PtrTy, I32Ty});

  FunctionType *NewTy = FunctionType::get(F.getReturnType(), ParamTypes,
                                          F.getFunctionType()->isVarArg());
  Function *NewF = Function::Create(NewTy, F.getLinkage(), F.getAddressSpace(),
                                    "", F.getParent());
  NewF->copyAttributesFrom(&F);
  // GlobalObject::copyAttributesFrom() does not copy function-attached
  // metadata (e.g. !feme.signature attached by CanonicalizeStagePass); do
  // that explicitly so stage reflection metadata survives resource-env
  // parameter injection. See the identical fix in SPIRVResourceLowering.cpp
  // (roadmap H3a).
  NewF->copyMetadata(&F, /*Offset=*/0);
  NewF->setComdat(F.getComdat());
  NewF->splice(NewF->begin(), &F);

  for (auto [OldArg, NewArg] : llvm::zip(F.args(), NewF->args())) {
    NewArg.takeName(&OldArg);
    OldArg.replaceAllUsesWith(&NewArg);
  }

  auto ArgIt = NewF->arg_begin() + F.arg_size();
  Env.ResourceHeap = &*ArgIt++;
  Env.ResourceHeap->setName("resource_heap");
  Env.ResourceHeapCount = &*ArgIt++;
  Env.ResourceHeapCount->setName("resource_heap_count");
  Env.SamplerHeap = &*ArgIt++;
  Env.SamplerHeap->setName("sampler_heap");
  Env.SamplerHeapCount = &*ArgIt++;
  Env.SamplerHeapCount->setName("sampler_heap_count");
  Env.RootConstants = &*ArgIt++;
  Env.RootConstants->setName("root_constants");
  Env.RootConstantSize = &*ArgIt++;
  Env.RootConstantSize->setName("root_constant_size");
  Env.ImageHeap = &*ArgIt++;
  Env.ImageHeap->setName("image_heap");
  Env.ImageHeapCount = &*ArgIt++;
  Env.ImageHeapCount->setName("image_heap_count");

  NewF->takeName(&F);
  F.replaceAllUsesWith(NewF);
  F.eraseFromParent();
  return NewF;
}

/// Replaces every `extractvalue` reading the raised load's `{value,
/// checkbit}` result with \p Loaded (field 0) or `true` (field 1): the
/// canonical call has no checkbit of its own because it never fails to
/// produce a result -- an out-of-bounds access reads as zero instead (see
/// "Bounds checking" in feme/docs/FeMeCPUDesign.md).
void replaceLoadResultUses(CallInst &Access, Value *Loaded) {
  for (User *U : llvm::make_early_inc_range(Access.users())) {
    auto *EV = cast<ExtractValueInst>(U);
    Value *Replacement =
        EV->getIndices()[0] == 0
            ? Loaded
            : cast<Value>(ConstantInt::getTrue(EV->getContext()));
    EV->replaceAllUsesWith(Replacement);
    EV->eraseFromParent();
  }
}

Value *narrowTexelResult(IRBuilder<> &Builder, Value *Loaded, Type *ResultTy) {
  if (Loaded->getType() == ResultTy)
    return Loaded;
  if (auto *VecTy = dyn_cast<FixedVectorType>(ResultTy)) {
    SmallVector<int, 4> Components;
    for (unsigned I = 0; I < VecTy->getNumElements(); ++I)
      Components.push_back(I);
    return Builder.CreateShuffleVector(Loaded, Components);
  }
  return Builder.CreateExtractElement(Loaded, uint64_t{0});
}

/// Builds the canonical `feme.cpu.resource.atomic.*` call matching \p Op,
/// dispatching to the `Raw` or `Typed` builder pair (roadmap H8x/H8w
/// respectively) based on \p Kind -- every `createAtomicXxxRaw`/
/// `createAtomicXxxTyped` builder shares the same
/// `(Builder, Env, DescriptorIndex, Offset, Val, Mask, Name)` signature, so
/// only the callee differs between the two families. Mirrors
/// `lowerRawPointerUses`'s identical `AtomicRMWInst` switch in
/// `SPIRVResourceLowering.cpp`.
CallInst *createAtomicCall(IRBuilderBase &Builder, const ResourceCallEnv &Env,
                           Value *DescriptorIndex, Value *Offset, Value *Val,
                           Value *Mask, AtomicRMWInst::BinOp Op, Family Kind,
                           const Twine &Name) {
  bool IsTyped = Kind == Family::Typed;
  switch (Op) {
  case AtomicRMWInst::Add:
    return IsTyped ? createAtomicAddTyped(Builder, Env, DescriptorIndex,
                                         Offset, Val, Mask, Name)
                  : createAtomicAddRaw(Builder, Env, DescriptorIndex, Offset,
                                       Val, Mask, Name);
  case AtomicRMWInst::Sub:
    return IsTyped ? createAtomicSubTyped(Builder, Env, DescriptorIndex,
                                         Offset, Val, Mask, Name)
                  : createAtomicSubRaw(Builder, Env, DescriptorIndex, Offset,
                                       Val, Mask, Name);
  case AtomicRMWInst::And:
    return IsTyped ? createAtomicAndTyped(Builder, Env, DescriptorIndex,
                                         Offset, Val, Mask, Name)
                  : createAtomicAndRaw(Builder, Env, DescriptorIndex, Offset,
                                       Val, Mask, Name);
  case AtomicRMWInst::Or:
    return IsTyped ? createAtomicOrTyped(Builder, Env, DescriptorIndex,
                                        Offset, Val, Mask, Name)
                  : createAtomicOrRaw(Builder, Env, DescriptorIndex, Offset,
                                      Val, Mask, Name);
  case AtomicRMWInst::Xor:
    return IsTyped ? createAtomicXorTyped(Builder, Env, DescriptorIndex,
                                         Offset, Val, Mask, Name)
                  : createAtomicXorRaw(Builder, Env, DescriptorIndex, Offset,
                                       Val, Mask, Name);
  case AtomicRMWInst::Max:
    return IsTyped ? createAtomicSMaxTyped(Builder, Env, DescriptorIndex,
                                          Offset, Val, Mask, Name)
                  : createAtomicSMaxRaw(Builder, Env, DescriptorIndex, Offset,
                                        Val, Mask, Name);
  case AtomicRMWInst::Min:
    return IsTyped ? createAtomicSMinTyped(Builder, Env, DescriptorIndex,
                                          Offset, Val, Mask, Name)
                  : createAtomicSMinRaw(Builder, Env, DescriptorIndex, Offset,
                                        Val, Mask, Name);
  case AtomicRMWInst::UMax:
    return IsTyped ? createAtomicUMaxTyped(Builder, Env, DescriptorIndex,
                                          Offset, Val, Mask, Name)
                  : createAtomicUMaxRaw(Builder, Env, DescriptorIndex, Offset,
                                        Val, Mask, Name);
  case AtomicRMWInst::UMin:
    return IsTyped ? createAtomicUMinTyped(Builder, Env, DescriptorIndex,
                                          Offset, Val, Mask, Name)
                  : createAtomicUMinRaw(Builder, Env, DescriptorIndex, Offset,
                                        Val, Mask, Name);
  case AtomicRMWInst::Xchg:
    return IsTyped ? createAtomicExchangeTyped(Builder, Env, DescriptorIndex,
                                              Offset, Val, Mask, Name)
                  : createAtomicExchangeRaw(Builder, Env, DescriptorIndex,
                                            Offset, Val, Mask, Name);
  default:
    llvm_unreachable(
        "hasOnlySupportedAtomicUses only accepts the RMW kinds handled "
        "above");
  }
}

/// Builds the canonical `feme.cpu.resource.atomic.compare_exchange.*` call,
/// dispatching to the `Raw` or `Typed` builder based on \p Kind -- the
/// `cmpxchg` counterpart to `createAtomicCall` above.
CallInst *createAtomicCompareExchangeCall(IRBuilderBase &Builder,
                                          const ResourceCallEnv &Env,
                                          Value *DescriptorIndex,
                                          Value *Offset, Value *Comparator,
                                          Value *Val, Value *Mask,
                                          Family Kind, const Twine &Name) {
  return Kind == Family::Typed
             ? createAtomicCompareExchangeTyped(Builder, Env, DescriptorIndex,
                                               Offset, Comparator, Val, Mask,
                                               Name)
             : createAtomicCompareExchangeRaw(Builder, Env, DescriptorIndex,
                                             Offset, Comparator, Val, Mask,
                                             Name);
}

/// Rewrites every `atomicrmw`/`cmpxchg` reachable from a raised
/// `llvm.dx.resource.getpointer` call \p GetPtr (an atomic access's own
/// address, see `raiseAtomicBinOp`/`raiseAtomicCompareExchange` in
/// OpRaising.cpp) into the corresponding canonical `feme.cpu.resource.
/// atomic.*` call, erasing \p GetPtr (and any intervening byte-offset
/// `getelementptr`, see`hasOnlySupportedAtomicUses`'s own doc) once every
/// use is rewritten. \p ElementIndex is \p GetPtr's own index argument,
/// already converted to \p Info.Kind's own addressing convention (a
/// `Typed` element index, or a `Raw` byte offset -- see `lowerAccesses`'s
/// own `Offset` computation, whose result this reuses unchanged for the
/// non-struct common case).
void lowerAtomicAccess(CallInst &GetPtr, const HandleInfo &Info,
                      const ResourceCallEnv &Env, Value *DescriptorIndex,
                      Value *ElementIndex) {
  LLVMContext &Ctx = GetPtr.getContext();
  Type *I64Ty = Type::getInt64Ty(Ctx);
  Value *Mask = ConstantInt::getTrue(Ctx);

  auto RewriteRMW = [&](AtomicRMWInst &RMW, Value *Offset) {
    IRBuilder<> Builder(&RMW);
    CallInst *Old =
        createAtomicCall(Builder, Env, DescriptorIndex, Offset,
                         RMW.getValOperand(), Mask, RMW.getOperation(),
                         Info.Kind, RMW.getName());
    RMW.replaceAllUsesWith(Old);
    RMW.eraseFromParent();
  };

  // `isSupportedAtomicCmpXchg` already guaranteed every user of `CmpXchg`
  // is an `extractvalue ..., 0` picking out the original value -- replace
  // each with the new call directly, since the call's own result *is*
  // that original value (unlike `llvm.cmpxchg`, no `{i32, i1}` struct to
  // extract from). Mirrors `lowerRawPointerUses`'s identical
  // `AtomicCmpXchgInst` handling in `SPIRVResourceLowering.cpp`.
  auto RewriteCmpXchg = [&](AtomicCmpXchgInst &CmpXchg, Value *Offset) {
    IRBuilder<> Builder(&CmpXchg);
    CallInst *Old = createAtomicCompareExchangeCall(
        Builder, Env, DescriptorIndex, Offset, CmpXchg.getCompareOperand(),
        CmpXchg.getNewValOperand(), Mask, Info.Kind, CmpXchg.getName());
    for (User *EU : llvm::make_early_inc_range(CmpXchg.users())) {
      auto *EV = cast<ExtractValueInst>(EU);
      EV->replaceAllUsesWith(Old);
      EV->eraseFromParent();
    }
    CmpXchg.eraseFromParent();
  };

  // Computes the byte-offset-adjusted `Offset` for a `getpointer` user
  // reached through an intervening byte-offset `getelementptr` \p GEP (a
  // genuine `StructuredBuffer`'s own intra-element offset), building the
  // arithmetic right before \p AtomicUser so the inserted instructions
  // dominate it regardless of which lambda below consumes the result.
  auto OffsetForGEP = [&](GetElementPtrInst &GEP, Instruction &AtomicUser) {
    IRBuilder<> OffsetBuilder(&AtomicUser);
    Value *ByteOffset = OffsetBuilder.CreateZExt(GEP.getOperand(1), I64Ty);
    return OffsetBuilder.CreateAdd(ElementIndex, ByteOffset);
  };

  for (User *U : llvm::make_early_inc_range(GetPtr.users())) {
    if (auto *RMW = dyn_cast<AtomicRMWInst>(U)) {
      RewriteRMW(*RMW, ElementIndex);
      continue;
    }
    if (auto *CmpXchg = dyn_cast<AtomicCmpXchgInst>(U)) {
      RewriteCmpXchg(*CmpXchg, ElementIndex);
      continue;
    }
    auto *GEP = cast<GetElementPtrInst>(U);
    User *GEPUser = *GEP->user_begin();
    if (auto *RMW = dyn_cast<AtomicRMWInst>(GEPUser)) {
      RewriteRMW(*RMW, OffsetForGEP(*GEP, *RMW));
    } else {
      auto *CmpXchg = cast<AtomicCmpXchgInst>(GEPUser);
      RewriteCmpXchg(*CmpXchg, OffsetForGEP(*GEP, *CmpXchg));
    }
    GEP->eraseFromParent();
  }
  GetPtr.eraseFromParent();
}

/// Rewrites every access through \p Info.Handle into the corresponding
/// canonical `feme.cpu.resource.*` call, using \p Env and \p DescriptorIndex
/// (the heap index the handle was created from).
void lowerAccesses(const HandleInfo &Info, const ResourceCallEnv &Env,
                   Value *DescriptorIndex) {
  LLVMContext &Ctx = Info.Handle->getContext();
  Type *I64Ty = Type::getInt64Ty(Ctx);
  Value *Mask = ConstantInt::getTrue(Ctx);

  if (Info.Kind == Family::Constant) {
    auto Loads = collectCBufferRowLoads(*Info.Handle);
    assert(Loads && "constant-buffer rows were validated before mutation");
    for (const auto &Row : *Loads) {
      IRBuilder<> Builder(Row.Load);
      auto *RowType = cast<StructType>(Row.Load->getType());
      unsigned Count = RowType->getNumElements();
      Type *ComponentType = RowType->getElementType(0);
      Type *LoadType = ComponentType->isDoubleTy() ? I64Ty : ComponentType;
      Value *Offset =
          Builder.CreateMul(Builder.CreateZExt(Row.Row, I64Ty),
                            Builder.getInt64(16), "cbuffer.row_offset");
      Value *Result = PoisonValue::get(RowType);
      for (unsigned I = 0; I < Count; ++I) {
        Value *ComponentOffset =
            Builder.CreateAdd(Offset, Builder.getInt64(I * (16 / Count)));
        Value *End =
            Builder.CreateAdd(ComponentOffset, Builder.getInt64(16 / Count));
        Value *InBounds =
            Builder.CreateICmpULE(End, Builder.getInt64(Info.Stride));
        Value *Loaded = createRawLoad(Builder, Env, DescriptorIndex,
                                      ComponentOffset, InBounds, LoadType);
        if (Loaded->getType() != ComponentType)
          Loaded = Builder.CreateBitCast(Loaded, ComponentType);
        Result = Builder.CreateInsertValue(Result, Loaded, {I});
      }
      Row.Load->replaceAllUsesWith(Result);
      Row.Load->eraseFromParent();
    }
    Info.Handle->eraseFromParent();
    return;
  }

  for (User *U : llvm::make_early_inc_range(Info.Handle->users())) {
    auto *Access = cast<CallInst>(U);
    IRBuilder<> Builder(Access);
    if (isRaisedLinAlgCall(*Access)) {
      lowerLinAlgHandleUses(*Access, Info.Handle, Env.ResourceHeap,
                            Env.ResourceHeapCount, DescriptorIndex);
      continue;
    }
    Intrinsic::ID ID = getIntrinsicID(Access);
    if (ID == Intrinsic::dx_resource_updatecounter) {
      Value *Delta =
          Builder.CreateSExt(Access->getArgOperand(1), Builder.getInt32Ty());
      Value *Result = createAtomicUpdateCounter(Builder, Env, DescriptorIndex,
                                                Delta, Mask, Access->getName());
      Access->replaceAllUsesWith(Result);
      Access->eraseFromParent();
      continue;
    }
    if (ID == Intrinsic::dx_resource_getdimensions_x) {
      Value *Dimensions =
          Info.Kind == Family::Typed
              ? createGetDimensionsTyped(Builder, Env, DescriptorIndex, Mask,
                                         Access->getName())
              : createGetDimensionsRaw(
                    Builder, Env, DescriptorIndex,
                    Builder.getInt64(Info.Stride ? Info.Stride : 1),
                    Builder.getInt64(0), Mask, Access->getName());
      Access->replaceAllUsesWith(Dimensions);
      Access->eraseFromParent();
      continue;
    }
    bool IsStore = ID == Intrinsic::dx_resource_store_typedbuffer ||
                   ID == Intrinsic::dx_resource_store_rawbuffer;

    if (ID == Intrinsic::dx_resource_getpointer) {
      // `getpointer` carries a single index argument (no separate
      // sub-element byte-offset operand the way `load`/`store`'s raw-
      // buffer calls do -- see `raiseAtomicBinOp`'s own doc for why that
      // offset, if any, instead arrives as a `getelementptr`
      // `lowerAtomicAccess` itself resolves): a `Typed` buffer's is
      // already an element index, and a `Raw` buffer's is already an
      // element index needing the same `Stride` multiplication an
      // ordinary access's `ElemIdx` does below (or already a byte address
      // for an unstructured `ByteAddressBuffer`, `Info.Stride == 0`).
      Value *ElemIdx = Builder.CreateZExt(Access->getArgOperand(1), I64Ty);
      Value *ElementIndex =
          Info.Kind == Family::Typed || Info.Stride == 0
              ? ElemIdx
              : Builder.CreateMul(ElemIdx, ConstantInt::get(I64Ty, Info.Stride));
      lowerAtomicAccess(*Access, Info, Env, DescriptorIndex, ElementIndex);
      continue;
    }

    Value *Offset;
    if (Info.Kind == Family::Typed) {
      // The element index is the canonical typed call's own operand; no
      // byte-offset arithmetic is needed (see the literal example in
      // "Lowering").
      Offset = Builder.CreateZExt(Access->getArgOperand(1), I64Ty);
    } else if (Info.Stride == 0) {
      // An unstructured `ByteAddressBuffer`'s index operand is already a
      // byte address.
      Offset = Builder.CreateZExt(Access->getArgOperand(1), I64Ty);
    } else {
      // A `StructuredBuffer` access's two index operands are an element
      // index and a byte offset within that element (see
      // `lowerRawBufferLoad` in DXILOpLowering.cpp, which reads the same
      // pair the other way for codegen).
      Value *ElemIdx = Builder.CreateZExt(Access->getArgOperand(1), I64Ty);
      Value *SubOffset = Builder.CreateZExt(Access->getArgOperand(2), I64Ty);
      Value *StrideConst = ConstantInt::get(I64Ty, Info.Stride);
      Offset =
          Builder.CreateAdd(Builder.CreateMul(ElemIdx, StrideConst), SubOffset);
    }

    Value *StoredValue =
        IsStore ? Access->getArgOperand(Access->arg_size() - 1) : nullptr;
    Type *ElemTy = StoredValue
                       ? StoredValue->getType()
                       : cast<StructType>(Access->getType())->getElementType(0);
    auto *Vector = dyn_cast<FixedVectorType>(ElemTy);
    // Unstructured raw UAVs check view bounds independently per DWORD.
    bool PerWord =
        Info.Kind == Family::Raw && !Info.Stride && Vector &&
        cast<dxil::RawBufferExtType>(Info.Handle->getType())->isWriteable() &&
        Vector->getElementType()->getPrimitiveSizeInBits() == 32;
    auto PartOffset = [&](unsigned I) {
      return I ? Builder.CreateAdd(Offset, Builder.getInt64(I * 4)) : Offset;
    };
    if (IsStore) {
      if (Info.Kind == Family::Typed)
        createTypedStore(Builder, Env, DescriptorIndex, Offset, StoredValue,
                         Mask);
      else if (PerWord) {
        for (unsigned I = 0; I < Vector->getNumElements(); ++I) {
          Value *Address = PartOffset(I);
          Value *Part = Builder.CreateExtractElement(StoredValue, I);
          createRawStore(Builder, Env, DescriptorIndex, Address, Part, Mask);
        }
      } else
        createRawStore(Builder, Env, DescriptorIndex, Offset, StoredValue,
                       Mask);
      Access->eraseFromParent();
      continue;
    }

    if (PerWord) {
      Value *Loaded = PoisonValue::get(Vector);
      for (unsigned I = 0; I < Vector->getNumElements(); ++I) {
        Value *Part =
            createRawLoad(Builder, Env, DescriptorIndex, PartOffset(I), Mask,
                          Vector->getElementType());
        Loaded = Builder.CreateInsertElement(Loaded, Part, I);
      }
      replaceLoadResultUses(*Access, Loaded);
      Access->eraseFromParent();
      continue;
    }

    Type *LoadTy = ElemTy;
    if (Info.Kind == Family::Typed) {
      auto *VecTy = dyn_cast<FixedVectorType>(ElemTy);
      if (VecTy && VecTy->getNumElements() == 3 &&
          (VecTy->getElementType()->isIntegerTy(32) ||
           VecTy->getElementType()->isFloatTy()))
        LoadTy = FixedVectorType::get(VecTy->getElementType(), 4);
    }
    // Vector-four helpers use the physical format's texel size and bounds.
    // Three-component shader results keep XYZ after that complete load.
    Value *Loaded = Info.Kind == Family::Typed
                        ? createTypedLoad(Builder, Env, DescriptorIndex, Offset,
                                          Mask, LoadTy, Access->getName())
                        : createRawLoad(Builder, Env, DescriptorIndex, Offset,
                                        Mask, ElemTy, Access->getName());
    Loaded = narrowTexelResult(Builder, Loaded, ElemTy);
    replaceLoadResultUses(*Access, Loaded);
    Access->eraseFromParent();
  }
  Info.Handle->eraseFromParent();
}


/// Which of the four sampled-image shapes `classifyImageHandle` recognizes
/// (roadmap H7b-a widened it beyond plain, non-arrayed `Texture2D` --
/// mirrors `feme::spirv`'s own `ImageShape` on the SPIR-V side of this same
/// milestone). A cube(array) is purely a view-level addressing convention
/// over an ordinary 2D-array-shaped image, never a distinct physical layout
/// of its own (see FeMeVulkanDesign.md's H7b update).
enum class ImageShape {
  /// A plain, non-arrayed `Texture2D`: `(U, V)` sample/load coordinates.
  Plain2D,
  /// A `Texture2DArray`: `(U, V, ArrayLayer)` sample, `(X, Y, Layer)` load.
  Array2D,
  /// A `TextureCube`: a 3-component direction-vector sample coordinate; no
  /// `Load` (`TextureCube`/`TextureCubeArray` have no `Load` method in
  /// HLSL/DXIL, mirroring SPIR-V's identical `OpImageFetch` restriction).
  Cube,
  /// A `TextureCubeArray`: a 3-component direction vector plus a float
  /// array-layer sample coordinate; no `Load`, for the same reason as Cube.
  CubeArray,
};

/// A `dx.Texture` handle originating from a `handlefromheap` call, for one
/// of the four dimensions `runtime/CPU` implements sampling/loading for
/// (see the file header comment's scope note).
struct ImageHandle {
  CallInst *HandleFromHeap;
  ImageShape Shape;
};

/// Recognizes \p V as a `Texture2D`/`Texture2DArray`/`TextureCube`/
/// `TextureCubeArray` `dx.Texture` handle from the descriptor heap, or
/// returns `std::nullopt` for any other shape (a different dimension, a
/// register-bound handle, or not a handle at all) -- left unraised rather
/// than erroring, exactly like every other not-yet-covered shape in this
/// file.
std::optional<ImageHandle> classifyImageHandle(Value *V) {
  auto *CI = dyn_cast<CallInst>(V);
  if (!CI || getIntrinsicID(CI) != Intrinsic::dx_resource_handlefromheap)
    return std::nullopt;
  auto *Ty = dyn_cast<dxil::TextureExtType>(CI->getType());
  if (!Ty)
    return std::nullopt;
  switch (Ty->getDimension()) {
  case dxil::ResourceKind::Texture2D:
    return ImageHandle{CI, ImageShape::Plain2D};
  case dxil::ResourceKind::Texture2DArray:
    return ImageHandle{CI, ImageShape::Array2D};
  case dxil::ResourceKind::TextureCube:
    return ImageHandle{CI, ImageShape::Cube};
  case dxil::ResourceKind::TextureCubeArray:
    return ImageHandle{CI, ImageShape::CubeArray};
  default:
    return std::nullopt;
  }
}

/// Recognizes \p V as a heap `dx.Texture` handle whose dimension
/// `CalculateLevelOfDetail` supports: every shape `classifyImageHandle`
/// accepts plus `Texture1D`/`Texture1DArray`/`Texture3D`, which lower to the
/// runtime's dedicated `querylod.1d`/`querylod.3d` entry points.
std::optional<std::pair<CallInst *, dxil::ResourceKind>>
classifyLodImageHandle(Value *V) {
  auto *CI = dyn_cast<CallInst>(V);
  if (!CI || getIntrinsicID(CI) != Intrinsic::dx_resource_handlefromheap)
    return std::nullopt;
  auto *Ty = dyn_cast<dxil::TextureExtType>(CI->getType());
  if (!Ty)
    return std::nullopt;
  switch (Ty->getDimension()) {
  case dxil::ResourceKind::Texture1D:
  case dxil::ResourceKind::Texture1DArray:
  case dxil::ResourceKind::Texture2D:
  case dxil::ResourceKind::Texture2DArray:
  case dxil::ResourceKind::Texture3D:
  case dxil::ResourceKind::TextureCube:
  case dxil::ResourceKind::TextureCubeArray:
    return std::make_pair(CI, Ty->getDimension());
  default:
    return std::nullopt;
  }
}

/// Recognizes \p V as a `dx.Sampler` handle from the descriptor heap.
std::optional<CallInst *> classifySamplerHandle(Value *V) {
  auto *CI = dyn_cast<CallInst>(V);
  if (!CI || getIntrinsicID(CI) != Intrinsic::dx_resource_handlefromheap)
    return std::nullopt;
  if (!isa<dxil::SamplerExtType>(CI->getType()))
    return std::nullopt;
  return CI;
}

/// Tests the zero-offset gate for the remaining ordinary 2D/cube sampling
/// path. Unsupported offsets are left untouched rather than dropped.
bool isZeroOffset(const Value *Offset) {
  const auto *C = dyn_cast<Constant>(Offset);
  return C && C->isNullValue();
}

/// Returns component \p Axis of a sample or load texel offset wrapped to its
/// low four bits, sign-extended to [-8, 7], as D3D defines programmable
/// (Shader Model 6.7, non-immediate) offsets; an immediate offset is already
/// in range and folds unchanged, and an undefined component is zero.
Value *wrapTexelOffset(IRBuilderBase &Builder, Value *Offset, unsigned Axis) {
  Value *C = Offset->getType()->isVectorTy()
                 ? Builder.CreateExtractElement(Offset, uint64_t{Axis})
                 : Offset;
  if (isa<UndefValue>(C))
    return Builder.getInt32(0);
  return Builder.CreateAShr(Builder.CreateShl(C, 28), 28);
}

/// Returns whether \p CI calls a FeMe-private `feme.dx.resource.<Op>.*`
/// operation `feme::dxil::OpRaisingPass` raises a DXIL op without an LLVM
/// intrinsic into.
bool isFemeDXResourceCall(const CallInst &CI, StringRef Op) {
  const Function *Callee = CI.getCalledFunction();
  return Callee &&
         Callee->getName().starts_with(("feme.dx.resource." + Op + ".").str());
}

unsigned getTexelWidth(Type *Ty, Type *ScalarTy) {
  if (Ty == ScalarTy)
    return 1;
  auto *VecTy = dyn_cast<FixedVectorType>(Ty);
  return VecTy && VecTy->getElementType() == ScalarTy &&
                 VecTy->getNumElements() <= 4
             ? VecTy->getNumElements()
             : 0;
}

/// Lowers supported `llvm.dx.resource.sample`/`samplelevel`/
/// `samplebias[.clamp]`/`samplegrad[.clamp]`/`samplecmp[.clamp]`/
/// `samplecmplevelzero`/`load.level`/`load.ms`/`store.texture`/`getdimensions.*`
/// calls in
/// \p F whose handle operand(s) `classifyImageHandle`/`classifySamplerHandle`
/// recognize into the corresponding canonical `feme.cpu.image.*` call (see
/// ImageCalls.h), using \p Env's image/sampler heap operands. An access this
/// function cannot model (an unsupported dimension/offset or an unrecognized
/// handle) is left unraised, independent
/// of every other access in \p F -- unlike the buffer path, this is safe on
/// a per-access basis because an unlowered `llvm.dx.resource.*` call remains
/// valid IR on its own (it is simply not retargetable to the CPU target
/// until a later increment covers it), rather than half of a handle's
/// worth of accesses being rewritten out from under the other half.
bool lowerImageAccesses(Function &F, const ImageCallEnv &Env,
                        bool &UsesSamplerHeap) {
  bool Changed = false;
  SmallPtrSet<CallInst *, 4> SampleHandles;
  SmallVector<CallInst *, 4> AtomicPointers;
  for (Instruction &I : instructions(F))
    if (auto *CI = dyn_cast<CallInst>(&I))
      if (isSupportedDXILImageAtomic(*CI))
        AtomicPointers.push_back(CI);
  for (CallInst *Ptr : AtomicPointers) {
    auto *Image = cast<CallInst>(Ptr->getArgOperand(0));
    auto Dimension =
        cast<dxil::TextureExtType>(Image->getType())->getDimension();
    unsigned Shape = Dimension == dxil::ResourceKind::Texture1D        ? 0
                     : Dimension == dxil::ResourceKind::Texture1DArray ? 1
                     : Dimension == dxil::ResourceKind::Texture2D      ? 2
                     : Dimension == dxil::ResourceKind::Texture2DArray ? 3
                                                                       : 4;
    for (User *U : llvm::make_early_inc_range(Ptr->users())) {
      auto *Atomic = cast<Instruction>(U);
      IRBuilder<> Builder(Atomic);
      SmallVector<Value *, 9> Args{Env.ImageHeap, Env.ImageHeapCount,
                                   Image->getArgOperand(0)};
      Value *Coord = Ptr->getArgOperand(1);
      if (auto *Vector = dyn_cast<FixedVectorType>(Coord->getType()))
        for (unsigned C = 0; C < Vector->getNumElements(); ++C)
          Args.push_back(Builder.CreateExtractElement(Coord, uint64_t{C}));
      else
        Args.push_back(Coord);
      CallInst *Old;
      Type *AtomicTy =
          isa<AtomicRMWInst>(Atomic)
              ? cast<AtomicRMWInst>(Atomic)->getType()
              : cast<AtomicCmpXchgInst>(Atomic)->getCompareOperand()->getType();
      if (AtomicTy->isIntegerTy(64)) {
        Args.resize(6, Builder.getInt32(0));
        Args.push_back(Builder.getInt32(Shape));
        if (auto *RMW = dyn_cast<AtomicRMWInst>(Atomic)) {
          AtomicImageI64Op Op;
          switch (RMW->getOperation()) {
          case AtomicRMWInst::Add:
            Op = AtomicImageI64Op::Add;
            break;
          case AtomicRMWInst::Sub:
            Op = AtomicImageI64Op::Sub;
            break;
          case AtomicRMWInst::And:
            Op = AtomicImageI64Op::And;
            break;
          case AtomicRMWInst::Or:
            Op = AtomicImageI64Op::Or;
            break;
          case AtomicRMWInst::Xor:
            Op = AtomicImageI64Op::Xor;
            break;
          case AtomicRMWInst::Max:
            Op = AtomicImageI64Op::SMax;
            break;
          case AtomicRMWInst::Min:
            Op = AtomicImageI64Op::SMin;
            break;
          case AtomicRMWInst::UMax:
            Op = AtomicImageI64Op::UMax;
            break;
          case AtomicRMWInst::UMin:
            Op = AtomicImageI64Op::UMin;
            break;
          case AtomicRMWInst::Xchg:
            Op = AtomicImageI64Op::Exchange;
            break;
          default:
            llvm_unreachable("checked image atomic operation");
          }
          Args.push_back(Builder.getInt32(static_cast<unsigned>(Op)));
          Args.push_back(RMW->getValOperand());
          Args.push_back(Builder.getTrue());
          Old = Builder.CreateCall(
              getOrInsertImageCall(*F.getParent(), ImageCallKind::AtomicRMWI64),
              Args);
          RMW->replaceAllUsesWith(Old);
        } else {
          auto *Cmp = cast<AtomicCmpXchgInst>(Atomic);
          Args.push_back(Cmp->getCompareOperand());
          Args.push_back(Cmp->getNewValOperand());
          Args.push_back(Builder.getTrue());
          Old = Builder.CreateCall(
              getOrInsertImageCall(*F.getParent(),
                                   ImageCallKind::AtomicCompareExchangeI64),
              Args);
          for (User *EU : llvm::make_early_inc_range(Cmp->users())) {
            auto *Extract = cast<ExtractValueInst>(EU);
            Extract->replaceAllUsesWith(Old);
            Extract->eraseFromParent();
          }
        }
        Atomic->eraseFromParent();
        continue;
      }
      if (auto *RMW = dyn_cast<AtomicRMWInst>(Atomic)) {
        std::array<ImageCallKind, 5> Kinds;
        switch (RMW->getOperation()) {
        case AtomicRMWInst::Add:
          Kinds = {ImageCallKind::AtomicAdd1D, ImageCallKind::AtomicAdd1DArray,
                   ImageCallKind::AtomicAdd2D, ImageCallKind::AtomicAdd2DArray,
                   ImageCallKind::AtomicAdd3D};
          break;
        case AtomicRMWInst::Sub:
          Kinds = {ImageCallKind::AtomicSub1D, ImageCallKind::AtomicSub1DArray,
                   ImageCallKind::AtomicSub2D, ImageCallKind::AtomicSub2DArray,
                   ImageCallKind::AtomicSub3D};
          break;
        case AtomicRMWInst::And:
          Kinds = {ImageCallKind::AtomicAnd1D, ImageCallKind::AtomicAnd1DArray,
                   ImageCallKind::AtomicAnd2D, ImageCallKind::AtomicAnd2DArray,
                   ImageCallKind::AtomicAnd3D};
          break;
        case AtomicRMWInst::Or:
          Kinds = {ImageCallKind::AtomicOr1D, ImageCallKind::AtomicOr1DArray,
                   ImageCallKind::AtomicOr2D, ImageCallKind::AtomicOr2DArray,
                   ImageCallKind::AtomicOr3D};
          break;
        case AtomicRMWInst::Xor:
          Kinds = {ImageCallKind::AtomicXor1D, ImageCallKind::AtomicXor1DArray,
                   ImageCallKind::AtomicXor2D, ImageCallKind::AtomicXor2DArray,
                   ImageCallKind::AtomicXor3D};
          break;
        case AtomicRMWInst::Max:
          Kinds = {
              ImageCallKind::AtomicSMax1D, ImageCallKind::AtomicSMax1DArray,
              ImageCallKind::AtomicSMax2D, ImageCallKind::AtomicSMax2DArray,
              ImageCallKind::AtomicSMax3D};
          break;
        case AtomicRMWInst::Min:
          Kinds = {
              ImageCallKind::AtomicSMin1D, ImageCallKind::AtomicSMin1DArray,
              ImageCallKind::AtomicSMin2D, ImageCallKind::AtomicSMin2DArray,
              ImageCallKind::AtomicSMin3D};
          break;
        case AtomicRMWInst::UMax:
          Kinds = {
              ImageCallKind::AtomicUMax1D, ImageCallKind::AtomicUMax1DArray,
              ImageCallKind::AtomicUMax2D, ImageCallKind::AtomicUMax2DArray,
              ImageCallKind::AtomicUMax3D};
          break;
        case AtomicRMWInst::UMin:
          Kinds = {
              ImageCallKind::AtomicUMin1D, ImageCallKind::AtomicUMin1DArray,
              ImageCallKind::AtomicUMin2D, ImageCallKind::AtomicUMin2DArray,
              ImageCallKind::AtomicUMin3D};
          break;
        case AtomicRMWInst::Xchg:
          Kinds = {ImageCallKind::AtomicExchange1D,
                   ImageCallKind::AtomicExchange1DArray,
                   ImageCallKind::AtomicExchange2D,
                   ImageCallKind::AtomicExchange2DArray,
                   ImageCallKind::AtomicExchange3D};
          break;
        default:
          llvm_unreachable("checked image atomic operation");
        }
        Args.push_back(RMW->getValOperand());
        Args.push_back(Builder.getTrue());
        Old = Builder.CreateCall(
            getOrInsertImageCall(*F.getParent(), Kinds[Shape]), Args);
        RMW->replaceAllUsesWith(Old);
      } else {
        auto *Cmp = cast<AtomicCmpXchgInst>(Atomic);
        std::array<ImageCallKind, 5> Kinds{
            ImageCallKind::AtomicCompareExchange1D,
            ImageCallKind::AtomicCompareExchange1DArray,
            ImageCallKind::AtomicCompareExchange2D,
            ImageCallKind::AtomicCompareExchange2DArray,
            ImageCallKind::AtomicCompareExchange3D};
        Args.push_back(Cmp->getCompareOperand());
        Args.push_back(Cmp->getNewValOperand());
        Args.push_back(Builder.getTrue());
        Old = Builder.CreateCall(
            getOrInsertImageCall(*F.getParent(), Kinds[Shape]), Args);
        for (User *EU : llvm::make_early_inc_range(Cmp->users())) {
          auto *Extract = cast<ExtractValueInst>(EU);
          Extract->replaceAllUsesWith(Old);
          Extract->eraseFromParent();
        }
      }
      Atomic->eraseFromParent();
    }
    Ptr->eraseFromParent();
    SampleHandles.insert(Image);
    Changed = true;
  }
  for (Instruction &I : llvm::make_early_inc_range(instructions(F))) {
    auto *CI = dyn_cast<CallInst>(&I);
    if (!CI)
      continue;
    Intrinsic::ID ID = getIntrinsicID(CI);
    if (Function *Callee = CI->getCalledFunction();
        Callee &&
        Callee->getName().starts_with("feme.dx.resource.writefeedback.")) {
      auto *Map = dyn_cast<CallInst>(CI->getArgOperand(0));
      auto *Image = dyn_cast<CallInst>(CI->getArgOperand(1));
      auto Sampler = classifySamplerHandle(CI->getArgOperand(2));
      if (!Map ||
          getIntrinsicID(Map) != Intrinsic::dx_resource_handlefromheap ||
          !Image ||
          getIntrinsicID(Image) != Intrinsic::dx_resource_handlefromheap ||
          !Sampler)
        continue;
      IRBuilder<> Builder(CI);
      unsigned Flags = cast<ConstantInt>(CI->getArgOperand(6))->getZExtValue();
      Value *U = CI->getArgOperand(3);
      Value *V = CI->getArgOperand(4);
      SampleDerivatives D{CI->getArgOperand(9), CI->getArgOperand(10),
                          CI->getArgOperand(11), CI->getArgOperand(12)};
      if (Flags & 4)
        D = getOrSynthesizeSample2DDerivatives(Builder, F, U, V);
      createWriteFeedback(Builder, Env, Map->getArgOperand(0),
                          (*Sampler)->getArgOperand(0), Image->getArgOperand(0),
                          U, V, CI->getArgOperand(5),
                          Builder.getInt32(Flags & 3), CI->getArgOperand(7),
                          CI->getArgOperand(8), D.DUdX, D.DUdY, D.DVdX, D.DVdY,
                          Builder.getTrue());
      CI->eraseFromParent();
      SampleHandles.insert(Map);
      SampleHandles.insert(Image);
      SampleHandles.insert(*Sampler);
      UsesSamplerHeap = true;
      Changed = true;
      continue;
    }
    if (Function *Callee = CI->getCalledFunction();
        Callee &&
        Callee->getName().starts_with("feme.dx.resource.samplepattern.")) {
      auto *Image = dyn_cast<CallInst>(CI->getArgOperand(0));
      if (!Image ||
          getIntrinsicID(Image) != Intrinsic::dx_resource_handlefromheap)
        continue;
      IRBuilder<> Builder(CI);
      CI->replaceAllUsesWith(
          createQuerySamplePattern(Builder, Env, Image->getArgOperand(0)));
      CI->eraseFromParent();
      Changed = true;
      continue;
    }
    if (isSupportedDXILGetDimensions(*CI)) {
      IRBuilder<> Builder(CI);
      auto *Image = cast<CallInst>(CI->getArgOperand(0));
      auto Kind = static_cast<dxil::ResourceKind>(
          cast<TargetExtType>(Image->getType())->getIntParameter(3));
      Value *Dimensions;
      if (ID == Intrinsic::dx_resource_getdimensions_samples_xy ||
          ID == Intrinsic::dx_resource_getdimensions_samples_xyz) {
        Value *Size =
            ID == Intrinsic::dx_resource_getdimensions_samples_xy
                ? createGetDimensions2D(Builder, Env, Image->getArgOperand(0),
                                        Builder.getTrue())
                : createQuerySizeLod2DArray(
                      Builder, Env, Image->getArgOperand(0),
                      Builder.getInt32(0), Builder.getTrue());
        unsigned NumDimensions =
            cast<FixedVectorType>(Size->getType())->getNumElements();
        SmallVector<int, 4> Indices;
        for (unsigned I = 0; I <= NumDimensions; ++I)
          Indices.push_back(I);
        Dimensions = Builder.CreateShuffleVector(
            Size, PoisonValue::get(Size->getType()), Indices);
        Value *Samples =
            createQuerySamples(Builder, Env, Image->getArgOperand(0));
        Dimensions =
            Builder.CreateInsertElement(Dimensions, Samples, NumDimensions);
      } else if (ID == Intrinsic::dx_resource_getdimensions_levels_x) {
        Value *Width =
            createQuerySizeLod1D(Builder, Env, Image->getArgOperand(0),
                                 CI->getArgOperand(1), Builder.getTrue());
        Value *Levels =
            createQueryLevels(Builder, Env, Image->getArgOperand(0));
        Dimensions = Builder.CreateInsertElement(
            PoisonValue::get(CI->getType()), Width, uint64_t{0});
        Dimensions =
            Builder.CreateInsertElement(Dimensions, Levels, uint64_t{1});
      } else if (ID == Intrinsic::dx_resource_getdimensions_levels_xyz) {
        auto CreateSize = Kind == dxil::ResourceKind::Texture3D
                              ? createQuerySizeLod3D
                          : Kind == dxil::ResourceKind::TextureCubeArray
                              ? createQuerySizeLodCubeArray
                              : createQuerySizeLod2DArray;
        Value *Size = CreateSize(Builder, Env, Image->getArgOperand(0),
                                 CI->getArgOperand(1), Builder.getTrue(), "");
        Value *Levels =
            createQueryLevels(Builder, Env, Image->getArgOperand(0));
        Dimensions = Builder.CreateShuffleVector(
            Size, PoisonValue::get(Size->getType()), {0, 1, 2, 3});
        Dimensions =
            Builder.CreateInsertElement(Dimensions, Levels, uint64_t{3});
      } else if (ID == Intrinsic::dx_resource_getdimensions_levels_xy) {
        Value *Size =
            Kind == dxil::ResourceKind::Texture1DArray
                ? createQuerySizeLod1DArray(
                      Builder, Env, Image->getArgOperand(0),
                      CI->getArgOperand(1), Builder.getTrue())
                : createQuerySizeLod2D(Builder, Env, Image->getArgOperand(0),
                                       CI->getArgOperand(1), Builder.getTrue());
        Value *Levels =
            createQueryLevels(Builder, Env, Image->getArgOperand(0));
        Dimensions = Builder.CreateShuffleVector(
            Size, PoisonValue::get(Size->getType()), {0, 1, 2});
        Dimensions =
            Builder.CreateInsertElement(Dimensions, Levels, uint64_t{2});
      } else if (Kind == dxil::ResourceKind::Texture1D)
        Dimensions =
            createQuerySizeLod1D(Builder, Env, Image->getArgOperand(0),
                                 Builder.getInt32(0), Builder.getTrue());
      else if (Kind == dxil::ResourceKind::Texture1DArray)
        Dimensions =
            createQuerySizeLod1DArray(Builder, Env, Image->getArgOperand(0),
                                      Builder.getInt32(0), Builder.getTrue());
      else if (Kind == dxil::ResourceKind::TextureCube)
        Dimensions =
            createQuerySizeLod2D(Builder, Env, Image->getArgOperand(0),
                                 Builder.getInt32(0), Builder.getTrue());
      else if (Kind == dxil::ResourceKind::Texture2DArray ||
               Kind == dxil::ResourceKind::Texture2DMSArray)
        Dimensions =
            createQuerySizeLod2DArray(Builder, Env, Image->getArgOperand(0),
                                      Builder.getInt32(0), Builder.getTrue());
      else if (Kind == dxil::ResourceKind::Texture3D)
        Dimensions =
            createQuerySizeLod3D(Builder, Env, Image->getArgOperand(0),
                                 Builder.getInt32(0), Builder.getTrue());
      else if (Kind == dxil::ResourceKind::TextureCubeArray)
        Dimensions =
            createQuerySizeLodCubeArray(Builder, Env, Image->getArgOperand(0),
                                        Builder.getInt32(0), Builder.getTrue());
      else
        Dimensions = createGetDimensions2D(
            Builder, Env, Image->getArgOperand(0), Builder.getTrue());
      if (ID == Intrinsic::dx_resource_getdimensions_x &&
          Kind != dxil::ResourceKind::Texture1D)
        Dimensions = Builder.CreateExtractElement(Dimensions, uint64_t{0});
      else if (ID == Intrinsic::dx_resource_getdimensions_xy &&
               (Kind == dxil::ResourceKind::Texture2DArray ||
                Kind == dxil::ResourceKind::Texture2DMSArray ||
                Kind == dxil::ResourceKind::Texture3D ||
                Kind == dxil::ResourceKind::TextureCubeArray))
        Dimensions = Builder.CreateShuffleVector(Dimensions, {0, 1});
      CI->replaceAllUsesWith(Dimensions);
      CI->eraseFromParent();
      SampleHandles.insert(Image);
      Changed = true;
      continue;
    }
    if (isSupportedDXILStore(*CI)) {
      IRBuilder<> Builder(CI);
      auto *Image = cast<CallInst>(CI->getArgOperand(0));
      auto Kind = cast<dxil::TextureExtType>(Image->getType())->getDimension();
      Value *Coord = CI->getArgOperand(1);
      Value *Texel = CI->getArgOperand(2);
      Type *ScalarTy = Texel->getType()->getScalarType();
      unsigned Width = getTexelWidth(Texel->getType(), ScalarTy);
      if (Width != 4) {
        Value *Padded =
            Constant::getNullValue(FixedVectorType::get(ScalarTy, 4));
        for (unsigned C = 0; C < Width; ++C)
          Padded = Builder.CreateInsertElement(
              Padded,
              Texel->getType()->isVectorTy()
                  ? Builder.CreateExtractElement(Texel, uint64_t{C})
                  : Texel,
              C);
        Texel = Padded;
      }
      bool Integer = ScalarTy->isIntegerTy(32);
      Value *Index = Image->getArgOperand(0);
      Value *X = Coord->getType()->isIntegerTy(32)
                     ? Coord
                     : Builder.CreateExtractElement(Coord, uint64_t{0});
      if (Kind == dxil::ResourceKind::Texture1D)
        (Integer ? createStore1DI32 : createStore1D)(
            Builder, Env, Index, X, Texel, Builder.getTrue(), "");
      else {
        Value *Y = Builder.CreateExtractElement(Coord, uint64_t{1});
        if (Kind == dxil::ResourceKind::Texture1DArray)
          (Integer ? createStore1DArrayI32 : createStore1DArray)(
              Builder, Env, Index, X, Y, Texel, Builder.getTrue(), "");
        else if (Kind == dxil::ResourceKind::Texture2D)
          (Integer ? createStore2DI32 : createStore2D)(
              Builder, Env, Index, X, Y, Texel, Builder.getTrue(), "");
        else {
          Value *Z = Builder.CreateExtractElement(Coord, uint64_t{2});
          auto Store =
              Kind == dxil::ResourceKind::Texture3D
                  ? (Integer ? createStore3DI32 : createStore3D)
                  : (Integer ? createStore2DArrayI32 : createStore2DArray);
          Store(Builder, Env, Index, X, Y, Z, Texel, Builder.getTrue(), "");
        }
      }
      CI->eraseFromParent();
      SampleHandles.insert(Image);
      Changed = true;
      continue;
    }
    if (isSupportedDXILStoreSample(*CI)) {
      IRBuilder<> Builder(CI);
      auto *Image = cast<CallInst>(CI->getArgOperand(0));
      bool IsArray =
          cast<dxil::MSTextureExtType>(Image->getType())->getDimension() ==
          dxil::ResourceKind::Texture2DMSArray;
      Value *Coord = CI->getArgOperand(1);
      Value *Texel = CI->getArgOperand(2);
      Type *ScalarTy = Texel->getType()->getScalarType();
      unsigned Width = getTexelWidth(Texel->getType(), ScalarTy);
      if (Width != 4) {
        Value *Padded =
            Constant::getNullValue(FixedVectorType::get(ScalarTy, 4));
        for (unsigned C = 0; C < Width; ++C)
          Padded = Builder.CreateInsertElement(
              Padded,
              Texel->getType()->isVectorTy()
                  ? Builder.CreateExtractElement(Texel, uint64_t{C})
                  : Texel,
              C);
        Texel = Padded;
      }
      bool Integer = ScalarTy->isIntegerTy(32);
      Value *Index = Image->getArgOperand(0);
      Value *X = Builder.CreateExtractElement(Coord, uint64_t{0});
      Value *Y = Builder.CreateExtractElement(Coord, uint64_t{1});
      Value *Sample = CI->getArgOperand(3);
      if (IsArray)
        (Integer ? createStore2DArrayMSI32 : createStore2DArrayMS)(
            Builder, Env, Index, X, Y,
            Builder.CreateExtractElement(Coord, uint64_t{2}), Sample, Texel,
            Builder.getTrue(), "");
      else
        (Integer ? createStore2DMSI32 : createStore2DMS)(
            Builder, Env, Index, X, Y, Sample, Texel, Builder.getTrue(), "");
      CI->eraseFromParent();
      SampleHandles.insert(Image);
      Changed = true;
      continue;
    }
    if (isSupportedDXILLoad(*CI)) {
      IRBuilder<> Builder(CI);
      auto *Image = cast<CallInst>(CI->getArgOperand(0));
      Value *Coord = CI->getArgOperand(1);
      Value *Offset = CI->getArgOperand(3);
      auto Kind = static_cast<dxil::ResourceKind>(
          cast<TargetExtType>(Image->getType())->getIntParameter(3));
      bool IsMS = ID == Intrinsic::dx_resource_load_ms;
      Value *Mip = IsMS ? Builder.getInt32(0) : CI->getArgOperand(2);
      Value *Sample = IsMS ? CI->getArgOperand(2) : Builder.getInt32(0);
      bool IsInteger = CI->getType()->getScalarType()->isIntegerTy(32);
      Value *Loaded;
      if (Kind == dxil::ResourceKind::Texture3D) {
        Value *XYZ[3];
        for (unsigned Axis = 0; Axis < 3; ++Axis)
          XYZ[Axis] = Builder.CreateAdd(
              Builder.CreateExtractElement(Coord, uint64_t{Axis}),
              wrapTexelOffset(Builder, Offset, Axis));
        Loaded =
            IsInteger
                ? createLoad3DI32(Builder, Env, Image->getArgOperand(0), XYZ[0],
                                  XYZ[1], XYZ[2], CI->getArgOperand(2),
                                  Builder.getTrue(), CI->getName())
                : createLoad3D(Builder, Env, Image->getArgOperand(0), XYZ[0],
                               XYZ[1], XYZ[2], CI->getArgOperand(2),
                               Builder.getInt32(0), Builder.getTrue(),
                               CI->getName());
      } else if (Kind == dxil::ResourceKind::Texture2D ||
                 Kind == dxil::ResourceKind::Texture2DArray || IsMS) {
        Value *X =
            Builder.CreateAdd(Builder.CreateExtractElement(Coord, uint64_t{0}),
                              wrapTexelOffset(Builder, Offset, 0));
        Value *Y =
            Builder.CreateAdd(Builder.CreateExtractElement(Coord, uint64_t{1}),
                              wrapTexelOffset(Builder, Offset, 1));
        if (Kind == dxil::ResourceKind::Texture2DArray ||
            Kind == dxil::ResourceKind::Texture2DMSArray) {
          Value *Layer = Builder.CreateExtractElement(Coord, uint64_t{2});
          Loaded =
              IsInteger
                  ? createLoad2DArrayI32(Builder, Env, Image->getArgOperand(0),
                                         X, Y, Layer, Mip, Sample,
                                         Builder.getTrue(), CI->getName())
                  : createLoad2DArray(Builder, Env, Image->getArgOperand(0), X,
                                      Y, Layer, Mip, Sample, Builder.getTrue(),
                                      CI->getName());
        } else {
          Loaded =
              IsInteger
                  ? createLoad2DI32(Builder, Env, Image->getArgOperand(0), X, Y,
                                    Mip, Sample, Builder.getTrue(),
                                    CI->getName())
                  : createLoad2D(Builder, Env, Image->getArgOperand(0), X, Y,
                                 Mip, Sample, Builder.getTrue(), CI->getName());
        }
      } else {
        Value *X = Coord->getType()->isIntegerTy(32)
                       ? Coord
                       : Builder.CreateExtractElement(Coord, uint64_t{0});
        X = Builder.CreateAdd(X, wrapTexelOffset(Builder, Offset, 0));
        if (Kind == dxil::ResourceKind::Texture1DArray) {
          Value *Layer = Builder.CreateExtractElement(Coord, uint64_t{1});
          Loaded =
              IsInteger
                  ? createLoad1DArrayI32(Builder, Env, Image->getArgOperand(0),
                                         X, Layer, CI->getArgOperand(2),
                                         Builder.getTrue(), CI->getName())
                  : createLoad1DArray(Builder, Env, Image->getArgOperand(0), X,
                                      Layer, CI->getArgOperand(2),
                                      Builder.getInt32(0), Builder.getTrue(),
                                      CI->getName());
        } else {
          Loaded = IsInteger
                       ? createLoad1DI32(Builder, Env, Image->getArgOperand(0),
                                         X, CI->getArgOperand(2),
                                         Builder.getTrue(), CI->getName())
                       : createLoad1D(Builder, Env, Image->getArgOperand(0), X,
                                      CI->getArgOperand(2), Builder.getInt32(0),
                                      Builder.getTrue(), CI->getName());
        }
      }
      CI->replaceAllUsesWith(narrowTexelResult(Builder, Loaded, CI->getType()));
      CI->eraseFromParent();
      SampleHandles.insert(Image);
      Changed = true;
      continue;
    }
    bool IsGrad = ID == Intrinsic::dx_resource_samplegrad ||
                  ID == Intrinsic::dx_resource_samplegrad_clamp;
    bool IsLevel = isSupportedDXILSampleLevel(*CI);
    bool IsImplicit = isSupportedDXILSample(*CI);
    if (ID == Intrinsic::dx_resource_samplebias ||
        ID == Intrinsic::dx_resource_samplebias_clamp || IsGrad || IsLevel ||
        IsImplicit) {
      if (!IsLevel && !IsImplicit &&
          !(IsGrad ? isSupportedDXILSampleGrad(*CI)
                   : isSupportedDXILSampleBias(*CI)))
        continue;
      IRBuilder<> Builder(CI);
      auto *Image = cast<CallInst>(CI->getArgOperand(0));
      auto *Sampler = cast<CallInst>(CI->getArgOperand(1));
      Value *Coord = CI->getArgOperand(2);
      Value *U = Coord->getType()->isFloatTy()
                     ? Coord
                     : Builder.CreateExtractElement(Coord, uint64_t{0});
      unsigned OffsetIdx = IsImplicit ? 3 : IsGrad ? 5 : 4;
      Value *Offset = CI->getArgOperand(OffsetIdx);
      bool HasClamp = ID == Intrinsic::dx_resource_samplebias_clamp ||
                      ID == Intrinsic::dx_resource_samplegrad_clamp;
      Value *MinLodClamp = HasClamp
                               ? CI->getArgOperand(OffsetIdx + 1)
                               : ConstantFP::getInfinity(Builder.getFloatTy(),
                                                         /*Negative=*/true);
      Value *Zero = ConstantFP::get(Builder.getFloatTy(), 0.0);
      Value *Bias =
          IsGrad || IsLevel || IsImplicit ? Zero : CI->getArgOperand(3);
      Value *Lod = IsLevel ? CI->getArgOperand(3) : Zero;
      auto Kind = cast<dxil::TextureExtType>(Image->getType())->getDimension();
      bool Integer = CI->getType()->getScalarType()->isIntegerTy(32);
      Value *Loaded;
      if (Kind == dxil::ResourceKind::Texture1D ||
          Kind == dxil::ResourceKind::Texture1DArray) {
        SampleDerivatives1D D =
            IsGrad    ? SampleDerivatives1D{CI->getArgOperand(3),
                                            CI->getArgOperand(4)}
            : IsLevel ? SampleDerivatives1D{Zero, Zero}
                      : getOrSynthesizeSample1DDerivatives(Builder, F, U);
        if (Kind == dxil::ResourceKind::Texture1DArray) {
          Value *Layer = Builder.CreateExtractElement(Coord, uint64_t{1});
          Loaded = (Integer ? createSample1DArrayI32 : createSample1DArray)(
              Builder, Env, Image->getArgOperand(0), Sampler->getArgOperand(0),
              U, Layer, D.DUdX, D.DUdY, Lod, Builder.getInt1(IsLevel), Bias,
              wrapTexelOffset(Builder, Offset, 0), MinLodClamp,
              Builder.getTrue(), CI->getName());
        } else {
          Loaded = (Integer ? createSample1DI32 : createSample1D)(
              Builder, Env, Image->getArgOperand(0), Sampler->getArgOperand(0),
              U, D.DUdX, D.DUdY, Lod, Builder.getInt1(IsLevel), Bias,
              wrapTexelOffset(Builder, Offset, 0), MinLodClamp,
              Builder.getTrue(), CI->getName());
        }
      } else if (Kind == dxil::ResourceKind::TextureCube ||
                 Kind == dxil::ResourceKind::TextureCubeArray) {
        Value *V = Builder.CreateExtractElement(Coord, uint64_t{1});
        Value *Z = Builder.CreateExtractElement(Coord, uint64_t{2});
        CubeDirectionDerivatives D;
        if (IsGrad) {
          Value *DX = CI->getArgOperand(3);
          Value *DY = CI->getArgOperand(4);
          D = {Builder.CreateExtractElement(DX, uint64_t{0}),
               Builder.CreateExtractElement(DY, uint64_t{0}),
               Builder.CreateExtractElement(DX, uint64_t{1}),
               Builder.CreateExtractElement(DY, uint64_t{1}),
               Builder.CreateExtractElement(DX, uint64_t{2}),
               Builder.CreateExtractElement(DY, uint64_t{2})};
        } else if (IsLevel) {
          D = {Zero, Zero, Zero, Zero, Zero, Zero};
        } else {
          D = getOrSynthesizeSampleCubeDerivatives(Builder, F, U, V, Z);
        }
        if (Kind == dxil::ResourceKind::TextureCubeArray) {
          Value *Layer = Builder.CreateExtractElement(Coord, uint64_t{3});
          Loaded = (Integer ? createSampleCubeArrayI32 : createSampleCubeArray)(
              Builder, Env, Image->getArgOperand(0), Sampler->getArgOperand(0),
              U, V, Z, D.DDirXdX, D.DDirXdY, D.DDirYdX, D.DDirYdY, D.DDirZdX,
              D.DDirZdY, Layer, Lod, Builder.getInt1(IsLevel), Bias,
              MinLodClamp, Builder.getTrue(), CI->getName());
        } else {
          Loaded = (Integer ? createSampleCubeI32 : createSampleCube)(
              Builder, Env, Image->getArgOperand(0), Sampler->getArgOperand(0),
              U, V, Z, D.DDirXdX, D.DDirXdY, D.DDirYdX, D.DDirYdY, D.DDirZdX,
              D.DDirZdY, Lod, Builder.getInt1(IsLevel), Bias, MinLodClamp,
              Builder.getTrue(), CI->getName());
        }
      } else {
        Value *V = Builder.CreateExtractElement(Coord, uint64_t{1});
        SampleDerivatives D;
        if (IsGrad) {
          Value *DX = CI->getArgOperand(3);
          Value *DY = CI->getArgOperand(4);
          D = {Builder.CreateExtractElement(DX, uint64_t{0}),
               Builder.CreateExtractElement(DY, uint64_t{0}),
               Builder.CreateExtractElement(DX, uint64_t{1}),
               Builder.CreateExtractElement(DY, uint64_t{1})};
        } else if (IsLevel) {
          D = {Zero, Zero, Zero, Zero};
        } else {
          D = getOrSynthesizeSample2DDerivatives(Builder, F, U, V);
        }
        Value *OffsetX = wrapTexelOffset(Builder, Offset, 0);
        Value *OffsetY = wrapTexelOffset(Builder, Offset, 1);
        if (Kind == dxil::ResourceKind::Texture3D) {
          Value *W = Builder.CreateExtractElement(Coord, uint64_t{2});
          SampleDerivatives1D WD;
          if (IsGrad) {
            WD = {
                Builder.CreateExtractElement(CI->getArgOperand(3), uint64_t{2}),
                Builder.CreateExtractElement(CI->getArgOperand(4),
                                             uint64_t{2})};
          } else if (IsLevel) {
            WD = {Zero, Zero};
          } else {
            WD = getOrSynthesizeSample1DDerivatives(Builder, F, W);
          }
          Value *OffsetZ = wrapTexelOffset(Builder, Offset, 2);
          Loaded = (Integer ? createSample3DI32 : createSample3D)(
              Builder, Env, Image->getArgOperand(0), Sampler->getArgOperand(0),
              U, V, W, D.DUdX, D.DUdY, D.DVdX, D.DVdY, WD.DUdX, WD.DUdY, Lod,
              Builder.getInt1(IsLevel), Bias, OffsetX, OffsetY, OffsetZ,
              MinLodClamp, Builder.getTrue(), CI->getName());
        } else if (Kind == dxil::ResourceKind::Texture2DArray) {
          Value *Layer = Builder.CreateExtractElement(Coord, uint64_t{2});
          Loaded = (Integer ? createSample2DArrayI32 : createSample2DArray)(
              Builder, Env, Image->getArgOperand(0), Sampler->getArgOperand(0),
              U, V, Layer, D.DUdX, D.DUdY, D.DVdX, D.DVdY, Lod,
              Builder.getInt1(IsLevel), Bias, OffsetX, OffsetY, MinLodClamp,
              Builder.getTrue(), CI->getName());
        } else {
          Loaded = (Integer ? createSample2DI32 : createSample2D)(
              Builder, Env, Image->getArgOperand(0), Sampler->getArgOperand(0),
              U, V, D.DUdX, D.DUdY, D.DVdX, D.DVdY, Lod,
              Builder.getInt1(IsLevel), Bias, OffsetX, OffsetY, MinLodClamp,
              Builder.getTrue(), CI->getName());
        }
      }
      CI->replaceAllUsesWith(narrowTexelResult(Builder, Loaded, CI->getType()));
      CI->eraseFromParent();
      SampleHandles.insert(Image);
      SampleHandles.insert(Sampler);
      UsesSamplerHeap = true;
      Changed = true;
      continue;
    }
    if (isSupportedDXILGather(*CI)) {
      IRBuilder<> Builder(CI);
      bool IsCmp = ID == Intrinsic::dx_resource_gather_cmp;
      auto *Image = cast<CallInst>(CI->getArgOperand(0));
      auto Sampler = classifySamplerHandle(CI->getArgOperand(1));
      auto Kind = cast<dxil::TextureExtType>(Image->getType())->getDimension();
      Value *ImageIndex = Image->getArgOperand(0);
      Value *SamplerIndex = (*Sampler)->getArgOperand(0);
      Value *Coord = CI->getArgOperand(2);
      Value *Extra = CI->getArgOperand(3); // Component, or the reference.
      Value *Offset = CI->getArgOperand(IsCmp ? 5 : 4);
      bool IsInteger = CI->getType()->getScalarType()->isIntegerTy(32);
      Value *C[4];
      for (unsigned
               I = 0,
               E = cast<FixedVectorType>(Coord->getType())->getNumElements();
           I < E; ++I)
        C[I] = Builder.CreateExtractElement(Coord, uint64_t{I});
      Value *Mask = Builder.getTrue();
      CallInst *NewCall;
      if (Kind == dxil::ResourceKind::TextureCube) {
        NewCall =
            IsCmp ? createGatherCmpCube(Builder, Env, ImageIndex, SamplerIndex,
                                        C[0], C[1], C[2], Extra, Mask,
                                        CI->getName())
            : IsInteger
                ? createGatherCubeI32(Builder, Env, ImageIndex, SamplerIndex,
                                      C[0], C[1], C[2], Extra, Mask,
                                      CI->getName())
                : createGatherCube(Builder, Env, ImageIndex, SamplerIndex, C[0],
                                   C[1], C[2], Extra, Mask, CI->getName());
      } else if (Kind == dxil::ResourceKind::TextureCubeArray) {
        auto Create = IsCmp       ? createGatherCmpCubeArray
                      : IsInteger ? createGatherCubeArrayI32
                                  : createGatherCubeArray;
        NewCall = Create(Builder, Env, ImageIndex, SamplerIndex, C[0], C[1],
                         C[2], C[3], Extra, Mask, CI->getName());
      } else {
        // A programmable offset honors only its low six bits, sign-extended
        // to [-32, 31]; an immediate one is already within [-8, 7].
        auto Wrap = [&](uint64_t Axis) {
          Value *V = Builder.CreateExtractElement(Offset, Axis);
          return Builder.CreateAShr(Builder.CreateShl(V, 26), 26);
        };
        Value *OffsetX = Wrap(0);
        Value *OffsetY = Wrap(1);
        if (Kind == dxil::ResourceKind::Texture2DArray)
          NewCall =
              IsCmp ? createGatherCmpArray2D(
                          Builder, Env, ImageIndex, SamplerIndex, C[0], C[1],
                          C[2], Extra, OffsetX, OffsetY, Mask, CI->getName())
              : IsInteger
                  ? createGatherArray2DI32(
                        Builder, Env, ImageIndex, SamplerIndex, C[0], C[1],
                        C[2], Extra, OffsetX, OffsetY, Mask, CI->getName())
                  : createGatherArray2D(Builder, Env, ImageIndex, SamplerIndex,
                                        C[0], C[1], C[2], Extra, OffsetX,
                                        OffsetY, Mask, CI->getName());
        else
          NewCall =
              IsCmp ? createGatherCmp2D(Builder, Env, ImageIndex, SamplerIndex,
                                        C[0], C[1], Extra, OffsetX, OffsetY,
                                        Mask, CI->getName())
              : IsInteger
                  ? createGather2DI32(Builder, Env, ImageIndex, SamplerIndex,
                                      C[0], C[1], Extra, OffsetX, OffsetY, Mask,
                                      CI->getName())
                  : createGather2D(Builder, Env, ImageIndex, SamplerIndex, C[0],
                                   C[1], Extra, OffsetX, OffsetY, Mask,
                                   CI->getName());
      }
      CI->replaceAllUsesWith(NewCall);
      CI->eraseFromParent();
      SampleHandles.insert(Image);
      SampleHandles.insert(*Sampler);
      UsesSamplerHeap = true;
      Changed = true;
      continue;
    }
    bool IsComparisonImplicit = ID == Intrinsic::dx_resource_samplecmp ||
                                ID == Intrinsic::dx_resource_samplecmp_clamp;
    bool IsComparisonLevel = isFemeDXResourceCall(*CI, "samplecmplevel");
    bool IsComparisonBias = isFemeDXResourceCall(*CI, "samplecmpbias");
    bool IsComparisonGrad = isFemeDXResourceCall(*CI, "samplecmpgrad");
    if (ID == Intrinsic::dx_resource_samplecmplevelzero ||
        IsComparisonImplicit || IsComparisonLevel || IsComparisonBias ||
        IsComparisonGrad) {
      if (!(IsComparisonImplicit ? isSupportedDXILSampleCmp(*CI)
            : IsComparisonLevel  ? isSupportedDXILSampleCmpLevel(*CI)
            : IsComparisonBias || IsComparisonGrad
                ? isSupportedDXILSampleCmpBiasOrGrad(*CI)
                : isSupportedDXILSampleCmpLevelZero(*CI)))
        continue;
      // SampleCmpBias derives its LOD like SampleCmp; SampleCmpGrad derives
      // it from its explicit gradients. Both disable the explicit-LOD path.
      bool UsesDerivatives =
          IsComparisonImplicit || IsComparisonBias || IsComparisonGrad;
      IRBuilder<> Builder(CI);
      auto *Image = cast<CallInst>(CI->getArgOperand(0));
      auto Kind = cast<dxil::TextureExtType>(Image->getType())->getDimension();
      auto Sampler = classifySamplerHandle(CI->getArgOperand(1));
      Value *Coord = CI->getArgOperand(2);
      Value *Offset = CI->getArgOperand(4);
      Value *Zero = ConstantFP::get(Builder.getFloatTy(), 0.0);
      // SampleCmpLevel's explicit LOD; the others' LOD operand is ignored or
      // zero.
      Value *Lod = IsComparisonLevel ? CI->getArgOperand(5) : Zero;
      Value *ImageIndex = Image->getArgOperand(0);
      Value *SamplerIndex = (*Sampler)->getArgOperand(0);
      Value *U = Coord->getType()->isFloatTy()
                     ? Coord
                     : Builder.CreateExtractElement(Coord, uint64_t{0});
      Value *OffsetX = wrapTexelOffset(Builder, Offset, 0);
      Value *NoClamp =
          ConstantFP::getInfinity(Builder.getFloatTy(), /*Negative=*/true);
      Value *MinLodClamp = ID == Intrinsic::dx_resource_samplecmp_clamp
                               ? CI->getArgOperand(5)
                           : IsComparisonBias ? CI->getArgOperand(6)
                           : IsComparisonGrad ? CI->getArgOperand(7)
                                              : NoClamp;
      if (isa<UndefValue>(MinLodClamp))
        MinLodClamp = NoClamp;
      Value *Bias = IsComparisonBias ? CI->getArgOperand(5) : Zero;
      // SampleCmpGrad's explicit gradients: component I of ddx or ddy.
      auto Grad = [&](bool IsY, unsigned I) -> Value * {
        Value *G = CI->getArgOperand(IsY ? 6 : 5);
        return G->getType()->isFloatTy() ? G
                                         : Builder.CreateExtractElement(G, I);
      };
      CallInst *NewCall;
      if (Kind == dxil::ResourceKind::TextureCube ||
          Kind == dxil::ResourceKind::TextureCubeArray) {
        Value *V = Builder.CreateExtractElement(Coord, uint64_t{1});
        Value *Z = Builder.CreateExtractElement(Coord, uint64_t{2});
        CubeDirectionDerivatives D =
            IsComparisonGrad
                ? CubeDirectionDerivatives{Grad(false, 0), Grad(true, 0),
                                           Grad(false, 1), Grad(true, 1),
                                           Grad(false, 2), Grad(true, 2)}
            : UsesDerivatives
                ? getOrSynthesizeSampleCubeDerivatives(Builder, F, U, V, Z)
                : CubeDirectionDerivatives{Zero, Zero, Zero, Zero, Zero, Zero};
        if (Kind == dxil::ResourceKind::TextureCubeArray) {
          Value *Layer = Builder.CreateExtractElement(Coord, uint64_t{3});
          NewCall = createSampleCmpCubeArray(
              Builder, Env, ImageIndex, SamplerIndex, U, V, Z, D.DDirXdX,
              D.DDirXdY, D.DDirYdX, D.DDirYdY, D.DDirZdX, D.DDirZdY, Layer, Lod,
              Builder.getInt1(!UsesDerivatives), CI->getArgOperand(3), Bias,
              MinLodClamp, Builder.getTrue(), CI->getName());
        } else {
          NewCall = createSampleCmpCube(
              Builder, Env, ImageIndex, SamplerIndex, U, V, Z, D.DDirXdX,
              D.DDirXdY, D.DDirYdX, D.DDirYdY, D.DDirZdX, D.DDirZdY, Lod,
              Builder.getInt1(!UsesDerivatives), CI->getArgOperand(3), Bias,
              MinLodClamp, Builder.getTrue(), CI->getName());
        }
      } else if (Kind == dxil::ResourceKind::Texture1D ||
                 Kind == dxil::ResourceKind::Texture1DArray) {
        SampleDerivatives1D D =
            IsComparisonGrad
                ? SampleDerivatives1D{Grad(false, 0), Grad(true, 0)}
            : UsesDerivatives
                ? getOrSynthesizeSample1DDerivatives(Builder, F, U)
                : SampleDerivatives1D{Zero, Zero};
        if (Kind == dxil::ResourceKind::Texture1DArray) {
          Value *Layer = Builder.CreateExtractElement(Coord, uint64_t{1});
          NewCall = createSampleCmpArray1D(
              Builder, Env, ImageIndex, SamplerIndex, U, Layer, D.DUdX, D.DUdY,
              Lod, Builder.getInt1(!UsesDerivatives), CI->getArgOperand(3),
              Bias, OffsetX, MinLodClamp, Builder.getTrue(), CI->getName());
        } else {
          NewCall = createSampleCmp1D(
              Builder, Env, ImageIndex, SamplerIndex, U, D.DUdX, D.DUdY, Lod,
              Builder.getInt1(!UsesDerivatives), CI->getArgOperand(3), Bias,
              OffsetX, MinLodClamp, Builder.getTrue(), CI->getName());
        }
      } else {
        Value *V = Builder.CreateExtractElement(Coord, uint64_t{1});
        Value *OffsetY = wrapTexelOffset(Builder, Offset, 1);
        SampleDerivatives D =
            IsComparisonGrad ? SampleDerivatives{Grad(false, 0), Grad(true, 0),
                                                 Grad(false, 1), Grad(true, 1)}
            : UsesDerivatives
                ? getOrSynthesizeSample2DDerivatives(Builder, F, U, V)
                : SampleDerivatives{Zero, Zero, Zero, Zero};
        if (Kind == dxil::ResourceKind::Texture2DArray) {
          Value *Layer = Builder.CreateExtractElement(Coord, uint64_t{2});
          NewCall = createSampleCmpArray2D(
              Builder, Env, ImageIndex, SamplerIndex, U, V, Layer, D.DUdX,
              D.DUdY, D.DVdX, D.DVdY, Lod, Builder.getInt1(!UsesDerivatives),
              CI->getArgOperand(3), Bias, OffsetX, OffsetY, MinLodClamp,
              Builder.getTrue(), CI->getName());
        } else {
          NewCall = createSampleCmp2D(
              Builder, Env, ImageIndex, SamplerIndex, U, V, D.DUdX, D.DUdY,
              D.DVdX, D.DVdY, Lod, Builder.getInt1(!UsesDerivatives),
              CI->getArgOperand(3), Bias, OffsetX, OffsetY, MinLodClamp,
              Builder.getTrue(), CI->getName());
        }
      }
      CI->replaceAllUsesWith(NewCall);
      CI->eraseFromParent();
      SampleHandles.insert(Image);
      SampleHandles.insert(*Sampler);
      UsesSamplerHeap = true;
      Changed = true;
      continue;
    }
    if (ID == Intrinsic::dx_resource_calculate_lod ||
        ID == Intrinsic::dx_resource_calculate_lod_unclamped) {
      auto Img = classifyLodImageHandle(CI->getArgOperand(0));
      std::optional<CallInst *> Sampler =
          classifySamplerHandle(CI->getArgOperand(1));
      if (!Img || !Sampler)
        continue;
      auto [ImageHandleCall, Kind] = *Img;
      IRBuilder<> Builder(CI);
      Value *Coord = CI->getArgOperand(2);
      Value *ImageIndex = ImageHandleCall->getArgOperand(0);
      Value *SamplerIndex = (*Sampler)->getArgOperand(0);
      Value *C0 = Coord->getType()->isVectorTy()
                      ? Builder.CreateExtractElement(Coord, uint64_t{0})
                      : Coord;
      CallInst *Query;
      if (Kind == dxil::ResourceKind::Texture1D ||
          Kind == dxil::ResourceKind::Texture1DArray) {
        SampleDerivatives1D D =
            getOrSynthesizeSample1DDerivatives(Builder, *CI->getFunction(), C0);
        Query = createQueryLod1D(Builder, Env, ImageIndex, SamplerIndex, D.DUdX,
                                 D.DUdY, Builder.getTrue(), "querylod1d");
      } else if (Kind == dxil::ResourceKind::Texture3D) {
        Value *C1 = Builder.CreateExtractElement(Coord, uint64_t{1});
        Value *C2 = Builder.CreateExtractElement(Coord, uint64_t{2});
        SampleDerivatives1D UD =
            getOrSynthesizeSample1DDerivatives(Builder, *CI->getFunction(), C0);
        SampleDerivatives1D VD =
            getOrSynthesizeSample1DDerivatives(Builder, *CI->getFunction(), C1);
        SampleDerivatives1D WD =
            getOrSynthesizeSample1DDerivatives(Builder, *CI->getFunction(), C2);
        Query = createQueryLod3D(Builder, Env, ImageIndex, SamplerIndex,
                                 UD.DUdX, UD.DUdY, VD.DUdX, VD.DUdY, WD.DUdX,
                                 WD.DUdY, Builder.getTrue(), "querylod3d");
      } else if (Kind == dxil::ResourceKind::TextureCube ||
                 Kind == dxil::ResourceKind::TextureCubeArray) {
        Value *C1 = Builder.CreateExtractElement(Coord, uint64_t{1});
        Value *C2 = Builder.CreateExtractElement(Coord, uint64_t{2});
        CubeDirectionDerivatives CD = getOrSynthesizeSampleCubeDerivatives(
            Builder, *CI->getFunction(), C0, C1, C2);
        Query = createQueryLodCube(Builder, Env, ImageIndex, SamplerIndex, C0,
                                   C1, C2, CD.DDirXdX, CD.DDirXdY, CD.DDirYdX,
                                   CD.DDirYdY, CD.DDirZdX, CD.DDirZdY,
                                   Builder.getTrue(), "querylodcube");
      } else {
        Value *C1 = Builder.CreateExtractElement(Coord, uint64_t{1});
        SampleDerivatives D = getOrSynthesizeSample2DDerivatives(
            Builder, *CI->getFunction(), C0, C1);
        Query = createQueryLod2D(Builder, Env, ImageIndex, SamplerIndex, D.DUdX,
                                 D.DUdY, D.DVdX, D.DVdY, Builder.getTrue(),
                                 "querylod2d");
      }
      // Lane 0 is the clamped level, lane 1 the raw unclamped LOD.
      Value *Lod = Builder.CreateExtractElement(
          Query, ID == Intrinsic::dx_resource_calculate_lod ? uint64_t{0}
                                                            : uint64_t{1});
      Lod->takeName(CI);
      CI->replaceAllUsesWith(Lod);
      CI->eraseFromParent();
      SampleHandles.insert(ImageHandleCall);
      SampleHandles.insert(*Sampler);
      UsesSamplerHeap = true;
      Changed = true;
      continue;
    }
    if (ID != Intrinsic::dx_resource_sample)
      continue;

    IRBuilder<> Builder(CI);
    Value *Mask = Builder.getTrue();

    // Legacy implicit 2D/cube Sample: (handle, sampler, coord, offset).
    std::optional<ImageHandle> Img = classifyImageHandle(CI->getArgOperand(0));
    std::optional<CallInst *> Sampler =
        classifySamplerHandle(CI->getArgOperand(1));
    if (!Img || !Sampler || !isZeroOffset(CI->getArgOperand(3)) ||
        !CI->getType()->getScalarType()->isFloatTy())
      continue;
    // Erased below once unused: a dead handle with a non-uniform heap index
    // would otherwise reach `feme-cpu-simdize` as a divergent call.
    SampleHandles.insert(Img->HandleFromHeap);
    SampleHandles.insert(*Sampler);

    Value *Coord = CI->getArgOperand(2);
    Value *Lod = ConstantFP::get(Builder.getFloatTy(), 0.0);
    Value *UseExplicitLod = Builder.getFalse();
    Value *ImageIndex = Img->HandleFromHeap->getArgOperand(0);
    Value *SamplerIndex = (*Sampler)->getArgOperand(0);

    CallInst *NewCall;
    switch (Img->Shape) {
    case ImageShape::Plain2D: {
      Value *U = Builder.CreateExtractElement(Coord, uint64_t{0});
      Value *V = Builder.CreateExtractElement(Coord, uint64_t{1});
      SampleDerivatives D =
          getOrSynthesizeSample2DDerivatives(Builder, *CI->getFunction(), U, V);
      // DXIL's own `Texture2D::Sample` offset/clamp overloads are not
      // threaded through this pass yet (the `isZeroOffset` gate above
      // already requires the offset operand to be compile-time zero
      // before reaching here) -- pass zero offset and a negative-infinity
      // (no-op) `MinLodClamp` constant, matching roadmap L26's SPIR-V-only
      // scope for ordinary sampling. SampleBias uses its dedicated path
      // above; Sample retains zero bias here. SampleLevel uses the shared path.
      Value *ZeroOffset = Builder.getInt32(0);
      Value *NoMinLodClamp = ConstantFP::getInfinity(Builder.getFloatTy(),
                                                     /*Negative=*/true);
      Value *ZeroBias = ConstantFP::get(Builder.getFloatTy(), 0.0);
      NewCall = createSample2D(Builder, Env, ImageIndex, SamplerIndex, U, V,
                               D.DUdX, D.DUdY, D.DVdX, D.DVdY, Lod,
                               UseExplicitLod, ZeroBias, ZeroOffset,
                               ZeroOffset, NoMinLodClamp, Mask,
                               CI->getName());
      break;
    }
    case ImageShape::Array2D: {
      Value *U = Builder.CreateExtractElement(Coord, uint64_t{0});
      Value *V = Builder.CreateExtractElement(Coord, uint64_t{1});
      Value *Layer = Builder.CreateExtractElement(Coord, uint64_t{2});
      // Roadmap L60(a): mirror Plain2D's own derivative synthesis above
      // -- Array2D now threads a real screen-space derivative pair
      // through too.
      SampleDerivatives D =
          getOrSynthesizeSample2DDerivatives(Builder, *CI->getFunction(), U, V);
      // Ordinary Sample retains zero bias/offset and no shader
      // clamp here. SampleBias uses its dedicated path above.
      Value *ZeroOffset = Builder.getInt32(0);
      Value *NoMinLodClamp = ConstantFP::getInfinity(Builder.getFloatTy(),
                                                     /*Negative=*/true);
      Value *ZeroBias = ConstantFP::get(Builder.getFloatTy(), 0.0);
      NewCall = createSample2DArray(
          Builder, Env, ImageIndex, SamplerIndex, U, V, Layer, D.DUdX, D.DUdY,
          D.DVdX, D.DVdY, Lod, UseExplicitLod, ZeroBias, ZeroOffset, ZeroOffset,
          NoMinLodClamp, Mask, CI->getName());
      break;
    }
    case ImageShape::Cube: {
      Value *X = Builder.CreateExtractElement(Coord, uint64_t{0});
      Value *Y = Builder.CreateExtractElement(Coord, uint64_t{1});
      Value *Z = Builder.CreateExtractElement(Coord, uint64_t{2});
      // DXIL's own `TextureCube::Sample` clamp overload is not threaded
      // through this pass yet -- pass a negative-infinity (no-op)
      // `MinLodClamp` constant, matching roadmap L26's SPIR-V-only scope
      // so far.
      Value *NoMinLodClamp = ConstantFP::getInfinity(Builder.getFloatTy(),
                                                     /*Negative=*/true);
      // SampleBias is handled separately above; ordinary sampling has no bias.
      Value *ZeroBias = ConstantFP::get(Builder.getFloatTy(), 0.0);
      CubeDirectionDerivatives CD = getOrSynthesizeSampleCubeDerivatives(
          Builder, *CI->getFunction(), X, Y, Z);
      NewCall = createSampleCube(Builder, Env, ImageIndex, SamplerIndex, X, Y,
                                 Z, CD.DDirXdX, CD.DDirXdY, CD.DDirYdX,
                                 CD.DDirYdY, CD.DDirZdX, CD.DDirZdY, Lod,
                                 UseExplicitLod, ZeroBias, NoMinLodClamp, Mask,
                                 CI->getName());
      break;
    }
    case ImageShape::CubeArray: {
      Value *X = Builder.CreateExtractElement(Coord, uint64_t{0});
      Value *Y = Builder.CreateExtractElement(Coord, uint64_t{1});
      Value *Z = Builder.CreateExtractElement(Coord, uint64_t{2});
      Value *Layer = Builder.CreateExtractElement(Coord, uint64_t{3});
      // Ordinary Sample has no bias here; its clamp overload
      // is not yet threaded through. SampleBias is handled separately above.
      Value *NoMinLodClamp = ConstantFP::getInfinity(Builder.getFloatTy(),
                                                     /*Negative=*/true);
      Value *ZeroBias = ConstantFP::get(Builder.getFloatTy(), 0.0);
      // Roadmap L56: same derivative synthesis as Cube above.
      CubeDirectionDerivatives CD = getOrSynthesizeSampleCubeDerivatives(
          Builder, *CI->getFunction(), X, Y, Z);
      NewCall = createSampleCubeArray(Builder, Env, ImageIndex, SamplerIndex,
                                      X, Y, Z, CD.DDirXdX, CD.DDirXdY,
                                      CD.DDirYdX, CD.DDirYdY, CD.DDirZdX,
                                      CD.DDirZdY, Layer, Lod, UseExplicitLod,
                                      ZeroBias, NoMinLodClamp, Mask,
                                      CI->getName());
      break;
    }
    }
    CI->replaceAllUsesWith(narrowTexelResult(Builder, NewCall, CI->getType()));
    CI->eraseFromParent();
    Changed = true;
  }
  for (CallInst *Handle : SampleHandles)
    if (Handle->use_empty())
      Handle->eraseFromParent();
  return Changed;
}

/// Returns whether \p F contains any texture/sampler access
/// `lowerImageAccesses` might rewrite -- used only to decide whether a
/// function with no buffer handle of its own still needs its signature
/// grown for the image/sampler heap parameters.
bool hasImageAccesses(const Function &F) {
  for (const Instruction &I : instructions(F)) {
    const auto *CI = dyn_cast<CallInst>(&I);
    if (!CI)
      continue;
    Intrinsic::ID ID = getIntrinsicID(CI);
    if (const Function *Callee = CI->getCalledFunction();
        Callee &&
        Callee->getName().starts_with("feme.dx.resource.writefeedback.")) {
      auto IsHeapHandle = [](const Value *V) {
        const auto *Handle = dyn_cast<CallInst>(V);
        return Handle &&
               getIntrinsicID(Handle) == Intrinsic::dx_resource_handlefromheap;
      };
      if (IsHeapHandle(CI->getArgOperand(0)) &&
          IsHeapHandle(CI->getArgOperand(1)) &&
          classifySamplerHandle(const_cast<Value *>(CI->getArgOperand(2))))
        return true;
      continue;
    }
    if (isSupportedDXILImageAtomic(*CI) || isSupportedDXILGetDimensions(*CI) ||
        isSupportedDXILLoad(*CI) || isSupportedDXILStore(*CI) ||
        isSupportedDXILStoreSample(*CI) || isSupportedDXILSampleCmpLevel(*CI) ||
        isSupportedDXILSampleCmpBiasOrGrad(*CI) ||
        isSupportedDXILSampleLevel(*CI) || isSupportedDXILSample(*CI))
      return true;
    if (ID == Intrinsic::dx_resource_samplegrad ||
        ID == Intrinsic::dx_resource_samplegrad_clamp) {
      if (isSupportedDXILSampleGrad(*CI))
        return true;
      continue;
    }
    if (ID == Intrinsic::dx_resource_samplebias ||
        ID == Intrinsic::dx_resource_samplebias_clamp) {
      if (isSupportedDXILSampleBias(*CI))
        return true;
      continue;
    }
    if (ID == Intrinsic::dx_resource_samplecmp ||
        ID == Intrinsic::dx_resource_samplecmp_clamp) {
      if (isSupportedDXILSampleCmp(*CI))
        return true;
      continue;
    }
    if (ID == Intrinsic::dx_resource_samplecmplevelzero) {
      if (isSupportedDXILSampleCmpLevelZero(*CI))
        return true;
      continue;
    }
    if (ID == Intrinsic::dx_resource_gather ||
        ID == Intrinsic::dx_resource_gather_cmp) {
      if (isSupportedDXILGather(*CI))
        return true;
      continue;
    }
    if (ID == Intrinsic::dx_resource_calculate_lod ||
        ID == Intrinsic::dx_resource_calculate_lod_unclamped) {
      if (classifyLodImageHandle(CI->getArgOperand(0)) &&
          classifySamplerHandle(CI->getArgOperand(1)))
        return true;
      continue;
    }
    if (ID != Intrinsic::dx_resource_sample)
      continue;

    // Mirrors `lowerImageAccesses`'s own eligibility check exactly (without
    // mutating anything): a call this pass cannot actually rewrite (an
    // unsupported dimension, a non-constant/nonzero offset, ...) must not
    // count here, or the signature would grow every time this read-only
    // scan runs, including on the *already-grown* replacement function
    // `ResourceLoweringPass::run`'s module-function loop may revisit for a
    // handle it left deliberately unrewritten (see the header comment's
    // "per-access" note).
    auto Image = classifyImageHandle(CI->getArgOperand(0));
    if (Image && classifySamplerHandle(CI->getArgOperand(1)) &&
        isZeroOffset(CI->getArgOperand(3)) &&
        CI->getType()->getScalarType()->isFloatTy())
      return true;
  }
  return false;
}

/// A co-existing root-constant access's metadata contribution (see
/// `lowerFunctionResources`), or all zero if \p F has none.
struct RootConstantMetadata {
  uint32_t Size = 0;
  uint32_t Space = 0;
  uint32_t Register = 0;
};

/// Lowers every canonicalizable resource access \p F performs, returning the
/// rewritten function (a new one, since its signature grows), or nullptr if
/// \p F has no `handlefromheap` calls, no image/sampler access, or uses a
/// buffer resource kind this pass cannot model (see the header comment).
/// Statically-known heap indices found along the way are appended to
/// \p StaticHeapIndices; a co-existing root-constant access (see
/// RootConstantLowering.h), if any, is written to \p RootConstant.
Function *lowerFunctionResources(Function &F,
                                 SmallVectorImpl<uint32_t> &StaticHeapIndices,
                                 RootConstantMetadata &RootConstant,
                                 bool &UsesSamplerHeap) {
  if (F.isDeclaration())
    return nullptr;

  std::optional<SmallVector<HandleInfo, 4>> Handles = collectHandles(F);
  if (!Handles)
    return nullptr;
  bool HasImages = hasImageAccesses(F);
  if (Handles->empty() && !HasImages)
    return nullptr;

  ResourceCallEnv Env;
  Function *NewF = addResourceEnvParams(F, Env);

  for (const HandleInfo &Info : *Handles) {
    Value *DescriptorIndex = Info.Handle->getArgOperand(0);
    if (auto *ConstIdx = dyn_cast<ConstantInt>(DescriptorIndex))
      StaticHeapIndices.push_back(
          static_cast<uint32_t>(ConstIdx->getZExtValue()));
    lowerAccesses(Info, Env, DescriptorIndex);
  }

  if (HasImages) {
    ImageCallEnv ImgEnv;
    ImgEnv.ImageHeap = Env.ImageHeap;
    ImgEnv.ImageHeapCount = Env.ImageHeapCount;
    ImgEnv.SamplerHeap = Env.SamplerHeap;
    ImgEnv.SamplerHeapCount = Env.SamplerHeapCount;
    lowerImageAccesses(*NewF, ImgEnv, UsesSamplerHeap);
  }

  // A shader that also reads a recognized root-constant binding (see
  // "Root constants" in feme/docs/FeMeCPUDesign.md) has that access
  // finished here, reusing the `RootConstants`/`RootConstantSize`
  // parameters `addResourceEnvParams` above just added, rather than by
  // `feme::cpu::RootConstantLoweringPass` adding its own -- see
  // RootConstantLowering.h's file comment for why a function with any
  // bindless resource access of its own is handled this way instead.
  if (std::optional<RootConstantAccess> Access =
          matchRootConstantAccess(*NewF)) {
    RootConstant.Size = lowerRootConstantAccess(*Access, Env.RootConstants,
                                                Env.RootConstantSize);
    RootConstant.Space = Access->Space;
    RootConstant.Register = Access->Register;
  }

  return NewF;
}

/// Attaches the `!feme.cpu.resources` heap-usage metadata node "Heap usage
/// discovery" describes for \p F: its name, \p RootConstant's byte span
/// (0 if \p F has no co-existing root-constant access -- see
/// `lowerFunctionResources`), whether sampling uses the sampler
/// heap, \p
/// RootConstant's binding (space/register, both 0 if \p F has none), a
/// root-constant min offset (always 0: a DXIL root constant's own
/// register-bound view always starts its own span at byte 0, unlike a
/// SPIR-V push-constant block's own reflected struct, which may declare a
/// nonzero leading `layout(offset=N)` -- see
/// `feme::cpu::ResourceInfo::RootConstantMinOffset`'s own comment, roadmap
/// H6u), and the sorted, deduplicated statically-known heap indices the
/// shader reads through a constant descriptor index.
void attachResourceMetadata(Function &F,
                            SmallVectorImpl<uint32_t> &StaticHeapIndices,
                            const RootConstantMetadata &RootConstant,
                            bool UsesSamplerHeap) {
  llvm::sort(StaticHeapIndices);
  StaticHeapIndices.erase(llvm::unique(StaticHeapIndices),
                          StaticHeapIndices.end());

  LLVMContext &Ctx = F.getContext();
  Type *I32Ty = Type::getInt32Ty(Ctx);
  SmallVector<Metadata *, 8> Ops;
  Ops.push_back(MDString::get(Ctx, F.getName()));
  Ops.push_back(
      ConstantAsMetadata::get(ConstantInt::get(I32Ty, RootConstant.Size)));
  Ops.push_back(ConstantAsMetadata::get(
      ConstantInt::get(Type::getInt1Ty(Ctx), UsesSamplerHeap)));
  Ops.push_back(
      ConstantAsMetadata::get(ConstantInt::get(I32Ty, RootConstant.Space)));
  Ops.push_back(
      ConstantAsMetadata::get(ConstantInt::get(I32Ty, RootConstant.Register)));
  Ops.push_back(ConstantAsMetadata::get(ConstantInt::get(I32Ty, 0)));
  for (uint32_t Idx : StaticHeapIndices)
    Ops.push_back(ConstantAsMetadata::get(ConstantInt::get(I32Ty, Idx)));

  F.getParent()
      ->getOrInsertNamedMetadata("feme.cpu.resources")
      ->addOperand(MDNode::get(Ctx, Ops));
}

} // namespace

/// Returns whether a DXIL implicit-derivative operation in \p F is legal:
/// always in a pixel shader, and in compute, mesh and amplification shaders
/// from Shader Model 6.6 (the `feme.dxil.shader_model` entry attribute
/// `DXILMetadataRaising` records).
static bool allowsDXILImplicitDerivatives(const Function &F) {
  if (feme::getShaderStage(F) == feme::ShaderStage::Fragment)
    return true;
  VersionTuple Model;
  return stageHasImplicitDerivatives(F) &&
         !Model.tryParse(
             F.getFnAttribute("feme.dxil.shader_model").getValueAsString()) &&
         Model >= VersionTuple(6, 6);
}
static bool isSupportedDXILFloatingSample(const CallInst &CI,
                                          Intrinsic::ID BaseID) {
  Intrinsic::ID ID = getIntrinsicID(&CI);
  bool IsGrad = BaseID == Intrinsic::dx_resource_samplegrad;
  bool IsLevel = BaseID == Intrinsic::dx_resource_samplelevel;
  bool IsImplicit = BaseID == Intrinsic::dx_resource_sample;
  bool HasClamp = !IsLevel && !IsImplicit &&
                  ID == (IsGrad ? Intrinsic::dx_resource_samplegrad_clamp
                                : Intrinsic::dx_resource_samplebias_clamp);
  unsigned OffsetIdx = IsImplicit ? 3 : IsGrad ? 5 : 4;
  if ((ID != BaseID && !HasClamp) ||
      CI.arg_size() != OffsetIdx + (HasClamp ? 2u : 1u) ||
      (HasClamp && !CI.getArgOperand(OffsetIdx + 1)->getType()->isFloatTy()) ||
      (!IsGrad && !IsImplicit &&
       !CI.getArgOperand(3)->getType()->isFloatTy()) ||
      (!IsGrad && !IsLevel &&
       !allowsDXILImplicitDerivatives(*CI.getFunction())))
    return false;
  auto *Image = dyn_cast<CallInst>(CI.getArgOperand(0));
  auto Sampler = classifySamplerHandle(CI.getArgOperand(1));
  auto *TextureTy =
      dyn_cast<dxil::TextureExtType>(CI.getArgOperand(0)->getType());
  if (!Image ||
      getIntrinsicID(Image) != Intrinsic::dx_resource_handlefromheap ||
      !TextureTy || !Sampler)
    return false;
  auto *SamplerTy = cast<dxil::SamplerExtType>(CI.getArgOperand(1)->getType());
  if (TextureTy->getNumTypeParameters() != 1 ||
      TextureTy->getNumIntParameters() != 4 ||
      SamplerTy->getNumIntParameters() != 1 ||
      SamplerTy->getSamplerType() != dxil::SamplerType::Default)
    return false;
  // Shader Model 6.7 samples integer textures too; the result's scalar is
  // the texture's own.
  Type *ScalarTy = TextureTy->getTypeParameter(0)->getScalarType();
  if (!ScalarTy->isFloatTy() && !ScalarTy->isIntegerTy(32))
    return false;
  unsigned TextureWidth =
      getTexelWidth(TextureTy->getTypeParameter(0), ScalarTy);
  unsigned ResultWidth = getTexelWidth(CI.getType(), ScalarTy);
  auto Kind = TextureTy->getDimension();
  unsigned NumCoords;
  switch (Kind) {
  case dxil::ResourceKind::Texture1D:
    NumCoords = 1;
    break;
  case dxil::ResourceKind::Texture1DArray:
  case dxil::ResourceKind::Texture2D:
    NumCoords = 2;
    break;
  case dxil::ResourceKind::Texture2DArray:
  case dxil::ResourceKind::Texture3D:
  case dxil::ResourceKind::TextureCube:
    NumCoords = 3;
    break;
  case dxil::ResourceKind::TextureCubeArray:
    NumCoords = 4;
    break;
  default:
    return false;
  }
  bool Is1D = Kind == dxil::ResourceKind::Texture1D ||
              Kind == dxil::ResourceKind::Texture1DArray;
  bool IsCube = Kind == dxil::ResourceKind::TextureCube ||
                Kind == dxil::ResourceKind::TextureCubeArray;
  // Float implicit 2D and cube samples with a zero offset take the dedicated
  // implicit-sample lowering instead.
  if (IsImplicit && !Is1D && Kind != dxil::ResourceKind::Texture3D &&
      ScalarTy->isFloatTy() &&
      (IsCube || isZeroOffset(CI.getArgOperand(OffsetIdx))))
    return false;
  LLVMContext &Ctx = CI.getContext();
  Type *CoordTy = Type::getFloatTy(Ctx);
  if (NumCoords != 1)
    CoordTy = FixedVectorType::get(CoordTy, NumCoords);
  Type *GradTy = Type::getFloatTy(Ctx);
  if (!Is1D)
    GradTy = FixedVectorType::get(
        GradTy, IsCube || Kind == dxil::ResourceKind::Texture3D ? 3 : 2);
  if (IsGrad && (CI.getArgOperand(3)->getType() != GradTy ||
                 CI.getArgOperand(4)->getType() != GradTy))
    return false;
  Type *OffsetTy = Type::getInt32Ty(Ctx);
  unsigned NumOffsets = Kind == dxil::ResourceKind::Texture3D ? 3 : 2;
  if (!IsCube && !Is1D)
    OffsetTy = FixedVectorType::get(Type::getInt32Ty(Ctx), NumOffsets);
  if (!TextureWidth || !ResultWidth || ResultWidth > TextureWidth ||
      CI.getArgOperand(2)->getType() != CoordTy ||
      CI.getArgOperand(OffsetIdx)->getType() != OffsetTy)
    return false;
  // Shader Model 6.7 offsets may be non-immediate; cubes take none.
  auto *Offset = dyn_cast<Constant>(CI.getArgOperand(OffsetIdx));
  if (IsCube)
    return Offset && (isa<UndefValue>(Offset) || Offset->isNullValue());
  return true;
}

bool feme::cpu::isSupportedDXILSampleBias(const CallInst &CI) {
  return isSupportedDXILFloatingSample(CI, Intrinsic::dx_resource_samplebias);
}

bool feme::cpu::isSupportedDXILSampleGrad(const CallInst &CI) {
  return isSupportedDXILFloatingSample(CI, Intrinsic::dx_resource_samplegrad);
}

bool feme::cpu::isSupportedDXILSampleLevel(const CallInst &CI) {
  return isSupportedDXILFloatingSample(CI, Intrinsic::dx_resource_samplelevel);
}

bool feme::cpu::isSupportedDXILSample(const CallInst &CI) {
  return isSupportedDXILFloatingSample(CI, Intrinsic::dx_resource_sample);
}

bool feme::cpu::isSupportedDXILGetDimensions(const CallInst &CI) {
  Intrinsic::ID ID = getIntrinsicID(&CI);
  bool WithLevelsX = ID == Intrinsic::dx_resource_getdimensions_levels_x;
  bool WithLevelsXYZ = ID == Intrinsic::dx_resource_getdimensions_levels_xyz;
  bool WithLevels = WithLevelsX || WithLevelsXYZ ||
                    ID == Intrinsic::dx_resource_getdimensions_levels_xy;
  bool WithSamplesXY = ID == Intrinsic::dx_resource_getdimensions_samples_xy;
  bool WithSamplesXYZ = ID == Intrinsic::dx_resource_getdimensions_samples_xyz;
  if ((ID != Intrinsic::dx_resource_getdimensions_x &&
       ID != Intrinsic::dx_resource_getdimensions_xy &&
       ID != Intrinsic::dx_resource_getdimensions_xyz && !WithLevels &&
       !WithSamplesXY && !WithSamplesXYZ) ||
      CI.arg_size() != (WithLevels ? 2u : 1u))
    return false;
  auto *Image = dyn_cast<CallInst>(CI.getArgOperand(0));
  auto *Ty = dyn_cast<TargetExtType>(CI.getArgOperand(0)->getType());
  if (!Image ||
      getIntrinsicID(Image) != Intrinsic::dx_resource_handlefromheap || !Ty ||
      !isa<dxil::TextureExtType, dxil::MSTextureExtType>(Ty) ||
      Ty->getNumTypeParameters() != 1 || Ty->getNumIntParameters() != 4)
    return false;
  Type *ScalarTy = Ty->getTypeParameter(0)->getScalarType();
  if ((!ScalarTy->isFloatTy() && !ScalarTy->isIntegerTy(32)) ||
      !getTexelWidth(Ty->getTypeParameter(0), ScalarTy))
    return false;
  if (auto *MSTy = dyn_cast<dxil::MSTextureExtType>(Ty)) {
    if (WithLevels)
      return false;
    if (MSTy->getDimension() == dxil::ResourceKind::Texture2DMS)
      return ID == Intrinsic::dx_resource_getdimensions_x ||
             ID == Intrinsic::dx_resource_getdimensions_xy || WithSamplesXY;
    if (MSTy->getDimension() == dxil::ResourceKind::Texture2DMSArray)
      return ID == Intrinsic::dx_resource_getdimensions_x ||
             ID == Intrinsic::dx_resource_getdimensions_xy ||
             ID == Intrinsic::dx_resource_getdimensions_xyz || WithSamplesXYZ;
    return false;
  }
  if (WithSamplesXY || WithSamplesXYZ)
    return false;
  auto *TextureTy = cast<dxil::TextureExtType>(Ty);
  auto Kind = TextureTy->getDimension();
  if ((Kind == dxil::ResourceKind::TextureCube ||
       Kind == dxil::ResourceKind::TextureCubeArray) &&
      TextureTy->isWriteable())
    return false;
  if (WithLevels && (TextureTy->isWriteable() ||
                     !CI.getArgOperand(1)->getType()->isIntegerTy(32) ||
                     isa<UndefValue>(CI.getArgOperand(1))))
    return false;
  if (WithLevelsX && Kind != dxil::ResourceKind::Texture1D)
    return false;
  if (ID == Intrinsic::dx_resource_getdimensions_levels_xy &&
      Kind != dxil::ResourceKind::Texture2D &&
      Kind != dxil::ResourceKind::Texture1DArray &&
      Kind != dxil::ResourceKind::TextureCube)
    return false;
  if ((WithLevelsXYZ || ID == Intrinsic::dx_resource_getdimensions_xyz) &&
      Kind != dxil::ResourceKind::Texture2DArray &&
      Kind != dxil::ResourceKind::Texture3D &&
      Kind != dxil::ResourceKind::TextureCubeArray)
    return false;
  if ((Kind != dxil::ResourceKind::Texture1D &&
       Kind != dxil::ResourceKind::Texture1DArray &&
       Kind != dxil::ResourceKind::Texture2D &&
       Kind != dxil::ResourceKind::Texture2DArray &&
       Kind != dxil::ResourceKind::Texture3D &&
       Kind != dxil::ResourceKind::TextureCube &&
       Kind != dxil::ResourceKind::TextureCubeArray) ||
      (Kind == dxil::ResourceKind::Texture1D &&
       ID != Intrinsic::dx_resource_getdimensions_x && !WithLevelsX))
    return false;
  return true;
}

bool feme::cpu::isSupportedDXILLoad(const CallInst &CI) {
  bool IsMS = getIntrinsicID(&CI) == Intrinsic::dx_resource_load_ms;
  if ((!IsMS && getIntrinsicID(&CI) != Intrinsic::dx_resource_load_level) ||
      CI.arg_size() != 4)
    return false;
  auto *Image = dyn_cast<CallInst>(CI.getArgOperand(0));
  auto *Ty = dyn_cast<TargetExtType>(CI.getArgOperand(0)->getType());
  if (!Image ||
      getIntrinsicID(Image) != Intrinsic::dx_resource_handlefromheap || !Ty ||
      (IsMS ? !isa<dxil::MSTextureExtType>(Ty)
            : !isa<dxil::TextureExtType>(Ty)) ||
      Ty->getNumTypeParameters() != 1 || Ty->getNumIntParameters() != 4)
    return false;
  auto Kind = static_cast<dxil::ResourceKind>(Ty->getIntParameter(3));
  bool Is1D = Kind == dxil::ResourceKind::Texture1D ||
              Kind == dxil::ResourceKind::Texture1DArray;
  bool Is2D = IsMS ? Kind == dxil::ResourceKind::Texture2DMS ||
                         Kind == dxil::ResourceKind::Texture2DMSArray
                   : Kind == dxil::ResourceKind::Texture2D ||
                         Kind == dxil::ResourceKind::Texture2DArray;
  if (IsMS && !Is2D)
    return false;
  if (!Is1D && !Is2D && Kind != dxil::ResourceKind::Texture3D)
    return false;
  Type *ScalarTy = Ty->getTypeParameter(0)->getScalarType();
  if (!ScalarTy->isFloatTy() && !ScalarTy->isIntegerTy(32))
    return false;
  unsigned TextureWidth = getTexelWidth(Ty->getTypeParameter(0), ScalarTy);
  unsigned ResultWidth = getTexelWidth(CI.getType(), ScalarTy);
  Type *IntTy = Type::getInt32Ty(CI.getContext());
  Type *CoordTy =
      Kind == dxil::ResourceKind::Texture1D
          ? IntTy
          : FixedVectorType::get(
                IntTy, Is1D || Kind == dxil::ResourceKind::Texture2D ||
                               Kind == dxil::ResourceKind::Texture2DMS
                           ? 2
                           : 3);
  Type *OffsetTy = Is1D ? IntTy : FixedVectorType::get(IntTy, Is2D ? 2 : 3);
  if (!TextureWidth || !ResultWidth || ResultWidth > TextureWidth ||
      CI.getArgOperand(1)->getType() != CoordTy ||
      !CI.getArgOperand(2)->getType()->isIntegerTy(32) ||
      CI.getArgOperand(3)->getType() != OffsetTy)
    return false;
  // Shader Model 6.7 offsets may be non-immediate.
  return true;
}

bool feme::cpu::isSupportedDXILImageAtomic(const CallInst &CI) {
  if (getIntrinsicID(&CI) != Intrinsic::dx_resource_getpointer ||
      CI.arg_size() != 2 || CI.use_empty())
    return false;
  auto *Image = dyn_cast<CallInst>(CI.getArgOperand(0));
  auto *Ty = dyn_cast<dxil::TextureExtType>(CI.getArgOperand(0)->getType());
  if (!Image ||
      getIntrinsicID(Image) != Intrinsic::dx_resource_handlefromheap || !Ty ||
      Ty->getNumTypeParameters() != 1 || Ty->getNumIntParameters() != 4 ||
      !Ty->isWriteable() ||
      !(Ty->getResourceType()->isIntegerTy(32) ||
        Ty->getResourceType()->isFloatTy()))
    return false;
  auto Kind = Ty->getDimension();
  bool Is1D = Kind == dxil::ResourceKind::Texture1D ||
              Kind == dxil::ResourceKind::Texture1DArray;
  bool Is2D = Kind == dxil::ResourceKind::Texture2D ||
              Kind == dxil::ResourceKind::Texture2DArray;
  if (!Is1D && !Is2D && Kind != dxil::ResourceKind::Texture3D)
    return false;
  Type *IntTy = Type::getInt32Ty(CI.getContext());
  Type *CoordTy =
      Kind == dxil::ResourceKind::Texture1D
          ? IntTy
          : FixedVectorType::get(
                IntTy, Is1D || Kind == dxil::ResourceKind::Texture2D ? 2 : 3);
  if (CI.getArgOperand(1)->getType() != CoordTy)
    return false;
  // SM 6.6 64-bit typed atomics address an 8-byte texel through an i32-typed
  // handle (DXC records a `uint64_t` texture's component type as U32).
  bool AllowI64 = Ty->getResourceType()->isIntegerTy(32);
  for (const User *U : CI.users()) {
    if (auto *RMW = dyn_cast<AtomicRMWInst>(U)) {
      if (!isSupportedAtomicRMW(*RMW, CI, AllowI64))
        return false;
    } else if (auto *Cmp = dyn_cast<AtomicCmpXchgInst>(U)) {
      if (!isSupportedAtomicCmpXchg(*Cmp, CI, AllowI64))
        return false;
    } else
      return false;
  }
  return true;
}

bool feme::cpu::isSupportedDXILStore(const CallInst &CI) {
  if (getIntrinsicID(&CI) != Intrinsic::dx_resource_store_texture ||
      CI.arg_size() != 3)
    return false;
  auto *Image = dyn_cast<CallInst>(CI.getArgOperand(0));
  auto *Ty = dyn_cast<dxil::TextureExtType>(CI.getArgOperand(0)->getType());
  if (!Image ||
      getIntrinsicID(Image) != Intrinsic::dx_resource_handlefromheap || !Ty ||
      Ty->getNumTypeParameters() != 1 || Ty->getNumIntParameters() != 4 ||
      !Ty->isWriteable())
    return false;
  auto Kind = Ty->getDimension();
  bool Is1D = Kind == dxil::ResourceKind::Texture1D ||
              Kind == dxil::ResourceKind::Texture1DArray;
  bool Is2D = Kind == dxil::ResourceKind::Texture2D ||
              Kind == dxil::ResourceKind::Texture2DArray;
  if (!Is1D && !Is2D && Kind != dxil::ResourceKind::Texture3D)
    return false;
  Type *TexelTy = Ty->getResourceType();
  Type *ScalarTy = TexelTy->getScalarType();
  if ((!ScalarTy->isFloatTy() && !ScalarTy->isIntegerTy(32)) ||
      !getTexelWidth(TexelTy, ScalarTy) ||
      CI.getArgOperand(2)->getType() != TexelTy)
    return false;
  Type *IntTy = Type::getInt32Ty(CI.getContext());
  Type *CoordTy =
      Kind == dxil::ResourceKind::Texture1D
          ? IntTy
          : FixedVectorType::get(
                IntTy, Is1D || Kind == dxil::ResourceKind::Texture2D ? 2 : 3);
  return CI.getArgOperand(1)->getType() == CoordTy;
}

static bool isSupportedDXILComparisonSample(const CallInst &CI) {
  if (!CI.getType()->isFloatTy() ||
      !CI.getArgOperand(3)->getType()->isFloatTy())
    return false;
  auto *TextureTy =
      dyn_cast<dxil::TextureExtType>(CI.getArgOperand(0)->getType());
  auto *SamplerTy =
      dyn_cast<dxil::SamplerExtType>(CI.getArgOperand(1)->getType());
  if (!TextureTy || TextureTy->getNumTypeParameters() != 1 ||
      TextureTy->getNumIntParameters() != 4 ||
      !TextureTy->getTypeParameter(0)->getScalarType()->isFloatTy() ||
      (TextureTy->getDimension() != dxil::ResourceKind::Texture1D &&
       TextureTy->getDimension() != dxil::ResourceKind::Texture1DArray &&
       TextureTy->getDimension() != dxil::ResourceKind::Texture2D &&
       TextureTy->getDimension() != dxil::ResourceKind::Texture2DArray &&
       TextureTy->getDimension() != dxil::ResourceKind::TextureCube &&
       TextureTy->getDimension() != dxil::ResourceKind::TextureCubeArray) ||
      !SamplerTy || SamplerTy->getNumIntParameters() != 1 ||
      SamplerTy->getSamplerType() != dxil::SamplerType::Comparison ||
      getIntrinsicID(CI.getArgOperand(0)) !=
          Intrinsic::dx_resource_handlefromheap ||
      !classifySamplerHandle(CI.getArgOperand(1)))
    return false;
  LLVMContext &Ctx = CI.getContext();
  bool Is1D = TextureTy->getDimension() == dxil::ResourceKind::Texture1D ||
              TextureTy->getDimension() == dxil::ResourceKind::Texture1DArray;
  bool IsCube =
      TextureTy->getDimension() == dxil::ResourceKind::TextureCube ||
      TextureTy->getDimension() == dxil::ResourceKind::TextureCubeArray;
  bool IsArray =
      TextureTy->getDimension() == dxil::ResourceKind::Texture1DArray ||
      TextureTy->getDimension() == dxil::ResourceKind::Texture2DArray ||
      TextureTy->getDimension() == dxil::ResourceKind::TextureCubeArray;
  unsigned NumCoords = (IsCube ? 3 : Is1D ? 1 : 2) + (IsArray ? 1 : 0);
  Type *CoordTy = NumCoords == 1
                      ? Type::getFloatTy(Ctx)
                      : FixedVectorType::get(Type::getFloatTy(Ctx), NumCoords);
  Type *OffsetTy = Type::getInt32Ty(Ctx);
  if (!Is1D && !IsCube)
    OffsetTy = FixedVectorType::get(Type::getInt32Ty(Ctx), 2);
  if (CI.getArgOperand(2)->getType() != CoordTy ||
      CI.getArgOperand(4)->getType() != OffsetTy)
    return false;
  // Shader Model 6.7 offsets may be non-immediate; cubes take none.
  auto *Offset = dyn_cast<Constant>(CI.getArgOperand(4));
  if (IsCube)
    return Offset && (isa<UndefValue>(Offset) || Offset->isNullValue());
  return true;
}

bool feme::cpu::isSupportedDXILSampleCmpLevelZero(const CallInst &CI) {
  return getIntrinsicID(&CI) == Intrinsic::dx_resource_samplecmplevelzero &&
         CI.arg_size() == 5 && isSupportedDXILComparisonSample(CI);
}

bool feme::cpu::isSupportedDXILSampleCmpLevel(const CallInst &CI) {
  return isFemeDXResourceCall(CI, "samplecmplevel") && CI.arg_size() == 6 &&
         CI.getArgOperand(5)->getType()->isFloatTy() &&
         isSupportedDXILComparisonSample(CI);
}

bool feme::cpu::isSupportedDXILSampleCmpBiasOrGrad(const CallInst &CI) {
  bool IsGrad = isFemeDXResourceCall(CI, "samplecmpgrad");
  if ((!IsGrad && !isFemeDXResourceCall(CI, "samplecmpbias")) ||
      CI.arg_size() != (IsGrad ? 8u : 7u) ||
      !CI.getArgOperand(CI.arg_size() - 1)->getType()->isFloatTy() ||
      !isSupportedDXILComparisonSample(CI))
    return false;
  if (!IsGrad)
    return CI.getArgOperand(5)->getType()->isFloatTy() &&
           allowsDXILImplicitDerivatives(*CI.getFunction());
  // One gradient component per spatial coordinate (no array layer).
  auto *TextureTy = cast<dxil::TextureExtType>(CI.getArgOperand(0)->getType());
  dxil::ResourceKind Kind = TextureTy->getDimension();
  unsigned NumGrad = Kind == dxil::ResourceKind::Texture1D ||
                             Kind == dxil::ResourceKind::Texture1DArray
                         ? 1
                     : Kind == dxil::ResourceKind::TextureCube ||
                             Kind == dxil::ResourceKind::TextureCubeArray
                         ? 3
                         : 2;
  Type *FloatTy = Type::getFloatTy(CI.getContext());
  Type *GradTy =
      NumGrad == 1 ? FloatTy : FixedVectorType::get(FloatTy, NumGrad);
  return CI.getArgOperand(5)->getType() == GradTy &&
         CI.getArgOperand(6)->getType() == GradTy;
}

bool feme::cpu::isSupportedDXILStoreSample(const CallInst &CI) {
  if (!isFemeDXResourceCall(CI, "storesample") || CI.arg_size() != 4)
    return false;
  auto *Image = dyn_cast<CallInst>(CI.getArgOperand(0));
  auto *Ty = dyn_cast<dxil::MSTextureExtType>(CI.getArgOperand(0)->getType());
  if (!Image ||
      getIntrinsicID(Image) != Intrinsic::dx_resource_handlefromheap || !Ty ||
      Ty->getNumTypeParameters() != 1 || Ty->getNumIntParameters() != 4 ||
      !Ty->isWriteable() ||
      (Ty->getDimension() != dxil::ResourceKind::Texture2DMS &&
       Ty->getDimension() != dxil::ResourceKind::Texture2DMSArray))
    return false;
  Type *TexelTy = Ty->getResourceType();
  Type *ScalarTy = TexelTy->getScalarType();
  return (ScalarTy->isFloatTy() || ScalarTy->isIntegerTy(32)) &&
         getTexelWidth(TexelTy, ScalarTy) &&
         CI.getArgOperand(1)->getType() ==
             FixedVectorType::get(
                 Type::getInt32Ty(CI.getContext()),
                 Ty->getDimension() == dxil::ResourceKind::Texture2DMS ? 2
                                                                       : 3) &&
         CI.getArgOperand(2)->getType() == TexelTy &&
         CI.getArgOperand(3)->getType()->isIntegerTy(32);
}

bool feme::cpu::isSupportedDXILSampleCmp(const CallInst &CI) {
  Intrinsic::ID ID = getIntrinsicID(&CI);
  bool HasClamp = ID == Intrinsic::dx_resource_samplecmp_clamp;
  if ((ID != Intrinsic::dx_resource_samplecmp && !HasClamp) ||
      CI.arg_size() != (HasClamp ? 6u : 5u) ||
      (HasClamp && !CI.getArgOperand(5)->getType()->isFloatTy()) ||
      !allowsDXILImplicitDerivatives(*CI.getFunction()))
    return false;
  return isSupportedDXILComparisonSample(CI);
}

bool feme::cpu::isSupportedDXILGather(const CallInst &CI) {
  Intrinsic::ID ID = getIntrinsicID(&CI);
  bool IsCmp = ID == Intrinsic::dx_resource_gather_cmp;
  if ((ID != Intrinsic::dx_resource_gather && !IsCmp) ||
      CI.arg_size() != (IsCmp ? 6u : 5u) ||
      getIntrinsicID(CI.getArgOperand(0)) !=
          Intrinsic::dx_resource_handlefromheap ||
      !classifySamplerHandle(CI.getArgOperand(1)))
    return false;
  auto *TextureTy =
      dyn_cast<dxil::TextureExtType>(CI.getArgOperand(0)->getType());
  auto *SamplerTy =
      dyn_cast<dxil::SamplerExtType>(CI.getArgOperand(1)->getType());
  auto *ResultTy = dyn_cast<FixedVectorType>(CI.getType());
  if (!TextureTy || TextureTy->getNumTypeParameters() != 1 ||
      TextureTy->getNumIntParameters() != 4 || !SamplerTy ||
      SamplerTy->getNumIntParameters() != 1 ||
      SamplerTy->getSamplerType() != (IsCmp ? dxil::SamplerType::Comparison
                                            : dxil::SamplerType::Default) ||
      !ResultTy || ResultTy->getNumElements() != 4)
    return false;
  Type *ScalarTy = ResultTy->getElementType();
  Type *TextureScalarTy = TextureTy->getTypeParameter(0)->getScalarType();
  // A 16-bit raw gather (Shader Model 6.7) fetches 32-bit words.
  bool IsI16 =
      !IsCmp && TextureScalarTy->isIntegerTy(16) && ScalarTy->isIntegerTy(32);
  if ((TextureScalarTy != ScalarTy && !IsI16) ||
      !(ScalarTy->isFloatTy() || (!IsCmp && ScalarTy->isIntegerTy(32))) ||
      (IsCmp && !CI.getArgOperand(3)->getType()->isFloatTy()))
    return false;
  unsigned NumCoords;
  switch (TextureTy->getDimension()) {
  case dxil::ResourceKind::Texture2D:
    NumCoords = 2;
    break;
  case dxil::ResourceKind::Texture2DArray:
  case dxil::ResourceKind::TextureCube:
    NumCoords = 3;
    break;
  case dxil::ResourceKind::TextureCubeArray:
    NumCoords = 4;
    break;
  default:
    return false;
  }
  LLVMContext &Ctx = CI.getContext();
  bool IsCube =
      TextureTy->getDimension() == dxil::ResourceKind::TextureCube ||
      TextureTy->getDimension() == dxil::ResourceKind::TextureCubeArray;
  Value *Offset = CI.getArgOperand(IsCmp ? 5 : 4);
  if (CI.getArgOperand(2)->getType() !=
      FixedVectorType::get(Type::getFloatTy(Ctx), NumCoords))
    return false;
  if (IsCube) {
    auto *C = dyn_cast<Constant>(Offset);
    return C && (isa<UndefValue>(C) || C->isNullValue());
  }
  return Offset->getType() == FixedVectorType::get(Type::getInt32Ty(Ctx), 2);
}

/// Replaces every `llvm.dx.resource.nonuniformindex` call with its own index
/// operand. The marker only tells a GPU backend that a descriptor index may
/// diverge across a wave; the CPU target evaluates every lane's index
/// independently regardless, so it carries no information anything below this
/// point needs (see the "Resource Model" section of
/// feme/docs/FeMeCPUDesign.md).
static bool stripNonUniformIndexMarkers(Module &M) {
  Function *F = M.getFunction(
      Intrinsic::getName(Intrinsic::dx_resource_nonuniformindex));
  if (!F)
    return false;

  for (User *U : llvm::make_early_inc_range(F->users())) {
    auto *CI = dyn_cast<CallInst>(U);
    if (!CI || CI->getCalledFunction() != F)
      continue;
    CI->replaceAllUsesWith(CI->getArgOperand(0));
    CI->eraseFromParent();
  }
  if (F->isDeclaration() && F->use_empty())
    F->eraseFromParent();
  return true;
}

/// Finds the lowered access a `feme.residency.status` marker's operand was
/// derived from, looking through the extracts, shuffles, inserts and casts
/// that reshape an access's result. An insert's base operand is searched
/// before its inserted element, so a multi-call load resolves to the call for
/// its first component, the access's first address.
static CallInst *findResidencySource(Value *V,
                                     SmallPtrSetImpl<Value *> &Visited) {
  if (!Visited.insert(V).second)
    return nullptr;
  auto *I = dyn_cast<Instruction>(V);
  if (!I)
    return nullptr;
  if (auto *CI = dyn_cast<CallInst>(I)) {
    if (std::optional<MatchedImageCall> Image = matchImageCall(*CI))
      return Image->ReturnsStatus ? nullptr : CI;
    if (std::optional<MatchedResourceCall> Resource = matchResourceCall(*CI))
      return Resource->Kind == ResourceCallKind::LoadTyped ? CI : nullptr;
    return nullptr;
  }
  if (!isa<ExtractElementInst, ShuffleVectorInst, InsertElementInst,
           ExtractValueInst, InsertValueInst, CastInst>(I))
    return nullptr;
  for (Value *Op : I->operands())
    if (CallInst *Source = findResidencySource(Op, Visited))
      return Source;
  return nullptr;
}

/// Whether the runtime implements a `.status` variant of image call \p CI:
/// every sample, gather and load except the never-tiled 1D kinds.
static bool hasImageStatusVariant(const CallInst &CI) {
  StringRef Name = CI.getCalledFunction()->getName();
  return (Name.starts_with("feme.cpu.image.sample.") ||
          Name.starts_with("feme.cpu.image.samplecmp.") ||
          Name.starts_with("feme.cpu.image.gather.") ||
          Name.starts_with("feme.cpu.image.gathercmp.") ||
          Name.starts_with("feme.cpu.image.load.")) &&
         !Name.contains(".1d");
}

/// Resolves each `feme.residency.status` marker `feme::dxil::OpRaisingPass`
/// left on a raised access's result into a call computing that access's
/// tile-residency status: the image call's `.status` variant, or a typed
/// buffer load's `feme.cpu.resource.residency.typed.*` call, with the same
/// operands. An access with no residency tracking -- a 1D texture, a raw or
/// structured buffer load (as in stock WARP), or anything else that is never
/// tiled -- is always fully mapped.
static bool resolveResidencyStatusMarkers(Module &M) {
  Function *Marker = M.getFunction("feme.residency.status");
  if (!Marker)
    return false;
  for (User *U : llvm::make_early_inc_range(Marker->users())) {
    auto *MarkerCall = cast<CallInst>(U);
    SmallPtrSet<Value *, 8> Visited;
    CallInst *Source =
        MarkerCall->arg_size() == 1
            ? findResidencySource(MarkerCall->getArgOperand(0), Visited)
            : nullptr;
    Value *Status = nullptr;
    if (Source) {
      IRBuilder<> Builder(Source->getNextNode());
      if (matchImageCall(*Source)) {
        if (hasImageStatusVariant(*Source)) {
          Function *Callee = Source->getCalledFunction();
          SmallVector<Type *, 24> Params(Callee->getFunctionType()->params());
          FunctionCallee StatusFn = M.getOrInsertFunction(
              (Callee->getName() + ".status").str(),
              FunctionType::get(Builder.getInt32Ty(), Params,
                                /*isVarArg=*/false),
              Callee->getAttributes().removeAttributesAtIndex(
                  M.getContext(), AttributeList::ReturnIndex));
          SmallVector<Value *, 24> Args(Source->args());
          Status = Builder.CreateCall(StatusFn, Args, "residency");
        }
      } else {
        Status = createResidencyStatus(Builder, *Source, "residency");
      }
    }
    if (!Status)
      Status = ConstantInt::getAllOnesValue(MarkerCall->getType());
    MarkerCall->replaceAllUsesWith(Status);
    MarkerCall->eraseFromParent();
  }
  Marker->eraseFromParent();
  return true;
}

PreservedAnalyses ResourceLoweringPass::run(Module &M,
                                            ModuleAnalysisManager &) {
  bool Changed = stripNonUniformIndexMarkers(M);
  for (Function &F : llvm::make_early_inc_range(M.functions())) {
    SmallVector<uint32_t, 4> StaticHeapIndices;
    RootConstantMetadata RootConstant;
    bool UsesSamplerHeap = false;
    Function *NewF = lowerFunctionResources(F, StaticHeapIndices, RootConstant,
                                            UsesSamplerHeap);
    if (!NewF)
      continue;
    Changed = true;
    attachResourceMetadata(*NewF, StaticHeapIndices, RootConstant,
                           UsesSamplerHeap);
  }

  Changed |= resolveResidencyStatusMarkers(M);

  // An unused `handlefromheap`/`handlefrombinding` declaration is left
  // behind once its last caller is rewritten away (the latter only if this
  // function also lowered a co-existing root-constant access, see
  // `lowerFunctionResources`); nothing downstream can select a call to
  // either.
  for (Function &F : llvm::make_early_inc_range(M.functions()))
    if (F.isDeclaration() && F.use_empty() &&
        (F.getIntrinsicID() == Intrinsic::dx_resource_handlefromheap ||
         F.getIntrinsicID() == Intrinsic::dx_resource_handlefrombinding))
      F.eraseFromParent();

  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}
