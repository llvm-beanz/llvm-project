//===- NodeRaising.cpp - Raise DXIL work-graph node operations ------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Lowers node operations onto the synthetic byte-address UAVs NodeRaising.h
// describes. Node and record handles are traced back to their creating calls,
// so a handle that flows through a phi, select or memory stays unraised and
// the stage fails to compile.
//
//===----------------------------------------------------------------------===//

#include "feme/Transforms/DXIL/NodeRaising.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/GetElementPtrTypeIterator.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicsDirectX.h"
#include "llvm/IR/Module.h"
#include "llvm/Transforms/Utils/Local.h"

#include <optional>

using namespace llvm;

namespace feme::dxil::node {
namespace {

enum Opcode : uint64_t {
  AllocateNodeOutputRecords = 238,
  GetNodeRecordPtr = 239,
  IncrementOutputCount = 240,
  OutputComplete = 241,
  GetInputRecordCount = 242,
  FinishedCrossGroupSharingOp = 243,
  BarrierByNodeRecordHandle = 246,
  CreateNodeOutputHandle = 247,
  IndexNodeHandle = 248,
  AnnotateNodeHandle = 249,
  CreateNodeInputRecordHandle = 250,
  AnnotateNodeRecordHandle = 251,
  NodeOutputIsValid = 252,
  GetRemainingRecursionLevels = 253,
};

std::optional<uint64_t> getNodeOpcode(const CallInst &CI) {
  const Function *F = CI.getCalledFunction();
  if (!F || !F->getName().starts_with("dx.op.") || CI.arg_size() == 0)
    return std::nullopt;
  auto *Op = dyn_cast<ConstantInt>(CI.getArgOperand(0));
  if (!Op)
    return std::nullopt;
  uint64_t Code = Op->getZExtValue();
  if ((Code >= AllocateNodeOutputRecords &&
       Code <= FinishedCrossGroupSharingOp) ||
      (Code >= BarrierByNodeRecordHandle &&
       Code <= GetRemainingRecursionLevels))
    return Code;
  return std::nullopt;
}

std::optional<uint64_t> getNodeOpcode(const Value *V) {
  const auto *CI = dyn_cast<CallInst>(V);
  return CI ? getNodeOpcode(*CI) : std::nullopt;
}

/// An output node handle: the output's metadata index and array index.
struct OutputHandle {
  unsigned Output;
  Value *ArrayIndex;
};

/// A record handle: the synthetic register holding its records, the index
/// of its first record there and the record size.
struct RecordHandle {
  unsigned Register;
  Value *FirstRecord;
  uint32_t RecordSize;
};

/// Raises one node entry function.
class FunctionRaiser {
public:
  explicit FunctionRaiser(Function &F)
      : F(F), M(*F.getParent()), Ctx(F.getContext()), DL(M.getDataLayout()),
        I32(Type::getInt32Ty(Ctx)),
        HandleTy(TargetExtType::get(Ctx, "dx.RawBuffer", {Type::getInt8Ty(Ctx)},
                                    {1, 0})) {}

  bool run();

private:
  Function &F;
  Module &M;
  LLVMContext &Ctx;
  const DataLayout &DL;
  IntegerType *I32;
  TargetExtType *HandleTy;
  DenseMap<unsigned, Value *> Buffers;
  AllocaInst *Sequence = nullptr;
  DenseMap<Value *, Value *> Allocations;

  Value *getBuffer(unsigned Register);
  Value *getSequence();
  Value *load(IRBuilder<> &B, unsigned Register, Value *Offset, Type *Ty);
  Value *loadWord(IRBuilder<> &B, Value *Offset) {
    return load(B, LaunchStateRegister, Offset, I32);
  }
  void store(IRBuilder<> &B, unsigned Register, Value *Offset, Value *V);
  Value *atomicAdd(IRBuilder<> &B, unsigned Register, Value *Offset, Value *V);
  Value *guard(IRBuilder<> &B, Value *InRange, Value *Offset) {
    return B.CreateSelect(InRange, Offset, B.getInt32(OutOfBoundsOffset));
  }

  std::optional<OutputHandle> traceOutput(Value *V);
  std::optional<RecordHandle> traceRecord(Value *V);
  Value *outputField(IRBuilder<> &B, unsigned Output, OutputField Field) {
    return B.getInt32(OutputTableOffset + OutputEntrySize * Output + Field);
  }
  Value *emitAllocation(IRBuilder<> &B, const OutputHandle &Output,
                        Value *Count, bool PerThread);
  bool raiseAllocation(CallInst &CI);
  bool raiseIncrement(CallInst &CI);
  bool raiseRecordPtr(CallInst &CI);
  bool rewriteRecordUses(Value *Ptr, Value *Offset, unsigned Register,
                         SmallVectorImpl<Instruction *> &Dead);
  Value *gepOffset(IRBuilder<> &B, GetElementPtrInst &GEP);
  bool raiseIsValid(CallInst &CI);
  bool raiseBarrier(CallInst &CI);
};

Value *FunctionRaiser::getBuffer(unsigned Register) {
  auto [It, Inserted] = Buffers.try_emplace(Register, nullptr);
  if (!Inserted)
    return It->second;
  IRBuilder<> B(&*F.getEntryBlock().getFirstInsertionPt());
  Function *FromBinding = Intrinsic::getOrInsertDeclaration(
      &M, Intrinsic::dx_resource_handlefrombinding, {HandleTy});
  It->second =
      B.CreateCall(FromBinding, {B.getInt32(BindingSpace), B.getInt32(Register),
                                 B.getInt32(1), B.getInt32(0),
                                 ConstantPointerNull::get(B.getPtrTy())});
  return It->second;
}

Value *FunctionRaiser::getSequence() {
  if (Sequence)
    return Sequence;
  IRBuilder<> B(&*F.getEntryBlock().getFirstInsertionPt());
  Sequence = B.CreateAlloca(I32, nullptr, "node.group.call");
  B.CreateStore(B.getInt32(0), Sequence);
  return Sequence;
}

Value *FunctionRaiser::load(IRBuilder<> &B, unsigned Register, Value *Offset,
                            Type *Ty) {
  Function *Load = Intrinsic::getOrInsertDeclaration(
      &M, Intrinsic::dx_resource_load_rawbuffer, {Ty, HandleTy});
  Value *Loaded =
      B.CreateCall(Load, {getBuffer(Register), Offset, PoisonValue::get(I32)});
  return B.CreateExtractValue(Loaded, 0);
}

void FunctionRaiser::store(IRBuilder<> &B, unsigned Register, Value *Offset,
                           Value *V) {
  Function *Store = Intrinsic::getOrInsertDeclaration(
      &M, Intrinsic::dx_resource_store_rawbuffer, {HandleTy, V->getType()});
  B.CreateCall(Store, {getBuffer(Register), Offset, PoisonValue::get(I32), V});
}

Value *FunctionRaiser::atomicAdd(IRBuilder<> &B, unsigned Register,
                                 Value *Offset, Value *V) {
  Value *Ptr =
      B.CreateIntrinsic(B.getPtrTy(), Intrinsic::dx_resource_getpointer,
                        {getBuffer(Register), Offset});
  return B.CreateAtomicRMW(AtomicRMWInst::Add, Ptr, V, MaybeAlign(),
                           AtomicOrdering::Monotonic, SyncScope::System);
}

std::optional<OutputHandle> FunctionRaiser::traceOutput(Value *V) {
  auto Code = getNodeOpcode(V);
  if (!Code)
    return std::nullopt;
  auto &CI = *cast<CallInst>(V);
  switch (*Code) {
  case CreateNodeOutputHandle: {
    auto *Index = dyn_cast<ConstantInt>(CI.getArgOperand(1));
    if (!Index || Index->getZExtValue() > 255)
      return std::nullopt;
    return OutputHandle{unsigned(Index->getZExtValue()),
                        ConstantInt::get(I32, 0)};
  }
  case AnnotateNodeHandle:
    return traceOutput(CI.getArgOperand(1));
  case IndexNodeHandle: {
    auto Base = traceOutput(CI.getArgOperand(1));
    if (!Base || !CI.getArgOperand(2)->getType()->isIntegerTy(32))
      return std::nullopt;
    Base->ArrayIndex = CI.getArgOperand(2);
    return Base;
  }
  default:
    return std::nullopt;
  }
}

std::optional<RecordHandle> FunctionRaiser::traceRecord(Value *V) {
  auto Code = getNodeOpcode(V);
  if (!Code || *Code != AnnotateNodeRecordHandle)
    return std::nullopt;
  auto &Annotate = *cast<CallInst>(V);
  auto *Info = dyn_cast<Constant>(Annotate.getArgOperand(2));
  auto *Size = Info
                   ? dyn_cast_or_null<ConstantInt>(Info->getAggregateElement(1))
                   : nullptr;
  if (!Size)
    return std::nullopt;
  Value *Source = Annotate.getArgOperand(1);
  auto SourceCode = getNodeOpcode(Source);
  if (!SourceCode)
    return std::nullopt;
  uint32_t RecordSize = uint32_t(Size->getZExtValue());
  if (*SourceCode == CreateNodeInputRecordHandle)
    return RecordHandle{InputRecordsRegister, ConstantInt::get(I32, 0),
                        RecordSize};
  if (*SourceCode != AllocateNodeOutputRecords)
    return std::nullopt;
  Value *First = Allocations.lookup(Source);
  auto Output = traceOutput(cast<CallInst>(Source)->getArgOperand(1));
  if (!First || !Output)
    return std::nullopt;
  return RecordHandle{FirstOutputRegister + Output->Output, First, RecordSize};
}

/// Allocates \p Count records of \p Output and returns the first one's index
/// in the output's group buffer. A group-uniform call takes the claim slot of
/// its sequence number; the first thread to claim it allocates for the group,
/// the others read its result back. Lanes run in order and waves run one at a
/// time between barriers, so the winner's result is stored before any other
/// thread reads it.
Value *FunctionRaiser::emitAllocation(IRBuilder<> &B,
                                      const OutputHandle &Output, Value *Count,
                                      bool PerThread) {
  Value *Zero = B.getInt32(0);
  Value *Performs = B.getTrue();
  Value *SlotOffset = nullptr;
  if (!PerThread) {
    Value *Seq = getSequence();
    Value *K = B.CreateLoad(I32, Seq);
    B.CreateStore(B.CreateAdd(K, B.getInt32(1)), Seq);
    Value *HasSlot = B.CreateICmpULT(K, loadWord(B, B.getInt32(ClaimCapacity)));
    atomicAdd(B, LaunchStateRegister, B.getInt32(Overflow),
              B.CreateZExt(B.CreateNot(HasSlot), I32));
    SlotOffset = guard(B, HasSlot,
                       B.CreateAdd(loadWord(B, B.getInt32(ClaimOffset)),
                                   B.CreateMul(K, B.getInt32(ClaimSize))));
    Value *Claims =
        atomicAdd(B, LaunchStateRegister, SlotOffset, B.getInt32(1));
    Performs = B.CreateAnd(HasSlot, B.CreateICmpEQ(Claims, Zero));
  }
  Value *Granted = B.CreateSelect(Performs, Count, Zero);
  Value *First =
      atomicAdd(B, LaunchStateRegister,
                outputField(B, Output.Output, OutputCounter), Granted);
  Value *Logs = B.CreateICmpNE(Granted, Zero);
  Value *LogIndex = atomicAdd(B, LaunchStateRegister, B.getInt32(LogCount),
                              B.CreateZExt(Logs, I32));
  Value *LogsInRange = B.CreateAnd(
      Logs, B.CreateICmpULT(LogIndex, loadWord(B, B.getInt32(LogCapacity))));
  Value *Entry =
      guard(B, LogsInRange,
            B.CreateAdd(loadWord(B, B.getInt32(LogOffset)),
                        B.CreateMul(LogIndex, B.getInt32(LogEntrySize))));
  Value *Fields[] = {B.getInt32(Output.Output), Output.ArrayIndex, First,
                     Granted};
  for (unsigned I = 0; I != 4; ++I)
    store(B, LaunchStateRegister, B.CreateAdd(Entry, B.getInt32(4 * I)),
          Fields[I]);
  if (PerThread)
    return First;
  Value *Result = B.CreateAdd(SlotOffset, B.getInt32(4));
  store(B, LaunchStateRegister,
        B.CreateSelect(Performs, Result, B.getInt32(OutOfBoundsOffset)), First);
  return loadWord(B, Result);
}

bool FunctionRaiser::raiseAllocation(CallInst &CI) {
  auto Output = traceOutput(CI.getArgOperand(1));
  auto *PerThread = dyn_cast<ConstantInt>(CI.getArgOperand(3));
  if (!Output || !PerThread || !CI.getArgOperand(2)->getType()->isIntegerTy(32))
    return false;
  IRBuilder<> B(&CI);
  Allocations[&CI] =
      emitAllocation(B, *Output, CI.getArgOperand(2), !PerThread->isZero());
  return true;
}

bool FunctionRaiser::raiseIncrement(CallInst &CI) {
  auto Output = traceOutput(CI.getArgOperand(1));
  auto *PerThread = dyn_cast<ConstantInt>(CI.getArgOperand(3));
  if (!Output || !PerThread || !CI.getArgOperand(2)->getType()->isIntegerTy(32))
    return false;
  IRBuilder<> B(&CI);
  emitAllocation(B, *Output, CI.getArgOperand(2), !PerThread->isZero());
  CI.eraseFromParent();
  return true;
}

Value *FunctionRaiser::gepOffset(IRBuilder<> &B, GetElementPtrInst &GEP) {
  Value *Offset = B.getInt32(0);
  for (gep_type_iterator GTI = gep_type_begin(GEP), E = gep_type_end(GEP);
       GTI != E; ++GTI) {
    Value *Index = GTI.getOperand();
    if (StructType *Struct = GTI.getStructTypeOrNull()) {
      unsigned Field = cast<ConstantInt>(Index)->getZExtValue();
      Offset = B.CreateAdd(
          Offset,
          B.getInt32(DL.getStructLayout(Struct)->getElementOffset(Field)));
      continue;
    }
    uint64_t Stride = GTI.getSequentialElementStride(DL);
    Offset = B.CreateAdd(Offset, B.CreateMul(B.CreateSExtOrTrunc(Index, I32),
                                             B.getInt32(uint32_t(Stride))));
  }
  return Offset;
}

/// Rewrites the users of record pointer \p Ptr, \p Offset bytes into
/// \p Register, onto raw-buffer accesses. Returns false, changing nothing it
/// cannot undo, if a user is not a GEP, load, store or atomic.
bool FunctionRaiser::rewriteRecordUses(Value *Ptr, Value *Offset,
                                       unsigned Register,
                                       SmallVectorImpl<Instruction *> &Dead) {
  for (User *U : Ptr->users()) {
    auto *I = dyn_cast<Instruction>(U);
    if (!I)
      return false;
    if (auto *GEP = dyn_cast<GetElementPtrInst>(I)) {
      if (GEP->getPointerOperand() != Ptr)
        return false;
      for (auto GTI = gep_type_begin(*GEP), E = gep_type_end(*GEP); GTI != E;
           ++GTI)
        if (GTI.getStructTypeOrNull() && !isa<ConstantInt>(GTI.getOperand()))
          return false;
      continue;
    }
    if (auto *Load = dyn_cast<LoadInst>(I)) {
      if (Load->getType()->isAggregateType())
        return false;
      continue;
    }
    if (auto *Store = dyn_cast<StoreInst>(I)) {
      if (Store->getPointerOperand() != Ptr ||
          Store->getValueOperand()->getType()->isAggregateType())
        return false;
      continue;
    }
    if (auto *RMW = dyn_cast<AtomicRMWInst>(I)) {
      if (RMW->getPointerOperand() != Ptr)
        return false;
      continue;
    }
    if (auto *CmpXchg = dyn_cast<AtomicCmpXchgInst>(I)) {
      if (CmpXchg->getPointerOperand() != Ptr)
        return false;
      continue;
    }
    return false;
  }
  for (User *U : make_early_inc_range(Ptr->users())) {
    auto *I = cast<Instruction>(U);
    IRBuilder<> B(I);
    if (auto *GEP = dyn_cast<GetElementPtrInst>(I)) {
      if (!rewriteRecordUses(GEP, B.CreateAdd(Offset, gepOffset(B, *GEP)),
                             Register, Dead))
        return false;
      Dead.push_back(GEP);
      continue;
    }
    if (auto *Load = dyn_cast<LoadInst>(I)) {
      Load->replaceAllUsesWith(load(B, Register, Offset, Load->getType()));
      Dead.push_back(Load);
      continue;
    }
    if (auto *Store = dyn_cast<StoreInst>(I)) {
      store(B, Register, Offset, Store->getValueOperand());
      Dead.push_back(Store);
      continue;
    }
    Value *Address =
        B.CreateIntrinsic(B.getPtrTy(), Intrinsic::dx_resource_getpointer,
                          {getBuffer(Register), Offset});
    if (auto *RMW = dyn_cast<AtomicRMWInst>(I)) {
      RMW->replaceAllUsesWith(B.CreateAtomicRMW(
          RMW->getOperation(), Address, RMW->getValOperand(), MaybeAlign(),
          AtomicOrdering::Monotonic, SyncScope::System));
      Dead.push_back(RMW);
      continue;
    }
    auto *CmpXchg = cast<AtomicCmpXchgInst>(I);
    CmpXchg->replaceAllUsesWith(B.CreateAtomicCmpXchg(
        Address, CmpXchg->getCompareOperand(), CmpXchg->getNewValOperand(),
        MaybeAlign(), AtomicOrdering::Monotonic, AtomicOrdering::Monotonic,
        SyncScope::System));
    Dead.push_back(CmpXchg);
  }
  return true;
}

bool FunctionRaiser::raiseRecordPtr(CallInst &CI) {
  auto Record = traceRecord(CI.getArgOperand(1));
  if (!Record || !CI.getArgOperand(2)->getType()->isIntegerTy(32))
    return false;
  IRBuilder<> B(&CI);
  // Records are packed at their size, so an index past a group's records
  // reaches the next buffer offset, which the scheduler leaves out of bounds.
  Value *Offset =
      B.CreateMul(B.CreateAdd(Record->FirstRecord, CI.getArgOperand(2)),
                  B.getInt32(Record->RecordSize));
  SmallVector<Instruction *, 16> Dead;
  if (!rewriteRecordUses(&CI, Offset, Record->Register, Dead))
    return false;
  // Users are recorded before the GEPs they use.
  for (Instruction *I : Dead)
    I->eraseFromParent();
  return true;
}

bool FunctionRaiser::raiseIsValid(CallInst &CI) {
  auto Output = traceOutput(CI.getArgOperand(1));
  if (!Output)
    return false;
  IRBuilder<> B(&CI);
  Value *Index = Output->ArrayIndex;
  Value *InRange = B.CreateICmpULT(
      Index, loadWord(B, outputField(B, Output->Output, OutputArrayCount)));
  Value *Word = guard(B, InRange,
                      B.CreateAdd(loadWord(B, outputField(B, Output->Output,
                                                          OutputValidOffset)),
                                  B.CreateMul(Index, B.getInt32(4))));
  CI.replaceAllUsesWith(B.CreateICmpNE(loadWord(B, Word), B.getInt32(0)));
  CI.eraseFromParent();
  return true;
}

/// Node records live in device memory, so a record barrier is a device
/// memory barrier, synchronizing the group when the semantic flags ask.
bool FunctionRaiser::raiseBarrier(CallInst &CI) {
  auto *Semantics = dyn_cast<ConstantInt>(CI.getArgOperand(2));
  if (!Semantics)
    return false;
  constexpr uint64_t GroupSync = 1;
  IRBuilder<> B(&CI);
  B.CreateCall(Intrinsic::getOrInsertDeclaration(
      &M, Semantics->getZExtValue() & GroupSync
              ? Intrinsic::dx_device_memory_barrier_with_group_sync
              : Intrinsic::dx_device_memory_barrier));
  CI.eraseFromParent();
  return true;
}

bool FunctionRaiser::run() {
  SmallVector<CallInst *, 32> Calls;
  for (Instruction &I : instructions(F))
    if (auto *CI = dyn_cast<CallInst>(&I); CI && getNodeOpcode(*CI))
      Calls.push_back(CI);
  if (Calls.empty())
    return false;

  bool Changed = false;
  // Allocations first: record pointers and their annotations look them up.
  for (CallInst *CI : Calls)
    if (*getNodeOpcode(*CI) == AllocateNodeOutputRecords)
      Changed |= raiseAllocation(*CI);
  for (CallInst *CI : Calls) {
    switch (*getNodeOpcode(*CI)) {
    case GetNodeRecordPtr:
      if (raiseRecordPtr(*CI)) {
        CI->replaceAllUsesWith(PoisonValue::get(CI->getType()));
        CI->eraseFromParent();
        Changed = true;
      }
      break;
    case IncrementOutputCount:
      Changed |= raiseIncrement(*CI);
      break;
    case OutputComplete:
      CI->eraseFromParent();
      Changed = true;
      break;
    case GetInputRecordCount:
    case FinishedCrossGroupSharingOp:
    case GetRemainingRecursionLevels: {
      uint64_t Code = *getNodeOpcode(*CI);
      IRBuilder<> B(CI);
      Value *Word =
          loadWord(B, B.getInt32(Code == GetInputRecordCount ? InputRecordCount
                                 : Code == GetRemainingRecursionLevels
                                     ? RemainingRecursionLevels
                                     : FinishedCrossGroupSharing));
      if (CI->getType()->isIntegerTy(1))
        Word = B.CreateICmpNE(Word, B.getInt32(0));
      CI->replaceAllUsesWith(Word);
      CI->eraseFromParent();
      Changed = true;
      break;
    }
    case NodeOutputIsValid:
      Changed |= raiseIsValid(*CI);
      break;
    case BarrierByNodeRecordHandle:
      Changed |= raiseBarrier(*CI);
      break;
    default:
      break;
    }
  }

  // The handle-producing calls are dead once their consumers are raised.
  bool Erased = true;
  while (Erased) {
    Erased = false;
    for (Instruction &I : make_early_inc_range(instructions(F))) {
      auto *CI = dyn_cast<CallInst>(&I);
      if (!CI || !CI->use_empty())
        continue;
      auto Code = getNodeOpcode(*CI);
      if (!Code || (*Code != AllocateNodeOutputRecords &&
                    *Code != CreateNodeOutputHandle &&
                    *Code != IndexNodeHandle && *Code != AnnotateNodeHandle &&
                    *Code != CreateNodeInputRecordHandle &&
                    *Code != AnnotateNodeRecordHandle))
        continue;
      CI->eraseFromParent();
      Erased = Changed = true;
    }
  }
  return Changed;
}

} // namespace

bool raiseNodeOps(Module &M) {
  bool Changed = false;
  for (Function &F : M)
    if (!F.isDeclaration())
      Changed |= FunctionRaiser(F).run();
  return Changed;
}

} // namespace feme::dxil::node
