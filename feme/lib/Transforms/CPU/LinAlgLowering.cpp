//===- LinAlgLowering.cpp - SM 6.10 linear-algebra lowering ---------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Transforms/CPU/LinAlgLowering.h"

#include "feme/Core/ShaderStage.h"
#include "feme/Transforms/DXIL/LinAlgOps.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/ConstantFolding.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/ValueHandle.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/Local.h"

#include <array>
#include <string>

using namespace llvm;
using namespace feme::dxil;

namespace feme::cpu {
namespace {

constexpr StringLiteral LoweredPrefix = "feme.cpu.linalg.";
constexpr StringLiteral RuntimePrefix = "feme.cpu.rt.linalg.";

// The operations a lowered call can name. Besides the raised operations
// this has "zero", "copy" and "select" for undefined operands, `phi`s and
// `select`s.
constexpr std::array<StringLiteral, 21> LoweredOps = {
    "fill",         "zero",      "copy",       "select",     "get",
    "set",          "coord",     "load_desc",  "store_desc", "accum_desc",
    "load_mem",     "store_mem", "accum_mem",  "mma",        "accumulate",
    "copy_convert", "matvec",    "matvec_add", "outer",      "convert",
    "vec_accum"};

// DXIL::ComponentType values.
enum : uint32_t {
  CompI16 = 2,
  CompU16 = 3,
  CompI32 = 4,
  CompU32 = 5,
  CompF16 = 8,
  CompF32 = 9,
  CompPackedS8 = 17,
  CompPackedU8 = 18,
  CompI8 = 19,
  CompU8 = 20,
  CompF8E4M3 = 21,
  CompF8E5M2 = 22,
};

enum : uint32_t { KindFloat = 0, KindSigned = 1, KindUnsigned = 2 };

// The largest total matrix storage one function may need on the native
// stack (see "Linear algebra" in feme/docs/FeMeCPUDesign.md).
constexpr uint64_t MaxStorageBytes = 1024 * 1024;

bool isKnownComp(uint32_t Comp) {
  switch (Comp) {
  case CompI16:
  case CompU16:
  case CompI32:
  case CompU32:
  case CompF16:
  case CompF32:
  case CompPackedS8:
  case CompPackedU8:
  case CompI8:
  case CompU8:
  case CompF8E4M3:
  case CompF8E5M2:
    return true;
  default:
    return false;
  }
}

bool isFloatComp(uint32_t Comp) {
  return Comp == CompF16 || Comp == CompF32 || Comp == CompF8E4M3 ||
         Comp == CompF8E5M2;
}

bool isF8Comp(uint32_t Comp) {
  return Comp == CompF8E4M3 || Comp == CompF8E5M2;
}

bool isSignedComp(uint32_t Comp) {
  return Comp == CompI16 || Comp == CompI32 || Comp == CompPackedS8 ||
         Comp == CompI8;
}

// Whether a vector interpretation packs four elements into each 32 bits.
bool isPackedInterp(uint32_t Comp) {
  return isF8Comp(Comp) || Comp == CompPackedS8 || Comp == CompPackedU8 ||
         Comp == CompI8 || Comp == CompU8;
}

uint32_t getCompKind(uint32_t Comp) {
  return isFloatComp(Comp)    ? KindFloat
         : isSignedComp(Comp) ? KindSigned
                              : KindUnsigned;
}

struct MatType {
  uint32_t Comp = 0, M = 0, N = 0, Use = 0, Scope = 0;

  uint64_t getDesc() const {
    return uint64_t(Comp) | uint64_t(Use) << 8 | uint64_t(Scope) << 16 |
           (uint64_t(M) | uint64_t(N) << 16) << 32;
  }

  /// The 32-bit slots one lane holds at wave width \p W.
  uint64_t getSlots(unsigned W) const {
    if (!Scope)
      return uint64_t(M) * N;
    if (Use == 0)
      return uint64_t(divideCeil(M, W)) * N;
    return uint64_t(M) * divideCeil(N, W);
  }
};

bool isMatrixTypeName(const Type *T) {
  const auto *ST = dyn_cast<StructType>(T);
  return ST && ST->hasName() &&
         ST->getName().starts_with("dx.types.LinAlgMatrix");
}

/// Parses `%dx.types.LinAlgMatrixC<c>M<m>N<n>U<u>S<s>[.<k>]`.
std::optional<MatType> parseMatrixType(const Type *T) {
  if (!isMatrixTypeName(T))
    return std::nullopt;
  StringRef Name = cast<StructType>(T)->getName();
  Name.consume_front("dx.types.LinAlgMatrix");
  MatType Mat;
  auto Field = [&](char Tag, uint32_t &Out) {
    return Name.consume_front(StringRef(&Tag, 1)) &&
           !Name.consumeInteger(10, Out);
  };
  if (!Field('C', Mat.Comp) || !Field('M', Mat.M) || !Field('N', Mat.N) ||
      !Field('U', Mat.Use) || !Field('S', Mat.Scope))
    return std::nullopt;
  if (!Name.empty() && !Name.starts_with("."))
    return std::nullopt;
  if (!isKnownComp(Mat.Comp) || Mat.Use > 2 || Mat.Scope > 2 || !Mat.M ||
      !Mat.N || Mat.M > 0xFFFF || Mat.N > 0xFFFF)
    return std::nullopt;
  return Mat;
}

bool containsMatrixType(Type *T) {
  if (isMatrixTypeName(T))
    return true;
  if (auto *AT = dyn_cast<ArrayType>(T))
    return containsMatrixType(AT->getElementType());
  if (auto *ST = dyn_cast<StructType>(T))
    return any_of(ST->elements(), containsMatrixType);
  if (auto *VT = dyn_cast<VectorType>(T))
    return containsMatrixType(VT->getElementType());
  return false;
}

void diagnose(const Function &F, const Twine &Msg) {
  F.getContext().emitError("feme-cpu-linalg-lowering: '" + F.getName() +
                           "': " + Msg);
}

class FunctionLowering {
public:
  FunctionLowering(Function &F, unsigned W, bool Direct)
      : F(F), M(*F.getParent()), Ctx(F.getContext()), DL(M.getDataLayout()),
        W(W), Direct(Direct), I32(Type::getInt32Ty(Ctx)),
        I64(Type::getInt64Ty(Ctx)), PtrTy(PointerType::getUnqual(Ctx)),
        EntryB(&*F.getEntryBlock().getFirstInsertionPt()) {}

  bool run();

private:
  Function &F;
  Module &M;
  LLVMContext &Ctx;
  const DataLayout &DL;
  unsigned W;
  bool Direct;
  Type *I32, *I64, *PtrTy;
  IRBuilder<> EntryB;
  bool Failed = false;
  uint64_t TotalBytes = 0;

  DenseMap<Value *, AllocaInst *> Storage;
  DenseMap<Type *, AllocaInst *> ZeroStorage;
  DenseMap<CallInst *, Value *> F8Shadows;
  /// Each matrix-vector multiply reading an f8 `convert` directly.
  DenseMap<CallInst *, CallInst *> F8Producers;
  SmallVector<Instruction *, 16> MatrixValues;
  SmallVector<CallInst *, 16> RaisedCalls;
  /// Users of a `MatrixLength` replaced by its constant.
  SmallVector<WeakVH, 8> FoldCandidates;

  void foldConstantUsers();

  void fail(const Twine &Msg) {
    if (!Failed)
      diagnose(F, Msg);
    Failed = true;
  }

  AllocaInst *createStorage(const MatType &Mat, const Twine &Name);
  Value *getStorage(Value *V);
  std::optional<MatType> getMat(Value *V);
  std::optional<uint64_t> getImm(CallInst &CI, unsigned ArgNo, StringRef What);
  std::optional<uint64_t> getLayout(CallInst &CI, unsigned ArgNo,
                                    const MatType &Mat);

  /// Emits lowered operation \p Op, returning its result (null if void).
  Value *emit(IRBuilder<> &B, StringRef Op, Type *RetTy,
              ArrayRef<Value *> Args);
  Value *expandDirect(CallInst &Lowered);

  Value *toLane(IRBuilder<> &B, Value *V, bool Signed);
  Value *fromLane(IRBuilder<> &B, Value *V, Type *T, bool Signed);
  Value *toLaneVector(IRBuilder<> &B, Value *V, uint32_t Interp, bool Signed,
                      uint32_t &Kind);
  Value *fromLaneVector(IRBuilder<> &B, Value *V, Type *T, bool SrcFloat,
                        bool Signed);
  std::optional<std::pair<Value *, Value *>> getGroupShared(IRBuilder<> &B,
                                                            Value *Ptr);
  Value *getF8Shadow(CallInst &Convert, unsigned NumOut);

  void lowerCall(CallInst &CI, unsigned Opcode);
  void lowerPhis();
  void lowerSelect(SelectInst &Sel);
};

AllocaInst *FunctionLowering::createStorage(const MatType &Mat,
                                            const Twine &Name) {
  uint64_t Slots = uint64_t(W) * Mat.getSlots(W);
  TotalBytes += Slots * 4;
  if (TotalBytes > MaxStorageBytes) {
    fail("linear-algebra matrix storage exceeds " + Twine(MaxStorageBytes) +
         " bytes");
    Slots = 1;
  }
  AllocaInst *A = EntryB.CreateAlloca(ArrayType::get(I32, Slots), nullptr,
                                      Name + ".linalg");
  A->setAlignment(Align(16));
  return A;
}

std::optional<MatType> FunctionLowering::getMat(Value *V) {
  std::optional<MatType> Mat = parseMatrixType(V->getType());
  if (!Mat) {
    std::string TypeName;
    raw_string_ostream OS(TypeName);
    V->getType()->print(OS);
    fail("unsupported linear-algebra matrix type '" + TypeName + "'");
  }
  return Mat;
}

Value *FunctionLowering::getStorage(Value *V) {
  if (AllocaInst *A = Storage.lookup(V))
    return A;
  if (isa<UndefValue>(V)) {
    AllocaInst *&Zero = ZeroStorage[V->getType()];
    if (!Zero) {
      std::optional<MatType> Mat = getMat(V);
      if (!Mat)
        return PoisonValue::get(PtrTy);
      Zero = createStorage(*Mat, "zero");
      IRBuilder<> B(&*EntryB.GetInsertPoint());
      emit(B, "zero", Type::getVoidTy(Ctx),
           {Zero, ConstantInt::get(I64, Mat->getDesc())});
    }
    return Zero;
  }
  fail("unsupported linear-algebra matrix operand");
  return PoisonValue::get(PtrTy);
}

std::optional<uint64_t> FunctionLowering::getImm(CallInst &CI, unsigned ArgNo,
                                                 StringRef What) {
  auto *C = dyn_cast<ConstantInt>(CI.getArgOperand(ArgNo));
  if (!C) {
    fail("'" + CI.getCalledFunction()->getName() + "' needs a constant " +
         What);
    return std::nullopt;
  }
  return C->getZExtValue();
}

std::optional<uint64_t>
FunctionLowering::getLayout(CallInst &CI, unsigned ArgNo, const MatType &Mat) {
  std::optional<uint64_t> Layout = getImm(CI, ArgNo, "matrix layout");
  if (!Layout)
    return std::nullopt;
  if (*Layout > 5) {
    fail("'" + CI.getCalledFunction()->getName() +
         "' has an invalid matrix layout");
    return std::nullopt;
  }
  if (*Layout > 1 && Mat.Scope) {
    // Stock WARP lays out only thread-scope matrices in the optimal
    // layouts.
    fail("'" + CI.getCalledFunction()->getName() +
         "' uses an optimal layout with a wave- or group-scope matrix");
    return std::nullopt;
  }
  return Layout;
}

Value *FunctionLowering::emit(IRBuilder<> &B, StringRef Op, Type *RetTy,
                              ArrayRef<Value *> Args) {
  SmallVector<Value *, 12> All(Args);
  All.push_back(B.getTrue());
  std::string Name = (LoweredPrefix + Op).str();
  auto Mangle = [&](Type *T) {
    if (auto *VT = dyn_cast<FixedVectorType>(T))
      Name += ".v" + std::to_string(VT->getNumElements());
  };
  Mangle(RetTy);
  SmallVector<Type *, 12> Types;
  for (Value *V : All) {
    Mangle(V->getType());
    Types.push_back(V->getType());
  }
  FunctionCallee Callee =
      M.getOrInsertFunction(Name, FunctionType::get(RetTy, Types, false));
  CallInst *Call = B.CreateCall(Callee, All);
  if (Direct)
    return expandDirect(*Call);
  return RetTy->isVoidTy() ? nullptr : Call;
}

Value *FunctionLowering::expandDirect(CallInst &Lowered) {
  IRBuilder<> B(&Lowered);
  SmallVector<Value *, 12> Args;
  AllocaInst *Out = nullptr;
  Type *RetTy = Lowered.getType();
  if (!RetTy->isVoidTy()) {
    Out = EntryB.CreateAlloca(RetTy, nullptr, "linalg.out");
    Args.push_back(Out);
  }
  for (Value *A : drop_end(Lowered.args())) {
    Type *T = A->getType();
    if (T->isPointerTy() || T->isIntegerTy(64)) {
      Args.push_back(A);
      continue;
    }
    AllocaInst *Spill = EntryB.CreateAlloca(T, nullptr, "linalg.arg");
    B.CreateStore(A, Spill);
    Args.push_back(Spill);
  }
  AllocaInst *MaskSpill = EntryB.CreateAlloca(I32, nullptr, "linalg.mask");
  B.CreateStore(
      B.CreateZExt(Lowered.getArgOperand(Lowered.arg_size() - 1), I32),
      MaskSpill);
  Args.push_back(MaskSpill);
  Args.push_back(B.getInt32(1));
  B.CreateCall(getLinAlgRuntimeCallee(Lowered), Args);
  Value *Result = Out ? B.CreateLoad(RetTy, Out) : nullptr;
  Lowered.eraseFromParent();
  return Result;
}

Value *FunctionLowering::toLane(IRBuilder<> &B, Value *V, bool Signed) {
  Type *T = V->getType();
  if (T->isFloatingPointTy()) {
    if (!T->isFloatTy())
      V = B.CreateFPCast(V, B.getFloatTy());
    return B.CreateBitCast(V, I32);
  }
  return B.CreateIntCast(V, I32, Signed && !T->isIntegerTy(1));
}

Value *FunctionLowering::fromLane(IRBuilder<> &B, Value *V, Type *T,
                                  bool Signed) {
  if (T->isFloatingPointTy()) {
    V = B.CreateBitCast(V, B.getFloatTy());
    return T->isFloatTy() ? V : B.CreateFPCast(V, T);
  }
  return B.CreateIntCast(V, T, Signed);
}

/// Converts vector \p V, read under interpretation \p Interp, to its per-lane
/// `<K x i32>` form, setting \p Kind to how an unpacked element reads. An
/// integer interpretation's elements are extended by \p Signed.
Value *FunctionLowering::toLaneVector(IRBuilder<> &B, Value *V, uint32_t Interp,
                                      bool Signed, uint32_t &Kind) {
  if (!V->getType()->isVectorTy())
    V = B.CreateInsertElement(
        PoisonValue::get(FixedVectorType::get(V->getType(), 1)), V,
        uint64_t(0));
  auto *VT = cast<FixedVectorType>(V->getType());
  Type *Elt = VT->getElementType();
  unsigned K = VT->getNumElements();
  Type *LaneTy = FixedVectorType::get(I32, K);
  Type *FloatVecTy = FixedVectorType::get(B.getFloatTy(), K);
  Kind = getCompKind(Interp);
  if (isPackedInterp(Interp)) {
    if (Elt->isFloatingPointTy())
      V = B.CreateBitCast(
          V,
          FixedVectorType::get(B.getIntNTy(Elt->getPrimitiveSizeInBits()), K));
    return B.CreateZExtOrTrunc(V, LaneTy);
  }
  if (isFloatComp(Interp)) {
    if (Elt->isIntegerTy(16) && Interp == CompF16)
      V = B.CreateBitCast(V, FixedVectorType::get(B.getHalfTy(), K));
    else if (Elt->isIntegerTy())
      return B.CreateZExtOrTrunc(V, LaneTy);
    return B.CreateBitCast(B.CreateFPCast(V, FloatVecTy), LaneTy);
  }
  if (Elt->isFloatingPointTy())
    return Signed ? B.CreateFPToSI(V, LaneTy) : B.CreateFPToUI(V, LaneTy);
  return B.CreateIntCast(V, LaneTy, Signed);
}

/// Converts per-lane `<K x i32>` \p V (f32 bits when \p SrcFloat) to \p T.
Value *FunctionLowering::fromLaneVector(IRBuilder<> &B, Value *V, Type *T,
                                        bool SrcFloat, bool Signed) {
  auto *VT = dyn_cast<FixedVectorType>(T);
  unsigned K = VT ? VT->getNumElements() : 1;
  Type *Elt = T->getScalarType();
  Type *FloatVecTy = FixedVectorType::get(B.getFloatTy(), K);
  Type *EltVecTy = FixedVectorType::get(Elt, K);
  Value *R;
  if (SrcFloat) {
    Value *FV = B.CreateBitCast(V, FloatVecTy);
    if (Elt->isFloatingPointTy())
      R = B.CreateFPCast(FV, EltVecTy);
    else
      R = Signed ? B.CreateFPToSI(FV, EltVecTy) : B.CreateFPToUI(FV, EltVecTy);
  } else if (Elt->isFloatingPointTy()) {
    R = Signed ? B.CreateSIToFP(V, EltVecTy) : B.CreateUIToFP(V, EltVecTy);
  } else {
    R = B.CreateIntCast(V, EltVecTy, Signed);
  }
  return VT ? R : B.CreateExtractElement(R, uint64_t(0));
}

/// The groupshared base address and the bytes from it to the end of its
/// variable, as real instructions `feme::cpu::GroupSharedPass` can retarget.
std::optional<std::pair<Value *, Value *>>
FunctionLowering::getGroupShared(IRBuilder<> &B, Value *Ptr) {
  auto *GV = dyn_cast<GlobalVariable>(getUnderlyingObject(Ptr));
  if (!GV || GV->getAddressSpace() != 3) {
    fail("linear-algebra groupshared operand is not a groupshared variable");
    return std::nullopt;
  }
  uint64_t Size = DL.getTypeAllocSize(GV->getValueType());
  APInt Offset(DL.getIndexTypeSizeInBits(Ptr->getType()), 0);
  Value *Base;
  Value *Start =
      new PtrToIntInst(GV, I64, GV->getName() + ".addr", B.GetInsertPoint());
  if (Ptr->stripAndAccumulateConstantOffsets(DL, Offset,
                                             /*AllowNonInbounds=*/true) == GV) {
    uint64_t Off = Offset.getZExtValue();
    Base = B.CreateAdd(Start, B.getInt64(Off));
    return std::make_pair(Base, B.getInt64(Off > Size ? 0 : Size - Off));
  }
  if (isa<Constant>(Ptr)) {
    fail("unsupported linear-algebra groupshared address");
    return std::nullopt;
  }
  Base = B.CreatePtrToInt(Ptr, I64);
  Value *Off = B.CreateSub(Base, Start);
  Value *Bytes =
      B.CreateSelect(B.CreateICmpUGT(Off, B.getInt64(Size)), B.getInt64(0),
                     B.CreateSub(B.getInt64(Size), Off));
  return std::make_pair(Base, Bytes);
}

/// Stock WARP lets a matrix-vector multiply read an f8 conversion's values
/// before their rounding to f8, rounded to f16 instead (which represents
/// every f8 value exactly). Returns the per-lane `<4 * NumOut x i32>` f32
/// values for \p Convert, a raised `convert` to an f8 interpretation.
Value *FunctionLowering::getF8Shadow(CallInst &Convert, unsigned NumOut) {
  if (Value *Shadow = F8Shadows.lookup(&Convert))
    return Shadow;
  IRBuilder<> B(&Convert);
  auto *InInterp = cast<ConstantInt>(Convert.getArgOperand(1));
  uint32_t In = InInterp->getZExtValue();
  uint32_t Kind;
  Value *Lane =
      toLaneVector(B, Convert.getArgOperand(0), In, isSignedComp(In), Kind);
  unsigned NumIn = cast<FixedVectorType>(Lane->getType())->getNumElements();
  unsigned Elements = NumOut * 4;
  uint64_t Flags = In | uint64_t(CompF16) << 8 | uint64_t(Kind) << 16;
  uint64_t Counts = NumIn | uint64_t(Elements) << 32;
  Value *Shadow = emit(B, "convert", FixedVectorType::get(I32, Elements),
                       {B.getInt64(Flags), B.getInt64(Counts), Lane});
  F8Shadows[&Convert] = Shadow;
  return Shadow;
}

void FunctionLowering::lowerCall(CallInst &CI, unsigned Opcode) {
  StringRef Name = getLinAlgOpName(Opcode);
  unsigned Expected = getLinAlgOperandCount(Opcode);
  if (getLinAlgHandleOperand(Opcode))
    Expected += 2;
  if (CI.arg_size() != Expected) {
    fail("malformed '" + CI.getCalledFunction()->getName() + "' call");
    return;
  }
  IRBuilder<> B(&CI);
  Type *Void = B.getVoidTy();
  auto Arg = [&](unsigned I) { return CI.getArgOperand(I); };
  auto Desc = [&](const MatType &Mat) { return B.getInt64(Mat.getDesc()); };
  auto Result = [&]() -> std::optional<std::pair<Value *, MatType>> {
    std::optional<MatType> Mat = getMat(&CI);
    if (!Mat)
      return std::nullopt;
    return std::make_pair(Storage.lookup(&CI), *Mat);
  };
  auto Operand = [&](unsigned I) -> std::optional<std::pair<Value *, MatType>> {
    Value *V = Arg(I);
    std::optional<MatType> Mat = getMat(V);
    if (!Mat)
      return std::nullopt;
    return std::make_pair(getStorage(V), *Mat);
  };
  auto Lane = [&](Value *V) { return B.CreateZExtOrTrunc(V, I32); };

  switch (Opcode) {
  case 322:   // MatrixMultiplyAccumulate
  case 334: { // MatrixMultiply
    auto R = Result();
    auto A = Operand(0);
    auto Bm = Operand(1);
    std::optional<std::pair<Value *, MatType>> C;
    if (Opcode == 322)
      C = Operand(2);
    if (!R || !A || !Bm || (Opcode == 322 && !C))
      return;
    emit(B, "mma", Void,
         {R->first, Desc(R->second), A->first, Desc(A->second), Bm->first,
          Desc(Bm->second),
          C ? C->first : ConstantPointerNull::get(cast<PointerType>(PtrTy))});
    return;
  }
  case 323: { // FillMatrix
    auto R = Result();
    std::optional<uint64_t> Signed = getImm(CI, 0, "signedness");
    if (!R || !Signed)
      return;
    Value *V = Arg(1);
    uint64_t Kind = V->getType()->isFloatingPointTy() ? KindFloat
                    : *Signed                         ? KindSigned
                                                      : KindUnsigned;
    emit(B, "fill", Void,
         {R->first, Desc(R->second), B.getInt64(Kind),
          toLane(B, V, *Signed != 0)});
    return;
  }
  case 324: { // CopyConvertMatrix
    auto R = Result();
    auto S = Operand(0);
    std::optional<uint64_t> Transpose = getImm(CI, 1, "transpose flag");
    if (!R || !S || !Transpose)
      return;
    emit(B, "copy_convert", Void,
         {R->first, Desc(R->second), S->first, Desc(S->second),
          B.getInt64(*Transpose != 0)});
    return;
  }
  case 325: { // MatrixLoadFromDescriptor (heap, count, index, off, stride,
              // layout, align)
    auto R = Result();
    if (!R)
      return;
    std::optional<uint64_t> Layout = getLayout(CI, 5, R->second);
    if (!Layout)
      return;
    emit(B, "load_desc", Void,
         {R->first, Desc(R->second), Arg(0), Arg(1), B.getInt64(*Layout),
          Lane(Arg(2)), Lane(Arg(3)), Lane(Arg(4))});
    return;
  }
  case 326: { // MatrixLoadFromMemory (ptr, off, stride, layout)
    auto R = Result();
    if (!R)
      return;
    std::optional<uint64_t> Layout = getLayout(CI, 3, R->second);
    auto GS = getGroupShared(B, Arg(0));
    if (!Layout || !GS)
      return;
    emit(B, "load_mem", Void,
         {R->first, Desc(R->second), GS->first, GS->second, B.getInt64(*Layout),
          Lane(Arg(1)), Lane(Arg(2))});
    return;
  }
  case 327: { // MatrixLength
    std::optional<MatType> Mat = getMat(Arg(0));
    if (!Mat)
      return;
    for (User *U : CI.users())
      if (auto *I = dyn_cast<Instruction>(U))
        FoldCandidates.push_back(I);
    CI.replaceAllUsesWith(ConstantInt::get(CI.getType(), Mat->getSlots(W)));
    return;
  }
  case 328: { // MatrixGetCoordinate
    std::optional<MatType> Mat = getMat(Arg(0));
    if (!Mat)
      return;
    Value *R = emit(B, "coord", FixedVectorType::get(I32, 2),
                    {Desc(*Mat), Lane(Arg(1))});
    CI.replaceAllUsesWith(B.CreateBitCast(R, CI.getType()));
    return;
  }
  case 329: { // MatrixGetElement
    auto S = Operand(0);
    if (!S)
      return;
    Value *R = emit(B, "get", I32, {S->first, Desc(S->second), Lane(Arg(1))});
    CI.replaceAllUsesWith(
        fromLane(B, R, CI.getType(), isSignedComp(S->second.Comp)));
    return;
  }
  case 330: { // MatrixSetElement
    auto R = Result();
    auto S = Operand(0);
    if (!R || !S)
      return;
    emit(B, "set", Void,
         {R->first, S->first, Desc(R->second), Lane(Arg(1)),
          toLane(B, Arg(2), isSignedComp(R->second.Comp))});
    return;
  }
  case 331:   // MatrixStoreToDescriptor
  case 338: { // MatrixAccumulateToDescriptor (matrix, heap, count, index,
              // off, stride, layout, align)
    auto S = Operand(0);
    if (!S)
      return;
    std::optional<uint64_t> Layout = getLayout(CI, 6, S->second);
    if (!Layout)
      return;
    emit(B, Opcode == 331 ? "store_desc" : "accum_desc", Void,
         {S->first, Desc(S->second), Arg(1), Arg(2), B.getInt64(*Layout),
          Lane(Arg(3)), Lane(Arg(4)), Lane(Arg(5))});
    return;
  }
  case 332:   // MatrixStoreToMemory
  case 339: { // MatrixAccumulateToMemory (matrix, ptr, off, stride, layout)
    auto S = Operand(0);
    if (!S)
      return;
    std::optional<uint64_t> Layout = getLayout(CI, 4, S->second);
    auto GS = getGroupShared(B, Arg(1));
    if (!Layout || !GS)
      return;
    emit(B, Opcode == 332 ? "store_mem" : "accum_mem", Void,
         {S->first, Desc(S->second), GS->first, GS->second, B.getInt64(*Layout),
          Lane(Arg(2)), Lane(Arg(3))});
    return;
  }
  case 333: // MatrixQueryAccumulatorLayout: stock WARP's accumulators are
            // column-major.
    CI.replaceAllUsesWith(ConstantInt::get(CI.getType(), 1));
    return;
  case 335: { // MatrixAccumulate
    auto R = Result();
    auto L = Operand(0);
    auto Rhs = Operand(1);
    if (!R || !L || !Rhs)
      return;
    emit(B, "accumulate", Void,
         {R->first, Desc(R->second), L->first, Rhs->first, Desc(Rhs->second)});
    return;
  }
  case 336:   // MatVecMul
  case 337: { // MatVecMulAdd (matrix, out signed, input, interp[, bias])
    auto S = Operand(0);
    std::optional<uint64_t> OutSigned = getImm(CI, 1, "signedness");
    std::optional<uint64_t> InterpImm = getImm(CI, 3, "interpretation");
    if (!S || !OutSigned || !InterpImm)
      return;
    if (S->second.Scope) {
      fail("'" + CI.getCalledFunction()->getName() +
           "' needs a thread-scope matrix");
      return;
    }
    uint32_t Interp = *InterpImm;
    if (!isKnownComp(Interp)) {
      fail("'" + CI.getCalledFunction()->getName() +
           "' has an invalid interpretation");
      return;
    }
    Value *In;
    uint32_t InKind;
    unsigned NumOut =
        CI.getType()->isVectorTy()
            ? cast<FixedVectorType>(CI.getType())->getNumElements()
            : 1;
    if (CallInst *Producer = F8Producers.lookup(&CI)) {
      unsigned ConvOut =
          Producer->getType()->isVectorTy()
              ? cast<FixedVectorType>(Producer->getType())->getNumElements()
              : 1;
      In = getF8Shadow(*Producer, ConvOut);
      Interp = CompF16;
      InKind = KindFloat;
    } else {
      In = toLaneVector(B, Arg(2), Interp, isSignedComp(Interp), InKind);
    }
    unsigned NumIn = cast<FixedVectorType>(In->getType())->getNumElements();
    uint32_t BiasKind = 0;
    Value *Bias = nullptr;
    if (Opcode == 337) {
      Value *BiasV = Arg(4);
      bool FloatBias = BiasV->getType()->getScalarType()->isFloatingPointTy();
      Bias = toLaneVector(B, BiasV, FloatBias ? CompF32 : CompI32,
                          *OutSigned != 0, BiasKind);
      BiasKind = FloatBias ? KindFloat : *OutSigned ? KindSigned : KindUnsigned;
    }
    uint64_t Flags = Interp | uint64_t(InKind) << 8 | uint64_t(BiasKind) << 16;
    uint64_t Counts = NumIn | uint64_t(NumOut) << 32;
    SmallVector<Value *, 6> Args = {S->first, Desc(S->second),
                                    B.getInt64(Flags), B.getInt64(Counts), In};
    if (Bias)
      Args.push_back(Bias);
    Value *R = emit(B, Opcode == 336 ? "matvec" : "matvec_add",
                    FixedVectorType::get(I32, NumOut), Args);
    CI.replaceAllUsesWith(fromLaneVector(
        B, R, CI.getType(), isFloatComp(S->second.Comp), *OutSigned != 0));
    return;
  }
  case 340: { // MatrixOuterProduct (signed, a, b)
    auto R = Result();
    std::optional<uint64_t> Signed = getImm(CI, 0, "signedness");
    if (!R || !Signed)
      return;
    bool Float = Arg(1)->getType()->getScalarType()->isFloatingPointTy();
    uint32_t Interp = Float ? CompF32 : CompI32;
    uint32_t Kind;
    Value *A = toLaneVector(B, Arg(1), Interp, *Signed != 0, Kind);
    Value *Bv = toLaneVector(B, Arg(2), Interp, *Signed != 0, Kind);
    Kind = Float ? KindFloat : *Signed ? KindSigned : KindUnsigned;
    emit(B, "outer", Void,
         {R->first, Desc(R->second), B.getInt64(Kind), A, Bv});
    return;
  }
  case 341: { // Convert (vector, in interp, out interp)
    std::optional<uint64_t> InImm = getImm(CI, 1, "interpretation");
    std::optional<uint64_t> OutImm = getImm(CI, 2, "interpretation");
    if (!InImm || !OutImm)
      return;
    uint32_t In = *InImm, Out = *OutImm;
    if (!isKnownComp(In) || !isKnownComp(Out)) {
      fail("'" + CI.getCalledFunction()->getName() +
           "' has an invalid interpretation");
      return;
    }
    if (CI.use_empty())
      return;
    uint32_t InKind;
    Value *Lane = toLaneVector(B, Arg(0), In, isSignedComp(In), InKind);
    unsigned NumIn = cast<FixedVectorType>(Lane->getType())->getNumElements();
    auto *OutVT = dyn_cast<FixedVectorType>(CI.getType());
    unsigned NumOut = OutVT ? OutVT->getNumElements() : 1;
    Type *OutElt = CI.getType()->getScalarType();
    bool OutHalfBits = Out == CompF16 && !OutElt->isFloatTy();
    uint64_t Flags = In | uint64_t(Out) << 8 | uint64_t(InKind) << 16 |
                     uint64_t(OutHalfBits) << 24;
    uint64_t Counts = NumIn | uint64_t(NumOut) << 32;
    Value *R = emit(B, "convert", FixedVectorType::get(I32, NumOut),
                    {B.getInt64(Flags), B.getInt64(Counts), Lane});
    Type *EltVecTy = FixedVectorType::get(OutElt, NumOut);
    if (OutHalfBits) {
      R = B.CreateTrunc(R, FixedVectorType::get(B.getInt16Ty(), NumOut));
      if (OutElt->isFloatingPointTy())
        R = B.CreateBitCast(R, FixedVectorType::get(B.getHalfTy(), NumOut));
      else
        R = B.CreateZExtOrTrunc(R, EltVecTy);
    } else if (OutElt->isFloatingPointTy() && isFloatComp(Out) &&
               !isF8Comp(Out)) {
      R = B.CreateFPCast(
          B.CreateBitCast(R, FixedVectorType::get(B.getFloatTy(), NumOut)),
          EltVecTy);
    } else if (OutElt->isFloatingPointTy()) {
      R = B.CreateBitCast(
          B.CreateZExtOrTrunc(
              R, FixedVectorType::get(
                     B.getIntNTy(OutElt->getPrimitiveSizeInBits()), NumOut)),
          EltVecTy);
    } else {
      R = B.CreateIntCast(R, EltVecTy, isSignedComp(Out));
    }
    CI.replaceAllUsesWith(OutVT ? R : B.CreateExtractElement(R, uint64_t(0)));
    return;
  }
  case 342: { // VectorAccumulateToDescriptor (heap, count, index, off, align,
              // vector)
    Value *V = Arg(5);
    Type *Elt = V->getType()->getScalarType();
    bool Float = Elt->isFloatingPointTy();
    unsigned Bits = Elt->getPrimitiveSizeInBits();
    if (Bits != 16 && Bits != 32) {
      fail("'" + CI.getCalledFunction()->getName() +
           "' needs 16- or 32-bit elements");
      return;
    }
    uint32_t Kind;
    Value *Lane =
        toLaneVector(B, V, Float ? CompF32 : CompU32, /*Signed=*/false, Kind);
    unsigned Count = cast<FixedVectorType>(Lane->getType())->getNumElements();
    uint64_t Flags = uint64_t(Float) | uint64_t(Bits == 16 ? 1 : 2) << 8;
    emit(B, "vec_accum", Void,
         {Arg(0), Arg(1), B.getInt64(Flags), B.getInt64(Count),
          B.CreateZExtOrTrunc(Arg(2), I32), B.CreateZExtOrTrunc(Arg(3), I32),
          Lane});
    return;
  }
  default:
    fail("unknown linear-algebra operation '" + Name + "'");
    return;
  }
}

void FunctionLowering::lowerPhis() {
  MapVector<BasicBlock *, SmallVector<PHINode *, 4>> ByBlock;
  for (Instruction *I : MatrixValues)
    if (auto *Phi = dyn_cast<PHINode>(I))
      ByBlock[Phi->getParent()].push_back(Phi);
  DominatorTree DT(F);
  LoopInfo LI(DT);
  for (auto &[BB, Phis] : ByBlock) {
    // A loop header's phis whose every use is inside the loop are dead once
    // the loop exits.
    Loop *L = LI.getLoopFor(BB);
    bool UsedOnlyInLoop =
        L && L->getHeader() == BB && all_of(Phis, [&](PHINode *Phi) {
          return all_of(Phi->users(), [&](User *U) {
            return L->contains(cast<Instruction>(U)->getParent());
          });
        });
    SmallPtrSet<BasicBlock *, 4> Seen;
    for (BasicBlock *Pred : predecessors(BB)) {
      if (!Seen.insert(Pred).second)
        continue;
      // A matrix phi's copy happens at the end of each incoming edge. The
      // copies on one edge are parallel, so an incoming value that is
      // itself a phi of this block is first copied to a temporary.
      //
      // A backedge through an empty relay block copies at the end of the
      // relay's predecessor instead, which also runs when the loop exits.
      // That keeps the relay empty, so `feme::cpu::LinearizePass` can still
      // treat the predecessor's branch as the loop's exit check.
      Instruction *InsertPt = Pred->getTerminator();
      BasicBlock *Latch = Pred->getUniquePredecessor();
      if (UsedOnlyInLoop && Latch && L->contains(Latch) &&
          &Pred->front() == Pred->getTerminator() &&
          Pred->getTerminator()->getNumSuccessors() == 1 &&
          Latch->getTerminator()->getNumSuccessors() > 1 &&
          all_of(successors(Latch), [&](BasicBlock *Succ) {
            return Succ == Pred || !L->contains(Succ);
          }))
        InsertPt = Latch->getTerminator();
      IRBuilder<> B(InsertPt);
      DenseMap<Value *, Value *> Temps;
      for (PHINode *Phi : Phis) {
        auto *In = dyn_cast<PHINode>(Phi->getIncomingValueForBlock(Pred));
        if (!In || In == Phi || In->getParent() != BB || Temps.count(In))
          continue;
        std::optional<MatType> Mat = getMat(In);
        if (!Mat)
          return;
        AllocaInst *Tmp = createStorage(*Mat, "phi.tmp");
        emit(B, "copy", B.getVoidTy(),
             {Tmp, getStorage(In), B.getInt64(Mat->getDesc())});
        Temps[In] = Tmp;
      }
      for (PHINode *Phi : Phis) {
        Value *In = Phi->getIncomingValueForBlock(Pred);
        if (In == Phi || isa<UndefValue>(In))
          continue;
        std::optional<MatType> Mat = getMat(Phi);
        if (!Mat)
          return;
        Value *Src = Temps.lookup(In);
        if (!Src)
          Src = getStorage(In);
        emit(B, "copy", B.getVoidTy(),
             {Storage.lookup(Phi), Src, B.getInt64(Mat->getDesc())});
      }
    }
  }
}

void FunctionLowering::lowerSelect(SelectInst &Sel) {
  std::optional<MatType> Mat = getMat(&Sel);
  if (!Mat)
    return;
  IRBuilder<> B(&Sel);
  Value *Cond = Sel.getCondition();
  if (Cond->getType()->isVectorTy()) {
    fail("unsupported vector select of linear-algebra matrices");
    return;
  }
  emit(B, "select", Type::getVoidTy(Ctx),
       {Storage.lookup(&Sel), getStorage(Sel.getTrueValue()),
        getStorage(Sel.getFalseValue()), ConstantInt::get(I64, Mat->getDesc()),
        B.CreateZExt(Cond, I32)});
}

bool FunctionLowering::run() {
  for (Argument &A : F.args())
    if (containsMatrixType(A.getType())) {
      fail("linear-algebra matrix function arguments are not supported");
      return true;
    }
  if (containsMatrixType(F.getReturnType())) {
    fail("linear-algebra matrix return values are not supported");
    return true;
  }

  SmallVector<std::pair<BasicBlock *, BasicBlock *>, 4> CriticalEdges;
  for (Instruction &I : instructions(F)) {
    if (auto *CI = dyn_cast<CallInst>(&I); CI && isRaisedLinAlgCall(*CI))
      RaisedCalls.push_back(CI);
    if (auto *AI = dyn_cast<AllocaInst>(&I);
        AI && containsMatrixType(AI->getAllocatedType())) {
      fail("linear-algebra matrices in local arrays are not supported");
      return true;
    }
    if (auto *GEP = dyn_cast<GetElementPtrInst>(&I);
        GEP && containsMatrixType(GEP->getSourceElementType())) {
      fail("linear-algebra matrices in memory are not supported");
      return true;
    }
    if (!isMatrixTypeName(I.getType()))
      continue;
    auto *CI = dyn_cast<CallInst>(&I);
    if (!(CI && isRaisedLinAlgCall(*CI)) && !isa<PHINode>(I) &&
        !isa<SelectInst>(I)) {
      fail("unsupported linear-algebra matrix value '" +
           Twine(I.getOpcodeName()) + "'");
      return true;
    }
    for (const Use &U : I.uses()) {
      auto *User = cast<Instruction>(U.getUser());
      auto *UserCall = dyn_cast<CallInst>(User);
      bool OK = (UserCall && isRaisedLinAlgCall(*UserCall) &&
                 !UserCall->isCallee(&U)) ||
                isa<PHINode>(User) ||
                (isa<SelectInst>(User) && U.getOperandNo() != 0);
      if (!OK) {
        fail("unsupported use of a linear-algebra matrix in '" +
             Twine(User->getOpcodeName()) + "'");
        return true;
      }
    }
    MatrixValues.push_back(&I);
    if (auto *Phi = dyn_cast<PHINode>(&I))
      for (BasicBlock *Pred : Phi->blocks())
        if (Pred->getTerminator()->getNumSuccessors() > 1)
          CriticalEdges.push_back({Pred, Phi->getParent()});
  }
  if (RaisedCalls.empty() && MatrixValues.empty())
    return false;

  for (auto [From, To] : CriticalEdges)
    SplitCriticalEdge(From, To);

  for (Instruction *I : MatrixValues) {
    std::optional<MatType> Mat = getMat(I);
    if (!Mat)
      return true;
    Storage[I] = createStorage(*Mat, I->getName());
  }
  if (Failed)
    return true;

  // Find the f8 conversions a matrix-vector multiply reads directly before
  // lowering replaces them.
  for (CallInst *CI : RaisedCalls) {
    std::optional<unsigned> Op =
        matchRaisedLinAlgOp(CI->getCalledFunction()->getName());
    if ((*Op != 336 && *Op != 337) || CI->arg_size() < 4)
      continue;
    auto *Interp = dyn_cast<ConstantInt>(CI->getArgOperand(3));
    auto *Producer = dyn_cast<CallInst>(CI->getArgOperand(2));
    if (!Interp || !isF8Comp(Interp->getZExtValue()) || !Producer ||
        !isRaisedLinAlgCall(*Producer) ||
        matchRaisedLinAlgOp(Producer->getCalledFunction()->getName()) != 341u ||
        Producer->arg_size() != 3)
      continue;
    auto *In = dyn_cast<ConstantInt>(Producer->getArgOperand(1));
    auto *Out = dyn_cast<ConstantInt>(Producer->getArgOperand(2));
    if (In && isKnownComp(In->getZExtValue()) && Out &&
        isF8Comp(Out->getZExtValue()))
      F8Producers[CI] = Producer;
  }

  for (CallInst *CI : RaisedCalls) {
    unsigned Opcode = *matchRaisedLinAlgOp(CI->getCalledFunction()->getName());
    lowerCall(*CI, Opcode);
    if (Failed)
      return true;
  }
  for (Instruction *I : MatrixValues) {
    if (auto *Sel = dyn_cast<SelectInst>(I))
      lowerSelect(*Sel);
    if (Failed)
      return true;
  }
  lowerPhis();
  if (Failed)
    return true;

  for (Instruction *I : MatrixValues)
    I->replaceAllUsesWith(PoisonValue::get(I->getType()));
  for (CallInst *CI : RaisedCalls)
    if (!CI->getType()->isVoidTy())
      CI->replaceAllUsesWith(PoisonValue::get(CI->getType()));
  for (CallInst *CI : RaisedCalls)
    CI->eraseFromParent();
  for (Instruction *I : MatrixValues)
    if (!isa<CallInst>(I))
      I->eraseFromParent();
  foldConstantUsers();
  return true;
}

// A loop over `Length()` elements often keeps a `Length() != 0` guard in its
// header. Folding the guard away lets `feme::cpu::LinearizePass` see the
// loop's real uniform exit check. A backedge keeps its branch: the
// linearizer lowers a constant loop condition itself.
void FunctionLowering::foldConstantUsers() {
  SmallVector<BasicBlock *, 4> ConstantBranches;
  while (!FoldCandidates.empty()) {
    auto *I = dyn_cast_or_null<Instruction>(FoldCandidates.pop_back_val());
    if (!I)
      continue;
    if (auto *Br = dyn_cast<CondBrInst>(I)) {
      if (isa<ConstantInt>(Br->getCondition()))
        ConstantBranches.push_back(Br->getParent());
      continue;
    }
    Constant *C = ConstantFoldInstruction(I, DL);
    if (!C)
      continue;
    for (User *U : I->users())
      if (auto *UI = dyn_cast<Instruction>(U))
        FoldCandidates.push_back(UI);
    I->replaceAllUsesWith(C);
    I->eraseFromParent();
  }
  if (ConstantBranches.empty())
    return;
  DominatorTree DT(F);
  bool Folded = false;
  for (BasicBlock *BB : ConstantBranches) {
    if (any_of(successors(BB),
               [&](BasicBlock *Succ) { return DT.dominates(Succ, BB); }))
      continue;
    Folded |= ConstantFoldTerminator(BB, /*DeleteDeadConditions=*/true);
  }
  if (Folded)
    removeUnreachableBlocks(F);
}

} // namespace

bool isRaisedLinAlgCall(const CallInst &CI) {
  const Function *Callee = CI.getCalledFunction();
  return Callee && matchRaisedLinAlgOp(Callee->getName()).has_value();
}

void lowerLinAlgHandleUses(CallInst &CI, Value *Handle, Value *Heap,
                           Value *HeapCount, Value *Index) {
  Function *Callee = CI.getCalledFunction();
  unsigned Opcode = *matchRaisedLinAlgOp(Callee->getName());
  unsigned HandleNo = *getLinAlgHandleOperand(Opcode);
  assert(CI.getArgOperand(HandleNo) == Handle && "not the handle operand");
  (void)Handle;
  IRBuilder<> B(&CI);
  SmallVector<Value *, 10> Args;
  for (unsigned I = 0, E = CI.arg_size(); I != E; ++I) {
    if (I != HandleNo) {
      Args.push_back(CI.getArgOperand(I));
      continue;
    }
    Args.push_back(Heap);
    Args.push_back(B.CreateZExtOrTrunc(HeapCount, B.getInt64Ty()));
    Args.push_back(B.CreateZExtOrTrunc(Index, B.getInt32Ty()));
  }
  SmallVector<Type *, 10> Types;
  for (Value *A : Args)
    Types.push_back(A->getType());
  StringRef Name = Callee->getName();
  std::string NewName = (RaisedLinAlgPrefix + getLinAlgOpName(Opcode) +
                         RaisedLinAlgResourceSuffix +
                         Name.drop_front(RaisedLinAlgPrefix.size() +
                                         getLinAlgOpName(Opcode).size()))
                            .str();
  FunctionCallee NewCallee = CI.getModule()->getOrInsertFunction(
      NewName, FunctionType::get(CI.getType(), Types, false));
  CallInst *New = B.CreateCall(NewCallee, Args);
  New->takeName(&CI);
  CI.replaceAllUsesWith(New);
  CI.eraseFromParent();
}

std::optional<StringRef> matchLoweredLinAlgCall(const CallInst &CI) {
  const Function *Callee = CI.getCalledFunction();
  if (!Callee)
    return std::nullopt;
  StringRef Name = Callee->getName();
  if (!Name.consume_front(LoweredPrefix))
    return std::nullopt;
  Name = Name.take_until([](char C) { return C == '.'; });
  if (!is_contained(LoweredOps, Name))
    return std::nullopt;
  return Name;
}

bool isLinAlgSideEffectOp(StringRef Op) {
  return Op == "store_desc" || Op == "store_mem" || Op == "accum_desc" ||
         Op == "accum_mem" || Op == "vec_accum";
}

bool isLinAlgReadOnlyOp(StringRef Op) {
  return Op == "get" || Op == "coord" || Op == "matvec" || Op == "matvec_add" ||
         Op == "convert";
}

FunctionCallee getLinAlgRuntimeCallee(const CallInst &CI) {
  std::optional<StringRef> Op = matchLoweredLinAlgCall(CI);
  assert(Op && "not a lowered linear-algebra call");
  LLVMContext &Ctx = CI.getContext();
  Type *PtrTy = PointerType::getUnqual(Ctx);
  SmallVector<Type *, 12> Params;
  if (!CI.getType()->isVoidTy())
    Params.push_back(PtrTy);
  for (const Value *A : drop_end(CI.args())) {
    Type *T = A->getType();
    Params.push_back(T->isIntegerTy(64) ? T : PtrTy);
  }
  Params.push_back(PtrTy);
  Params.push_back(Type::getInt32Ty(Ctx));
  return const_cast<Module *>(CI.getModule())
      ->getOrInsertFunction(
          (RuntimePrefix + *Op).str(),
          FunctionType::get(Type::getVoidTy(Ctx), Params, false));
}

PreservedAnalyses LinAlgLoweringPass::run(Module &M, ModuleAnalysisManager &) {
  assert((!DirectCalls || WaveSize == 1) && "direct calls are per invocation");
  bool Changed = false;
  SmallVector<Function *, 4> Entries;
  for (Function &F : M) {
    if (F.isDeclaration())
      continue;
    if (!isShaderEntryPoint(F)) {
      for (Instruction &I : instructions(F))
        if (auto *CI = dyn_cast<CallInst>(&I);
            (CI && isRaisedLinAlgCall(*CI)) || isMatrixTypeName(I.getType())) {
          diagnose(F, "linear-algebra operations outside a shader entry "
                      "point are not supported");
          return PreservedAnalyses::all();
        }
      continue;
    }
    Entries.push_back(&F);
  }
  for (Function *F : Entries)
    Changed |= FunctionLowering(*F, WaveSize, DirectCalls).run();
  // Drop the now-unused raised (and, for direct calls, lowered) declarations.
  for (Function &F : make_early_inc_range(M))
    if (F.isDeclaration() && F.use_empty() &&
        (F.getName().starts_with(RaisedLinAlgPrefix) ||
         F.getName().starts_with(LoweredPrefix)))
      F.eraseFromParent();
  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}

} // namespace feme::cpu
