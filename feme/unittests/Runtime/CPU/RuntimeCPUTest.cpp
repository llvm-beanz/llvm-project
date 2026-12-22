//===- RuntimeCPUTest.cpp - Tests for libFeMeRuntimeCPU helper IR --------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// These tests JIT-compile the actual `libFeMeRuntimeCPU` bitcode (see
// feme/runtime/CPU/FeMeRuntimeCPU.c and "Runtime Support Library" in
// feme/docs/FeMeCPUDesign.md) with MCJIT and call its canonical
// `feme.cpu.resource.*` helpers directly against a real, host-allocated
// heap laid out exactly as `feme::cpu::FemeDescriptor`
// (feme/include/feme/Target/CPU/RuntimeABI.h) describes -- this exercises
// the actual bounds-checking and format-conversion logic, not just that the
// IR parses. A thin per-test wrapper function (returning `void` and writing
// its result through an out-parameter) is added to the JIT'd module for
// each call under test, sidestepping any question of how the host's C ABI
// would return an LLVM-vector-typed value.
//
//===----------------------------------------------------------------------===//

#include "RuntimeCPUJITTest.h"

#include "feme/Target/CPU/RuntimeABI.h"

#include "llvm/ADT/Twine.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "gtest/gtest.h"

#include <algorithm>
#include <array>
#include <iterator>
#include <limits>
#include <thread>

feme::cpu::RuntimeCPUJITTest::~RuntimeCPUJITTest() = default;

using namespace feme::cpu;
using namespace llvm;

namespace {

class RuntimeCPUTest : public RuntimeCPUJITTest {
protected:
  /// Adds `void @<Name>(ptr heap, i32 heap_count, i32 descriptor_index, i64
  /// offset, i1 mask, ptr out)` calling the load `feme.cpu.resource.load.*`
  /// function named \p Callee and storing its result through `out`.
  Function *addLoadWrapper(StringRef Name, StringRef Callee) {
    Function *Target = getRuntimeFunction(*M, Callee);
    assert(Target && "runtime function not found in libFeMeRuntimeCPU bitcode");
    Type *ElemTy = Target->getReturnType();
    LLVMContext &C = M->getContext();
    Type *PtrTy = PointerType::get(C, 0);
    FunctionType *WrapperTy =
        FunctionType::get(Type::getVoidTy(C),
                          {PtrTy, Type::getInt32Ty(C), Type::getInt32Ty(C),
                           Type::getInt64Ty(C), Type::getInt1Ty(C), PtrTy},
                          false);
    Function *Wrapper =
        Function::Create(WrapperTy, Function::ExternalLinkage, Name, M);
    BasicBlock *BB = BasicBlock::Create(C, "entry", Wrapper);
    IRBuilder<> Builder(BB);
    auto ArgIt = Wrapper->arg_begin();
    Value *Heap = &*ArgIt++;
    Value *HeapCount = &*ArgIt++;
    Value *Index = &*ArgIt++;
    Value *Offset = &*ArgIt++;
    Value *Mask = &*ArgIt++;
    Value *Out = &*ArgIt++;
    Value *Result =
        Builder.CreateCall(Target, {Heap, HeapCount, Index, Offset, Mask});
    Builder.CreateStore(Result, Out);
    Builder.CreateRetVoid();
    (void)ElemTy;
    return keepForJIT(Wrapper);
  }

  /// The store counterpart of `addLoadWrapper`: `void @<Name>(ptr heap, i32
  /// heap_count, i32 descriptor_index, i64 offset, ptr value_ptr, i1 mask)`,
  /// loading the value to store from `value_ptr` (again sidestepping the
  /// vector-argument ABI question).
  ///
  /// A `ValueTy` that Clang's own C ABI lowering would pass by value
  /// differently from its plain IR type needs its value adapted to
  /// `Target`'s *actual* (coerced) parameter type before the call, exactly
  /// as a real coerced C call site would. Two distinct coercion shapes
  /// occur among this runtime's own overloads: an odd-width vector whose
  /// size already matches a *wider* legal vector once padded up (e.g.
  /// `<3 x float>`/`<3 x i16>`, coerced to `<4 x i32>`/`<2 x i32>` -- roadmap
  /// H6g-b-a-i-a-i-c: widen with an extra poison lane, then bitcast), and a
  /// narrow vector whose size already exactly matches a scalar integer
  /// register (e.g. `<2 x half>`, coerced to a bare `i32` -- roadmap H124c:
  /// no widening needed, just a same-size bitcast). This matches how
  /// `feme::cpu::ResourceCalls`' own generated calls survive being linked
  /// against this same coercion (see "Descriptor formats" in
  /// FeMeCPUDesign.md): the call is only safe because
  /// `feme::cpu::ResourceLoweringPass` builds it with the logical,
  /// uncoerced type in the *caller* module before `Linker::linkInModule`
  /// merges in this runtime bitcode -- not because the coercion doesn't
  /// exist.
  Function *addStoreWrapper(StringRef Name, StringRef Callee, Type *ValueTy) {
    Function *Target = getRuntimeFunction(*M, Callee);
    assert(Target && "runtime function not found in libFeMeRuntimeCPU bitcode");
    LLVMContext &C = M->getContext();
    Type *PtrTy = PointerType::get(C, 0);
    FunctionType *WrapperTy =
        FunctionType::get(Type::getVoidTy(C),
                          {PtrTy, Type::getInt32Ty(C), Type::getInt32Ty(C),
                           Type::getInt64Ty(C), PtrTy, Type::getInt1Ty(C)},
                          false);
    Function *Wrapper =
        Function::Create(WrapperTy, Function::ExternalLinkage, Name, M);
    BasicBlock *BB = BasicBlock::Create(C, "entry", Wrapper);
    IRBuilder<> Builder(BB);
    auto ArgIt = Wrapper->arg_begin();
    Value *Heap = &*ArgIt++;
    Value *HeapCount = &*ArgIt++;
    Value *Index = &*ArgIt++;
    Value *Offset = &*ArgIt++;
    Value *ValuePtr = &*ArgIt++;
    Value *Mask = &*ArgIt++;
    Value *Value_ = Builder.CreateLoad(ValueTy, ValuePtr);
    Type *ActualParamTy = Target->getFunctionType()->getParamType(4);
    if (ActualParamTy != ValueTy) {
      const DataLayout &DL = M->getDataLayout();
      if (DL.getTypeSizeInBits(ValueTy) ==
          DL.getTypeSizeInBits(ActualParamTy)) {
        // Same total width already (e.g. `<2 x half>` -> `i32`): no
        // widening needed, just reinterpret the bits directly.
        Value_ = Builder.CreateBitCast(Value_, ActualParamTy);
      } else {
        auto *NarrowVecTy = cast<FixedVectorType>(ValueTy);
        unsigned NarrowCount = NarrowVecTy->getNumElements();
        SmallVector<int, 4> WidenMask;
        for (unsigned I = 0; I < NarrowCount; ++I)
          WidenMask.push_back(I);
        WidenMask.push_back(-1); // One extra poison lane, matching Clang.
        Value *Widened = Builder.CreateShuffleVector(
            Value_, PoisonValue::get(ValueTy), WidenMask);
        Value_ = Builder.CreateBitCast(Widened, ActualParamTy);
      }
    }
    Builder.CreateCall(Target, {Heap, HeapCount, Index, Offset, Value_, Mask});
    Builder.CreateRetVoid();
    return keepForJIT(Wrapper);
  }

  using LoadFn = void (*)(void *, uint32_t, uint32_t, uint64_t, bool, void *);
  using StoreFn = void (*)(void *, uint32_t, uint32_t, uint64_t, void *, bool);
  // `feme.cpu.resource.getdimensions.typed.i32` (roadmap H144) takes no
  // element index/byte offset at all -- see `ResourceCallKind
  // ::GetDimensionsTyped`'s own doc comment -- so, unlike every load/store
  // above, its host-callable signature needs no wrapper to sidestep a
  // vector-ABI question: it is already plain scalars throughout, safe to
  // resolve and call directly.
  using GetDimensionsFn = uint32_t (*)(void *, uint32_t, uint32_t, bool);
  using RawGetDimensionsFn = uint32_t (*)(void *, uint32_t, uint32_t, uint64_t,
                                          uint64_t, bool);

  /// MCJIT compiles the whole module the first time any function's address
  /// is resolved, so a test needing more than one wrapper (see
  /// `RawLoadStoreRoundTrip` below) must add all of them with
  /// `addLoadWrapper`/`addStoreWrapper` before resolving any of their
  /// addresses with `resolve`. `getLoadWrapper`/`getStoreWrapper` are the
  /// add-then-immediately-resolve shorthand for the common single-wrapper
  /// case.
  LoadFn getLoadWrapper(StringRef Name, StringRef Callee) {
    return resolve<LoadFn>(addLoadWrapper(Name, Callee));
  }

  StoreFn getStoreWrapper(StringRef Name, StringRef Callee, Type *ValueTy) {
    return resolve<StoreFn>(addStoreWrapper(Name, Callee, ValueTy));
  }

  GetDimensionsFn getGetDimensionsFn(StringRef Callee) {
    Function *Target = getRuntimeFunction(*M, Callee);
    assert(Target && "runtime function not found in libFeMeRuntimeCPU bitcode");
    return resolve<GetDimensionsFn>(Target);
  }

  RawGetDimensionsFn getRawGetDimensionsFn() {
    Function *Target =
        getRuntimeFunction(*M, "feme.cpu.resource.getdimensions.raw.i32");
    assert(Target && "runtime function not found in libFeMeRuntimeCPU bitcode");
    return resolve<RawGetDimensionsFn>(Target);
  }
};

TEST_F(RuntimeCPUTest, StructuredCounterSemanticsAndGuards) {
  Function *Target =
      getRuntimeFunction(*M, "feme.cpu.resource.atomic.updatecounter.i32");
  ASSERT_TRUE(Target);
  using CounterFn =
      int32_t (*)(void *, uint32_t, uint32_t, uint64_t, int32_t, bool);
  CounterFn Update = resolve<CounterFn>(Target);
  uint32_t Counter = 7;
  FemeDescriptor Heap[1] = {};
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Structured);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV | FEME_DESCRIPTOR_HAS_COUNTER;
  Heap[0].Counter = &Counter;
  EXPECT_EQ(Update(Heap, 1, 0, 0, 1, true), 7);
  EXPECT_EQ(Counter, 8u);
  EXPECT_EQ(Update(Heap, 1, 0, 0, -1, true), 7);
  EXPECT_EQ(Counter, 7u);
  EXPECT_EQ(Update(Heap, 1, 0, 0, 1, false), 0);
  EXPECT_EQ(Update(Heap, 1, 0, 4, 1, true), 0);
  EXPECT_EQ(Update(Heap, 1, 0, 0, 2, true), 0);
  EXPECT_EQ(Update(nullptr, 0, 0, 0, 1, true), 0);
  EXPECT_EQ(Update(Heap, 1, 1, 0, 1, true), 0);
  Heap[0].Flags = FEME_DESCRIPTOR_HAS_COUNTER;
  EXPECT_EQ(Update(Heap, 1, 0, 0, 1, true), 0);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;
  EXPECT_EQ(Update(Heap, 1, 0, 0, 1, true), 0);
  Heap[0].Flags |= FEME_DESCRIPTOR_HAS_COUNTER;
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Raw);
  EXPECT_EQ(Update(Heap, 1, 0, 0, 1, true), 0);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Structured);
  Heap[0].Counter = reinterpret_cast<unsigned char *>(&Counter) + 1;
  EXPECT_EQ(Update(Heap, 1, 0, 0, 1, true), 0);
  Heap[0].Counter = nullptr;
  EXPECT_EQ(Update(Heap, 1, 0, 0, 1, true), 0);
  EXPECT_EQ(Counter, 7u);
  Heap[0].Counter = &Counter;
  Counter = 0;
  EXPECT_EQ(Update(Heap, 1, 0, 0, -1, true), -1);
  EXPECT_EQ(Counter, UINT32_MAX);
  EXPECT_EQ(Update(Heap, 1, 0, 0, 1, true), -1);
  EXPECT_EQ(Counter, 0u);
}

TEST_F(RuntimeCPUTest, StructuredCounterMissingStorageValidation) {
  Function *Target =
      getRuntimeFunction(*M, "feme.cpu.resource.atomic.updatecounter.i32");
  ASSERT_TRUE(Target);
  using CounterFn =
      int32_t (*)(void *, uint32_t, uint32_t, uint64_t, int32_t, bool);
  CounterFn Update = resolve<CounterFn>(Target);
  struct Policy {
    unsigned Calls = 0;
    unsigned Failures = 0;
    int32_t Result = -7;
    static int32_t validate(void *Context, uint64_t Offset, uint64_t Size,
                            uint32_t Flags) {
      auto &State = *static_cast<Policy *>(Context);
      EXPECT_EQ(Offset, 0u);
      EXPECT_EQ(Size, sizeof(uint32_t));
      EXPECT_EQ(Flags, 1u);
      ++State.Calls;
      return State.Result;
    }
    static void recordFailure(void *Context, int32_t Result) {
      auto &State = *static_cast<Policy *>(Context);
      EXPECT_EQ(Result, State.Result);
      ++State.Failures;
    }
  } State;
  FemeResourceAccessGuard Guard{Policy::validate, Policy::recordFailure,
                                &State};
  uint32_t Data = 11, Counter = 7;
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = &Data;
  Heap[0].SizeInBytes = sizeof(Data);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Structured);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;
  Heap[0].AccessGuard = &Guard;
  EXPECT_EQ(Update(Heap, 1, 0, 0, 1, true), 0);
  EXPECT_EQ(State.Calls, 1u);
  EXPECT_EQ(State.Failures, 1u);
  EXPECT_EQ(Update(Heap, 1, 0, 0, 1, false), 0);
  EXPECT_EQ(Update(Heap, 1, 0, 4, 1, true), 0);
  EXPECT_EQ(Update(Heap, 1, 0, 0, 2, true), 0);
  EXPECT_EQ(Update(Heap, 1, 1, 0, 1, true), 0);
  Heap[0].Data = nullptr;
  Heap[0].SizeInBytes = 0;
  EXPECT_EQ(Update(Heap, 1, 0, 0, 1, true), 0);
  EXPECT_EQ(State.Calls, 1u);
  EXPECT_EQ(State.Failures, 1u);
  Heap[0].Counter = &Counter;
  Heap[0].Flags |= FEME_DESCRIPTOR_HAS_COUNTER;
  EXPECT_EQ(Update(Heap, 1, 0, 0, 1, true), 0);
  EXPECT_EQ(Counter, 7u);
  EXPECT_EQ(State.Calls, 2u);
  EXPECT_EQ(State.Failures, 2u);
  State.Result = 0;
  EXPECT_EQ(Update(Heap, 1, 0, 0, 1, true), 7);
  EXPECT_EQ(Counter, 8u);
  EXPECT_EQ(State.Calls, 3u);
  EXPECT_EQ(State.Failures, 2u);
  Heap[0].AccessGuard = nullptr;
  Heap[0].Data = &Data;
  Heap[0].SizeInBytes = sizeof(Data);
  Heap[0].Counter = nullptr;
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;
  EXPECT_EQ(Update(Heap, 1, 0, 0, 1, true), 0);
  EXPECT_EQ(Data, 11u);
}

TEST_F(RuntimeCPUTest, StructuredCounterConcurrentUpdates) {
  Function *Target =
      getRuntimeFunction(*M, "feme.cpu.resource.atomic.updatecounter.i32");
  ASSERT_TRUE(Target);
  using CounterFn =
      int32_t (*)(void *, uint32_t, uint32_t, uint64_t, int32_t, bool);
  CounterFn Update = resolve<CounterFn>(Target);
  uint32_t Counter = 0;
  FemeDescriptor Heap[1] = {};
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Structured);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV | FEME_DESCRIPTOR_HAS_COUNTER;
  Heap[0].Counter = &Counter;
  std::array<std::array<uint32_t, 128>, 4> Results{};
  std::array<std::thread, 4> Threads;
  for (unsigned I = 0; I < Threads.size(); ++I)
    Threads[I] = std::thread([&, I] {
      for (auto &Result : Results[I])
        Result = Update(Heap, 1, 0, 0, 1, true);
    });
  for (auto &Thread : Threads)
    Thread.join();
  EXPECT_EQ(Counter, 512u);
  std::array<bool, 512> Seen{};
  for (const auto &ThreadResults : Results)
    for (auto Result : ThreadResults) {
      ASSERT_LT(Result, Seen.size());
      EXPECT_FALSE(Seen[Result]);
      Seen[Result] = true;
    }
}

TEST_F(RuntimeCPUTest, TypedLoadIdentityFormat) {
  float Storage[4] = {1.0f, 2.0f, 3.0f, 4.0f};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);

  LoadFn Load = getLoadWrapper("test_typed_load_identity",
                               "feme.cpu.resource.load.typed.v4f32");
  ASSERT_TRUE(Load);
  float Result[4] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_FLOAT_EQ(Result[0], 1.0f);
  EXPECT_FLOAT_EQ(Result[1], 2.0f);
  EXPECT_FLOAT_EQ(Result[2], 3.0f);
  EXPECT_FLOAT_EQ(Result[3], 4.0f);
}

TEST_F(RuntimeCPUTest, TypedLoadPackedR8G8B8A8Unorm) {
  // R=255, G=128, B=64, A=0, little-endian.
  uint32_t Storage = 0x00u << 24 | 0x40u << 16 | 0x80u << 8 | 0xFFu;
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = &Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R8G8B8A8_UNORM);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);

  LoadFn Load = getLoadWrapper("test_typed_load_packed",
                               "feme.cpu.resource.load.typed.v4f32");
  ASSERT_TRUE(Load);
  float Result[4] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_NEAR(Result[0], 1.0f, 1e-6f);
  EXPECT_NEAR(Result[1], 128.0f / 255.0f, 1e-6f);
  EXPECT_NEAR(Result[2], 64.0f / 255.0f, 1e-6f);
  EXPECT_NEAR(Result[3], 0.0f, 1e-6f);
}

TEST_F(RuntimeCPUTest, TypedLoadPackedR8G8B8A8Snorm) {
  // R=127 (1.0), G=-127 (-1.0), B=64, A=-128 (clamped to -1.0), little-endian.
  uint32_t Storage = 0x80u << 24 | 0x40u << 16 | 0x81u << 8 | 0x7Fu;
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = &Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R8G8B8A8_SNORM);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);

  LoadFn Load = getLoadWrapper("test_typed_load_snorm_packed",
                               "feme.cpu.resource.load.typed.v4f32");
  ASSERT_TRUE(Load);
  float Result[4] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_NEAR(Result[0], 1.0f, 1e-6f);
  EXPECT_NEAR(Result[1], -1.0f, 1e-6f);
  EXPECT_NEAR(Result[2], 64.0f / 127.0f, 1e-6f);
  EXPECT_NEAR(Result[3], -1.0f, 1e-6f); // -128 clamps to -1.0.
}

TEST_F(RuntimeCPUTest, TypedLoadOutOfBoundsIndexReadsZeroWithoutTouchingHeap) {
  LoadFn Load = getLoadWrapper("test_typed_load_oob",
                               "feme.cpu.resource.load.typed.v4f32");
  ASSERT_TRUE(Load);
  float Result[4] = {9.0f, 9.0f, 9.0f, 9.0f};
  // heap_count == 0: the descriptor index is always out of range, and
  // %heap itself is never dereferenced (see "Bounds checking").
  Load(nullptr, 0, 0, 0, true, Result);
  EXPECT_FLOAT_EQ(Result[0], 0.0f);
  EXPECT_FLOAT_EQ(Result[1], 0.0f);
  EXPECT_FLOAT_EQ(Result[2], 0.0f);
  EXPECT_FLOAT_EQ(Result[3], 0.0f);
}

TEST_F(RuntimeCPUTest, TypedLoadInactiveMaskReadsZero) {
  float Storage[4] = {5.0f, 5.0f, 5.0f, 5.0f};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);

  LoadFn Load = getLoadWrapper("test_typed_load_inactive_mask",
                               "feme.cpu.resource.load.typed.v4f32");
  ASSERT_TRUE(Load);
  float Result[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  Load(Heap, 1, 0, 0, /*mask=*/false, Result);
  EXPECT_FLOAT_EQ(Result[0], 0.0f);
}

TEST_F(RuntimeCPUTest, TypedLoadKindMismatchIsTreatedAsOutOfBounds) {
  // A `Kind::CBuffer` descriptor read through the typed-buffer helper: "a
  // descriptor kind mismatch ... is treated as an out-of-bounds access"
  // (see "Lowering").
  float Storage[4] = {2.0f, 2.0f, 2.0f, 2.0f};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::CBuffer);

  LoadFn Load = getLoadWrapper("test_typed_load_kind_mismatch",
                               "feme.cpu.resource.load.typed.v4f32");
  ASSERT_TRUE(Load);
  float Result[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_FLOAT_EQ(Result[0], 0.0f);
}

TEST_F(RuntimeCPUTest, TypedStoreRoundTrips) {
  float Storage[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  StoreFn Store =
      getStoreWrapper("test_typed_store", "feme.cpu.resource.store.typed.v4f32",
                      FixedVectorType::get(Type::getFloatTy(Ctx), 4));
  ASSERT_TRUE(Store);
  float ToStore[4] = {7.0f, 8.0f, 9.0f, 10.0f};
  Store(Heap, 1, 0, 0, ToStore, true);
  EXPECT_FLOAT_EQ(Storage[0], 7.0f);
  EXPECT_FLOAT_EQ(Storage[1], 8.0f);
  EXPECT_FLOAT_EQ(Storage[2], 9.0f);
  EXPECT_FLOAT_EQ(Storage[3], 10.0f);
}

TEST_F(RuntimeCPUTest, TypedStoreDroppedWithoutUavFlag) {
  // An SRV (no `FEME_DESCRIPTOR_UAV` bit) is read-only: the store must be
  // silently dropped rather than corrupting it.
  float Storage[4] = {3.0f, 3.0f, 3.0f, 3.0f};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);

  StoreFn Store = getStoreWrapper(
      "test_typed_store_no_uav", "feme.cpu.resource.store.typed.v4f32",
      FixedVectorType::get(Type::getFloatTy(Ctx), 4));
  ASSERT_TRUE(Store);
  float ToStore[4] = {9.0f, 9.0f, 9.0f, 9.0f};
  Store(Heap, 1, 0, 0, ToStore, true);
  EXPECT_FLOAT_EQ(Storage[0], 3.0f);
}

TEST_F(RuntimeCPUTest, TypedStoreSnormRoundTrips) {
  uint32_t Storage = 0;
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = &Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R8G8B8A8_SNORM);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  // Both wrappers must be added before either address is resolved (see
  // `resolve`'s comment above): MCJIT compiles the whole module on the
  // first address resolution.
  Function *StoreWrapper = addStoreWrapper(
      "test_typed_store_snorm", "feme.cpu.resource.store.typed.v4f32",
      FixedVectorType::get(Type::getFloatTy(Ctx), 4));
  Function *LoadWrapper = addLoadWrapper("test_typed_load_snorm_roundtrip",
                                         "feme.cpu.resource.load.typed.v4f32");
  StoreFn Store = resolve<StoreFn>(StoreWrapper);
  LoadFn Load = resolve<LoadFn>(LoadWrapper);
  ASSERT_TRUE(Store);
  ASSERT_TRUE(Load);

  // 1.0, -1.0, 0.5 (rounds to 64/127), out-of-range 2.0 clamped to 1.0.
  float ToStore[4] = {1.0f, -1.0f, 0.5f, 2.0f};
  Store(Heap, 1, 0, 0, ToStore, true);

  float Result[4] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_NEAR(Result[0], 1.0f, 1e-6f);
  EXPECT_NEAR(Result[1], -1.0f, 1e-6f);
  EXPECT_NEAR(Result[2], 64.0f / 127.0f, 1e-2f);
  EXPECT_NEAR(Result[3], 1.0f, 1e-6f);
}

TEST_F(RuntimeCPUTest, TypedLoadV4I32IdentityFormat) {
  // (V4) `<4 x i32>`, the `R32G32B32A32_UINT`/`_SINT` identity-format
  // counterpart of the `<4 x float>` view above -- see
  // femeCpuResourceLoadTypedV4I32 in FeMeRuntimeCPU.c.
  int32_t Storage[4] = {-1, 2, -3, 4};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_SINT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);

  LoadFn Load = getLoadWrapper("test_typed_load_v4i32",
                               "feme.cpu.resource.load.typed.v4i32");
  ASSERT_TRUE(Load);
  int32_t Result[4] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_EQ(Result[0], -1);
  EXPECT_EQ(Result[1], 2);
  EXPECT_EQ(Result[2], -3);
  EXPECT_EQ(Result[3], 4);
}

TEST_F(RuntimeCPUTest, TypedBufferFloatComponentMappings) {
  Function *Wrappers[] = {
      addLoadWrapper("swizzle_scalar_f", "feme.cpu.resource.load.typed.f32"),
      addLoadWrapper("swizzle_two_f", "feme.cpu.resource.load.typed.v2f32"),
      addLoadWrapper("swizzle_four_f", "feme.cpu.resource.load.typed.v4f32")};
  LoadFn Loads[] = {resolve<LoadFn>(Wrappers[0]), resolve<LoadFn>(Wrappers[1]),
                    resolve<LoadFn>(Wrappers[2])};
  const unsigned Widths[] = {1, 2, 4};
  float Storage[] = {1.25f, -2.5f, 3.75f, -4.5f};
  FemeDescriptor Heap[2] = {};
  auto &Descriptor = Heap[1];
  Descriptor.Data = Storage;
  Descriptor.SizeInBytes = sizeof(Storage);
  Descriptor.Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Descriptor.Kind = static_cast<uint32_t>(ResourceKind::Typed);
  Descriptor.Swizzle =
      packImageSwizzle(ImageComponentSwizzle::B, ImageComponentSwizzle::R,
                       ImageComponentSwizzle::Zero, ImageComponentSwizzle::One);
  const float Expected[] = {3.75f, 1.25f, 0.0f, 1.0f};
  for (unsigned I = 0; I != 3; ++I) {
    ASSERT_TRUE(Loads[I]);
    alignas(16) float Result[4] = {42, 42, 42, 42};
    Loads[I](Heap, 2, 1, 0, true, Result);
    for (unsigned C = 0; C != 4; ++C)
      EXPECT_FLOAT_EQ(Result[C], C < Widths[I] ? Expected[C] : 42.0f);
  }
  Descriptor.Format = static_cast<uint32_t>(ResourceFormat::R32_FLOAT);
  Descriptor.SizeInBytes = sizeof(float);
  Descriptor.Swizzle =
      packImageSwizzle(ImageComponentSwizzle::A, ImageComponentSwizzle::G,
                       ImageComponentSwizzle::B, ImageComponentSwizzle::One);
  alignas(16) float Result[4] = {};
  Loads[2](Heap, 2, 1, 0, true, Result);
  const float Padded[] = {1, 0, 0, 1};
  for (unsigned C = 0; C != 4; ++C)
    EXPECT_FLOAT_EQ(Result[C], Padded[C]);
  Heap[0] = Descriptor;
  Heap[0].Data = nullptr;
  Heap[0].SizeInBytes = 0;
  Descriptor.Data = reinterpret_cast<void *>(uintptr_t{1});
  for (unsigned I = 0; I != 3; ++I) {
    for (unsigned Case = 0; Case != 5; ++Case) {
      std::fill(std::begin(Result), std::end(Result), 42.0f);
      Loads[I](Case == 3 ? nullptr : Heap, Case == 3 ? 0 : 2,
               Case == 2   ? 2
               : Case == 4 ? 0
                           : 1,
               Case == 1 ? 1 : 0, Case != 0, Result);
      for (unsigned C = 0; C != 4; ++C)
        EXPECT_FLOAT_EQ(Result[C], C < Widths[I] ? 0.0f : 42.0f);
    }
  }
}

TEST_F(RuntimeCPUTest, TypedBufferIntegerComponentMappings) {
  Function *Wrappers[] = {
      addLoadWrapper("swizzle_scalar_i", "feme.cpu.resource.load.typed.i32"),
      addLoadWrapper("swizzle_two_i", "feme.cpu.resource.load.typed.v2i32"),
      addLoadWrapper("swizzle_four_i", "feme.cpu.resource.load.typed.v4i32")};
  LoadFn Loads[] = {resolve<LoadFn>(Wrappers[0]), resolve<LoadFn>(Wrappers[1]),
                    resolve<LoadFn>(Wrappers[2])};
  const unsigned Widths[] = {1, 2, 4};
  int32_t Storage[] = {-1, 2, -3, 4};
  FemeDescriptor Heap[2] = {};
  auto &Descriptor = Heap[1];
  Descriptor.Data = Storage;
  Descriptor.SizeInBytes = sizeof(Storage);
  Descriptor.Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_SINT);
  Descriptor.Kind = static_cast<uint32_t>(ResourceKind::Typed);
  Descriptor.Swizzle =
      packImageSwizzle(ImageComponentSwizzle::B, ImageComponentSwizzle::R,
                       ImageComponentSwizzle::Zero, ImageComponentSwizzle::One);
  const int32_t Expected[] = {-3, -1, 0, 1};
  for (unsigned I = 0; I != 3; ++I) {
    ASSERT_TRUE(Loads[I]);
    alignas(16) int32_t Result[4] = {42, 42, 42, 42};
    Loads[I](Heap, 2, 1, 0, true, Result);
    for (unsigned C = 0; C != 4; ++C)
      EXPECT_EQ(Result[C], C < Widths[I] ? Expected[C] : 42);
  }
  Descriptor.Format = static_cast<uint32_t>(ResourceFormat::R32_UINT);
  Descriptor.SizeInBytes = sizeof(uint32_t);
  Descriptor.Swizzle =
      packImageSwizzle(ImageComponentSwizzle::A, ImageComponentSwizzle::G,
                       ImageComponentSwizzle::B, ImageComponentSwizzle::One);
  alignas(16) int32_t Result[4] = {};
  Loads[2](Heap, 2, 1, 0, true, Result);
  const int32_t Padded[] = {1, 0, 0, 1};
  for (unsigned C = 0; C != 4; ++C)
    EXPECT_EQ(Result[C], Padded[C]);
  Heap[0] = Descriptor;
  Heap[0].Data = nullptr;
  Heap[0].SizeInBytes = 0;
  Descriptor.Data = reinterpret_cast<void *>(uintptr_t{1});
  for (unsigned I = 0; I != 3; ++I) {
    for (unsigned Case = 0; Case != 5; ++Case) {
      std::fill(std::begin(Result), std::end(Result), 42);
      Loads[I](Case == 3 ? nullptr : Heap, Case == 3 ? 0 : 2,
               Case == 2   ? 2
               : Case == 4 ? 0
                           : 1,
               Case == 1 ? 1 : 0, Case != 0, Result);
      for (unsigned C = 0; C != 4; ++C)
        EXPECT_EQ(Result[C], C < Widths[I] ? 0 : 42);
    }
  }
}

TEST_F(RuntimeCPUTest, TypedLoadV4I32InactiveMaskReadsZero) {
  int32_t Storage[4] = {5, 5, 5, 5};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_UINT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);

  LoadFn Load = getLoadWrapper("test_typed_load_v4i32_inactive_mask",
                               "feme.cpu.resource.load.typed.v4i32");
  ASSERT_TRUE(Load);
  int32_t Result[4] = {1, 1, 1, 1};
  Load(Heap, 1, 0, 0, /*mask=*/false, Result);
  EXPECT_EQ(Result[0], 0);
}

TEST_F(RuntimeCPUTest, TypedLoadRGB32IntegersUsePhysicalStrideAndBounds) {
  Function *Wrappers[] = {
      addLoadWrapper("rgb_scalar", "feme.cpu.resource.load.typed.i32"),
      addLoadWrapper("rgb_two", "feme.cpu.resource.load.typed.v2i32"),
      addLoadWrapper("rgb_four", "feme.cpu.resource.load.typed.v4i32")};
  LoadFn Loads[] = {resolve<LoadFn>(Wrappers[0]), resolve<LoadFn>(Wrappers[1]),
                    resolve<LoadFn>(Wrappers[2])};
  const unsigned Widths[] = {1, 2, 4};
  uint32_t Storage[] = {42,          42, 42, 0x80000001u, 0xffffffffu,
                        0x01000001u, 91, 92, 0xabcdef01u};
  FemeDescriptor Heap[1] = {};
  Heap[0].SizeInBytes = 8 * sizeof(uint32_t);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);
  for (ResourceFormat Format :
       {ResourceFormat::R32G32B32_UINT, ResourceFormat::R32G32B32_SINT}) {
    SCOPED_TRACE(static_cast<uint32_t>(Format));
    Heap[0].Format = static_cast<uint32_t>(Format);
    Heap[0].Data = Storage;
    const uint32_t Expected[] = {0x80000001u, 0xffffffffu, 0x01000001u, 1};
    for (unsigned I = 0; I != 3; ++I) {
      ASSERT_TRUE(Loads[I]);
      alignas(16) uint32_t Result[4] = {42, 42, 42, 42};
      Loads[I](Heap, 1, 0, 1, true, Result);
      for (unsigned C = 0; C != 4; ++C)
        EXPECT_EQ(Result[C], C < Widths[I] ? Expected[C] : 42u);
    }
    Heap[0].Data = reinterpret_cast<void *>(uintptr_t{1});
    for (uint64_t Index :
         {uint64_t{1}, uint64_t{2}, uint64_t{3}, uint64_t{0xffffffffu}}) {
      alignas(16) uint32_t Result[4] = {42, 42, 42, 42};
      Loads[2](Heap, 1, 0, Index, Index != 1, Result);
      for (uint32_t Component : Result)
        EXPECT_EQ(Component, 0u);
    }
  }
  EXPECT_EQ(Storage[8], 0xabcdef01u);
}

TEST_F(RuntimeCPUTest, TypedStoreRGB32IntegersRemainUnsupported) {
  StoreFn Store =
      getStoreWrapper("rgb_store", "feme.cpu.resource.store.typed.v4i32",
                      FixedVectorType::get(Type::getInt32Ty(Ctx), 4));
  ASSERT_TRUE(Store);
  uint32_t Storage[] = {42, 42, 42, 42};
  uint32_t Value[] = {11, 12, 13, 14};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = 3 * sizeof(uint32_t);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;
  for (ResourceFormat Format :
       {ResourceFormat::R32G32B32_UINT, ResourceFormat::R32G32B32_SINT}) {
    Heap[0].Format = static_cast<uint32_t>(Format);
    Store(Heap, 1, 0, 0, Value, true);
    for (uint32_t Component : Storage)
      EXPECT_EQ(Component, 42u);
  }
}

TEST_F(RuntimeCPUTest, TypedStoreV4I32RoundTrips) {
  int32_t Storage[4] = {0, 0, 0, 0};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_UINT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  StoreFn Store = getStoreWrapper(
      "test_typed_store_v4i32", "feme.cpu.resource.store.typed.v4i32",
      FixedVectorType::get(Type::getInt32Ty(Ctx), 4));
  ASSERT_TRUE(Store);
  int32_t ToStore[4] = {7, 8, 9, 10};
  Store(Heap, 1, 0, 0, ToStore, true);
  EXPECT_EQ(Storage[0], 7);
  EXPECT_EQ(Storage[1], 8);
  EXPECT_EQ(Storage[2], 9);
  EXPECT_EQ(Storage[3], 10);
}

TEST_F(RuntimeCPUTest, TypedStoreV4I32DroppedWithoutUavFlag) {
  int32_t Storage[4] = {3, 3, 3, 3};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_UINT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);

  StoreFn Store = getStoreWrapper(
      "test_typed_store_v4i32_no_uav", "feme.cpu.resource.store.typed.v4i32",
      FixedVectorType::get(Type::getInt32Ty(Ctx), 4));
  ASSERT_TRUE(Store);
  int32_t ToStore[4] = {9, 9, 9, 9};
  Store(Heap, 1, 0, 0, ToStore, true);
  EXPECT_EQ(Storage[0], 3);
}

// (Roadmap H8d) `R32G32_FLOAT` is one of the 21 formats newly widened
// into `isTexelBufferFormatSupported`'s scope this row, reached through
// `femeCpuResourceLoadTypedV4F32`/`StoreTypedV4F32`'s new generic-table
// dispatch (`femeRTImageFormatElementSize`/`UnpackImageTexel`/
// `PackImageTexel`) rather than any hard-coded special case -- this is
// also the one genuine `femeRTPackImageTexel` gap this row closed (no
// `case 2` existed before).
TEST_F(RuntimeCPUTest, TypedStoreLoadV4F32R32G32FloatRoundTrips) {
  float Storage[2] = {0.0f, 0.0f};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32_FLOAT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  Function *StoreWrapper = addStoreWrapper(
      "test_typed_store_r32g32_float", "feme.cpu.resource.store.typed.v4f32",
      FixedVectorType::get(Type::getFloatTy(Ctx), 4));
  Function *LoadWrapper = addLoadWrapper("test_typed_load_r32g32_float",
                                         "feme.cpu.resource.load.typed.v4f32");
  StoreFn Store = resolve<StoreFn>(StoreWrapper);
  LoadFn Load = resolve<LoadFn>(LoadWrapper);
  ASSERT_TRUE(Store);
  ASSERT_TRUE(Load);

  float ToStore[4] = {1.5f, -2.5f, 999.0f, 999.0f};
  Store(Heap, 1, 0, 0, ToStore, true);
  EXPECT_FLOAT_EQ(Storage[0], 1.5f);
  EXPECT_FLOAT_EQ(Storage[1], -2.5f);

  float Result[4] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_FLOAT_EQ(Result[0], 1.5f);
  EXPECT_FLOAT_EQ(Result[1], -2.5f);
  EXPECT_FLOAT_EQ(Result[2], 0.0f);
  EXPECT_FLOAT_EQ(Result[3], 1.0f);
}

// (Roadmap H8d) `R16G16B16A16_UINT` is both one of the 21 newly widened
// `isTexelBufferFormatSupported` formats *and* one of the 6 that also
// gained `isStorageTexelBufferFormatSupported` (real read+write texel-
// buffer capability) -- exercised here through
// `femeCpuResourceLoadTypedV4I32`/`StoreTypedV4I32`'s new generic-table
// dispatch.
TEST_F(RuntimeCPUTest, TypedStoreLoadV4I32R16G16B16A16UintRoundTrips) {
  uint16_t Storage[4] = {0, 0, 0, 0};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format =
      static_cast<uint32_t>(ResourceFormat::R16G16B16A16_UINT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  StoreFn Store;
  LoadFn Load;
  {
    Function *StoreWrapper = addStoreWrapper(
        "test_typed_store_r16g16b16a16_uint",
        "feme.cpu.resource.store.typed.v4i32",
        FixedVectorType::get(Type::getInt32Ty(Ctx), 4));
    Function *LoadWrapper = addLoadWrapper("test_typed_load_r16g16b16a16_uint",
                                           "feme.cpu.resource.load.typed.v4i32");
    Store = resolve<StoreFn>(StoreWrapper);
    Load = resolve<LoadFn>(LoadWrapper);
  }
  ASSERT_TRUE(Store);
  ASSERT_TRUE(Load);

  int32_t ToStore[4] = {1, 2, 3, 65535};
  Store(Heap, 1, 0, 0, ToStore, true);
  EXPECT_EQ(Storage[0], 1);
  EXPECT_EQ(Storage[1], 2);
  EXPECT_EQ(Storage[2], 3);
  EXPECT_EQ(Storage[3], 65535);

  int32_t Result[4] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_EQ(Result[0], 1);
  EXPECT_EQ(Result[1], 2);
  EXPECT_EQ(Result[2], 3);
  EXPECT_EQ(Result[3], 65535);
}

TEST_F(RuntimeCPUTest, TypedLoadPackedR8G8B8A8Uint) {
  // R=255, G=128, B=64, A=0, little-endian, zero-extended to i32.
  uint32_t Storage = 0x00u << 24 | 0x40u << 16 | 0x80u << 8 | 0xFFu;
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = &Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R8G8B8A8_UINT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);

  LoadFn Load = getLoadWrapper("test_typed_load_uint_packed",
                               "feme.cpu.resource.load.typed.v4i32");
  ASSERT_TRUE(Load);
  int32_t Result[4] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_EQ(Result[0], 255);
  EXPECT_EQ(Result[1], 128);
  EXPECT_EQ(Result[2], 64);
  EXPECT_EQ(Result[3], 0);
}

TEST_F(RuntimeCPUTest, TypedLoadPackedR8G8B8A8Sint) {
  // R=-1 (0xFF), G=127 (0x7F), B=-128 (0x80), A=1, little-endian,
  // sign-extended to i32.
  uint32_t Storage = 0x01u << 24 | 0x80u << 16 | 0x7Fu << 8 | 0xFFu;
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = &Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R8G8B8A8_SINT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);

  LoadFn Load = getLoadWrapper("test_typed_load_sint_packed",
                               "feme.cpu.resource.load.typed.v4i32");
  ASSERT_TRUE(Load);
  int32_t Result[4] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_EQ(Result[0], -1);
  EXPECT_EQ(Result[1], 127);
  EXPECT_EQ(Result[2], -128);
  EXPECT_EQ(Result[3], 1);
}

TEST_F(RuntimeCPUTest, TypedStorePackedR8G8B8A8UintRoundTrips) {
  uint32_t Storage = 0;
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = &Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R8G8B8A8_UINT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  // Both wrappers must be added before either address is resolved (see
  // `resolve`'s comment above): MCJIT compiles the whole module on the
  // first address resolution.
  Function *StoreWrapper = addStoreWrapper(
      "test_typed_store_uint_packed", "feme.cpu.resource.store.typed.v4i32",
      FixedVectorType::get(Type::getInt32Ty(Ctx), 4));
  Function *LoadWrapper =
      addLoadWrapper("test_typed_load_uint_packed_roundtrip",
                     "feme.cpu.resource.load.typed.v4i32");
  StoreFn Store = resolve<StoreFn>(StoreWrapper);
  LoadFn Load = resolve<LoadFn>(LoadWrapper);
  ASSERT_TRUE(Store);
  ASSERT_TRUE(Load);

  int32_t ToStore[4] = {255, 128, 64, 0};
  Store(Heap, 1, 0, 0, ToStore, true);

  int32_t Result[4] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_EQ(Result[0], 255);
  EXPECT_EQ(Result[1], 128);
  EXPECT_EQ(Result[2], 64);
  EXPECT_EQ(Result[3], 0);
}

TEST_F(RuntimeCPUTest, TypedStorePackedR8G8B8A8SintRoundTrips) {
  uint32_t Storage = 0;
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = &Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R8G8B8A8_SINT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  Function *StoreWrapper = addStoreWrapper(
      "test_typed_store_sint_packed", "feme.cpu.resource.store.typed.v4i32",
      FixedVectorType::get(Type::getInt32Ty(Ctx), 4));
  Function *LoadWrapper =
      addLoadWrapper("test_typed_load_sint_packed_roundtrip",
                     "feme.cpu.resource.load.typed.v4i32");
  StoreFn Store = resolve<StoreFn>(StoreWrapper);
  LoadFn Load = resolve<LoadFn>(LoadWrapper);
  ASSERT_TRUE(Store);
  ASSERT_TRUE(Load);

  int32_t ToStore[4] = {-1, 127, -128, 1};
  Store(Heap, 1, 0, 0, ToStore, true);

  int32_t Result[4] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_EQ(Result[0], -1);
  EXPECT_EQ(Result[1], 127);
  EXPECT_EQ(Result[2], -128);
  EXPECT_EQ(Result[3], 1);
}

TEST_F(RuntimeCPUTest, TypedIntegerStoreSaturationAndTruncation) {
  Function *Wrappers[] = {
      addStoreWrapper("store_scalar", "feme.cpu.resource.store.typed.i32",
                      Type::getInt32Ty(Ctx)),
      addStoreWrapper("store_v2", "feme.cpu.resource.store.typed.v2i32",
                      FixedVectorType::get(Type::getInt32Ty(Ctx), 2)),
      addStoreWrapper("store_v4", "feme.cpu.resource.store.typed.v4i32",
                      FixedVectorType::get(Type::getInt32Ty(Ctx), 4))};
  StoreFn Stores[3];
  for (unsigned I = 0; I < 3; ++I) {
    Stores[I] = resolve<StoreFn>(Wrappers[I]);
    ASSERT_TRUE(Stores[I]);
  }
  struct FormatCase {
    ResourceFormat Format;
    unsigned Channels, Bytes;
    bool Signed;
  };
  const FormatCase Cases[] = {{ResourceFormat::R8_UINT, 1, 1, false},
                              {ResourceFormat::R8_SINT, 1, 1, true},
                              {ResourceFormat::R8G8_UINT, 2, 1, false},
                              {ResourceFormat::R8G8_SINT, 2, 1, true},
                              {ResourceFormat::R8G8B8A8_UINT, 4, 1, false},
                              {ResourceFormat::R8G8B8A8_SINT, 4, 1, true},
                              {ResourceFormat::R16_UINT, 1, 2, false},
                              {ResourceFormat::R16_SINT, 1, 2, true},
                              {ResourceFormat::R16G16_UINT, 2, 2, false},
                              {ResourceFormat::R16G16_SINT, 2, 2, true},
                              {ResourceFormat::R16G16B16A16_UINT, 4, 2, false},
                              {ResourceFormat::R16G16B16A16_SINT, 4, 2, true}};
  const int32_t Inputs[] = {INT32_MIN, -1, 256, INT32_MAX};
  for (const auto &Case : Cases)
    for (bool Saturate : {false, true})
      for (unsigned Rotation = 0; Rotation < 4; ++Rotation) {
        SCOPED_TRACE(static_cast<unsigned>(Case.Format));
        SCOPED_TRACE(Saturate);
        std::array<uint32_t, 8> Storage;
        Storage.fill(0x7faabbcc);
        auto Expected = Storage;
        FemeDescriptor Heap[1] = {};
        Heap[0].Data = Storage.data() + 2;
        Heap[0].SizeInBytes = Case.Channels * Case.Bytes;
        Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);
        Heap[0].Format = static_cast<uint32_t>(Case.Format);
        Heap[0].Flags =
            FEME_DESCRIPTOR_UAV |
            (Saturate ? FEME_DESCRIPTOR_SATURATE_INTEGER_STORES : 0);
        int32_t Values[4];
        for (unsigned Channel = 0; Channel < Case.Channels; ++Channel) {
          Values[Channel] = Inputs[(Rotation + Channel) % 4];
          uint32_t Value = static_cast<uint32_t>(Values[Channel]);
          if (Saturate) {
            if (Case.Signed) {
              int32_t Min = -(1 << (Case.Bytes * 8 - 1));
              int32_t Max = (1 << (Case.Bytes * 8 - 1)) - 1;
              Value = static_cast<uint32_t>(Values[Channel] < Min ? Min
                                            : Values[Channel] > Max
                                                ? Max
                                                : Values[Channel]);
            } else {
              uint32_t Max = (1u << (Case.Bytes * 8)) - 1;
              Value = Value > Max ? Max : Value;
            }
          }
          std::memcpy(reinterpret_cast<unsigned char *>(Expected.data() + 2) +
                          Channel * Case.Bytes,
                      &Value, Case.Bytes);
        }
        StoreFn Store = Stores[Case.Channels == 1   ? 0
                               : Case.Channels == 2 ? 1
                                                    : 2];
        Store(Heap, 1, 0, 0, Values, true);
        EXPECT_EQ(Storage, Expected);
        for (unsigned Channel = 0; Channel < Case.Channels; ++Channel)
          Values[Channel] = reinterpret_cast<const unsigned char *>(
                                Expected.data() + 2)[Channel * Case.Bytes] == 0
                                ? 1
                                : 0;
        Store(Heap, 1, 0, 0, Values, false);
        Store(Heap, 1, 0, 1, Values, true);
        Heap[0].Flags &= ~FEME_DESCRIPTOR_UAV;
        Store(Heap, 1, 0, 0, Values, true);
        EXPECT_EQ(Storage, Expected);
      }
}

TEST_F(RuntimeCPUTest, TypedLoadOutOfRangeOffsetReadsZero) {
  float Storage[4] = {1.0f, 2.0f, 3.0f, 4.0f};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage); // Room for one element only.
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);

  LoadFn Load = getLoadWrapper("test_typed_load_offset_oob",
                               "feme.cpu.resource.load.typed.v4f32");
  ASSERT_TRUE(Load);
  float Result[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  // Element index 1 is past the one-element buffer.
  Load(Heap, 1, 0, 1, true, Result);
  EXPECT_FLOAT_EQ(Result[0], 0.0f);
}

// Roadmap L9 follow-up: `OpImageFetch`/`OpImageRead` always return a full
// `<4 x T>` per SPIR-V's own spec regardless of the underlying format's
// real channel count, so a single-channel-format texel buffer's own
// *read* side still goes through the `<4 x float>`/`<4 x i32>` (V4) views
// above, not the scalar ones below -- `femeCpuResourceLoadTypedV4F32`/
// `V4I32` (FeMeRuntimeCPU.c) must therefore also decode `R32_FLOAT`/
// `R32_UINT`/`R32_SINT` directly (zero/one-padding the unread G/B/A
// lanes), not just the identity 4-component and packed byte formats they
// already handled.
TEST_F(RuntimeCPUTest, TypedLoadV4F32ScalarFormat) {
  float Storage[1] = {3.5f};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32_FLOAT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);

  LoadFn Load = getLoadWrapper("test_typed_load_v4f32_scalar_format",
                               "feme.cpu.resource.load.typed.v4f32");
  ASSERT_TRUE(Load);
  float Result[4] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_FLOAT_EQ(Result[0], 3.5f);
  EXPECT_FLOAT_EQ(Result[1], 0.0f);
  EXPECT_FLOAT_EQ(Result[2], 0.0f);
  EXPECT_FLOAT_EQ(Result[3], 1.0f);
}

TEST_F(RuntimeCPUTest, TypedStoreV4F32ScalarFormatStoresOnlyFirstLane) {
  float Storage[1] = {0.0f};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32_FLOAT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  Function *StoreWrapper = addStoreWrapper(
      "test_typed_store_v4f32_scalar_format",
      "feme.cpu.resource.store.typed.v4f32",
      FixedVectorType::get(Type::getFloatTy(Ctx), 4));
  StoreFn Store = resolve<StoreFn>(StoreWrapper);
  ASSERT_TRUE(Store);

  float ToStore[4] = {7.5f, 8.5f, 9.5f, 10.5f};
  Store(Heap, 1, 0, 0, ToStore, true);
  EXPECT_FLOAT_EQ(Storage[0], 7.5f);
}

TEST_F(RuntimeCPUTest, TypedLoadV4I32ScalarFormat) {
  int32_t Storage[1] = {-7};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32_SINT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);

  LoadFn Load = getLoadWrapper("test_typed_load_v4i32_scalar_format",
                               "feme.cpu.resource.load.typed.v4i32");
  ASSERT_TRUE(Load);
  int32_t Result[4] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_EQ(Result[0], -7);
  EXPECT_EQ(Result[1], 0);
  EXPECT_EQ(Result[2], 0);
  EXPECT_EQ(Result[3], 1);
}

TEST_F(RuntimeCPUTest, TypedStoreV4I32ScalarFormatStoresOnlyFirstLane) {
  int32_t Storage[1] = {0};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32_UINT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  Function *StoreWrapper = addStoreWrapper(
      "test_typed_store_v4i32_scalar_format",
      "feme.cpu.resource.store.typed.v4i32",
      FixedVectorType::get(Type::getInt32Ty(Ctx), 4));
  StoreFn Store = resolve<StoreFn>(StoreWrapper);
  ASSERT_TRUE(Store);

  int32_t ToStore[4] = {42, 43, 44, 45};
  Store(Heap, 1, 0, 0, ToStore, true);
  EXPECT_EQ(Storage[0], 42);
}

// Roadmap L9: the scalar (single-channel-format) typed-buffer view, the
// shape `dxc`'s own `OpImageWrite` emits for a single-channel
// `RWBuffer<int>`/`RWBuffer<float>` -- see
// `isSupportedTexelElementType`'s own comment, SPIRVResourceLowering.cpp.
// Unlike the `<4 x float>`/`<4 x i32>` (V4) views above,
// `femeCpuResourceLoadTypedF32`/`I32` reuse the image-sampling path's own
// `femeRTImageFormatElementSize`/`femeRTUnpackImageTexel(I32)` tables, so
// these tests exercise that reuse directly rather than a second,
// independent conversion implementation.

TEST_F(RuntimeCPUTest, TypedLoadScalarF32IdentityFormat) {
  float Storage[1] = {3.5f};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32_FLOAT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);

  LoadFn Load = getLoadWrapper("test_typed_load_scalar_f32",
                               "feme.cpu.resource.load.typed.f32");
  ASSERT_TRUE(Load);
  float Result = 0.0f;
  Load(Heap, 1, 0, 0, true, &Result);
  EXPECT_FLOAT_EQ(Result, 3.5f);
}

TEST_F(RuntimeCPUTest, TypedLoadScalarF32InactiveMaskReadsZero) {
  float Storage[1] = {3.5f};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32_FLOAT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);

  LoadFn Load = getLoadWrapper("test_typed_load_scalar_f32_inactive_mask",
                               "feme.cpu.resource.load.typed.f32");
  ASSERT_TRUE(Load);
  float Result = 1.0f;
  Load(Heap, 1, 0, 0, /*mask=*/false, &Result);
  EXPECT_FLOAT_EQ(Result, 0.0f);
}

TEST_F(RuntimeCPUTest, TypedLoadScalarF32UnrecognizedFormatReadsZero) {
  // A format `femeRTImageFormatElementSize` does not decode (here, a
  // block-compressed one this project never uses for a typed buffer)
  // reads zero rather than aliasing element 0 -- see that function's own
  // comment.
  float Storage[1] = {3.5f};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::ASTC_4x4_UNORM);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);

  LoadFn Load = getLoadWrapper("test_typed_load_scalar_f32_unrecognized",
                               "feme.cpu.resource.load.typed.f32");
  ASSERT_TRUE(Load);
  float Result = 1.0f;
  Load(Heap, 1, 0, 0, true, &Result);
  EXPECT_FLOAT_EQ(Result, 0.0f);
}

TEST_F(RuntimeCPUTest, TypedStoreScalarF32RoundTrips) {
  float Storage[1] = {0.0f};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32_FLOAT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  StoreFn Store =
      getStoreWrapper("test_typed_store_scalar_f32",
                      "feme.cpu.resource.store.typed.f32", Type::getFloatTy(Ctx));
  ASSERT_TRUE(Store);
  float ToStore = 42.5f;
  Store(Heap, 1, 0, 0, &ToStore, true);
  EXPECT_FLOAT_EQ(Storage[0], 42.5f);
}

TEST_F(RuntimeCPUTest, TypedStoreScalarF32DroppedWithoutUavFlag) {
  float Storage[1] = {3.0f};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32_FLOAT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);

  StoreFn Store = getStoreWrapper("test_typed_store_scalar_f32_no_uav",
                                  "feme.cpu.resource.store.typed.f32",
                                  Type::getFloatTy(Ctx));
  ASSERT_TRUE(Store);
  float ToStore = 9.0f;
  Store(Heap, 1, 0, 0, &ToStore, true);
  EXPECT_FLOAT_EQ(Storage[0], 3.0f);
}

TEST_F(RuntimeCPUTest, TypedLoadScalarI32IdentityFormat) {
  int32_t Storage[1] = {-7};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32_SINT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);

  LoadFn Load = getLoadWrapper("test_typed_load_scalar_i32",
                               "feme.cpu.resource.load.typed.i32");
  ASSERT_TRUE(Load);
  int32_t Result = 0;
  Load(Heap, 1, 0, 0, true, &Result);
  EXPECT_EQ(Result, -7);
}

TEST_F(RuntimeCPUTest, TypedStoreScalarI32RoundTrips) {
  // The exact shape this milestone's own `Basic/Matrix/*.test` reduction
  // (`RWBuffer<int> In/Out; Out[0] = In[0];`) hits.
  int32_t Storage[1] = {0};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32_SINT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  StoreFn Store =
      getStoreWrapper("test_typed_store_scalar_i32",
                      "feme.cpu.resource.store.typed.i32", Type::getInt32Ty(Ctx));
  ASSERT_TRUE(Store);
  int32_t ToStore = 123;
  Store(Heap, 1, 0, 0, &ToStore, true);
  EXPECT_EQ(Storage[0], 123);
}

TEST_F(RuntimeCPUTest, TypedStoreScalarI32DroppedWithoutUavFlag) {
  int32_t Storage[1] = {3};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32_UINT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);

  StoreFn Store = getStoreWrapper("test_typed_store_scalar_i32_no_uav",
                                  "feme.cpu.resource.store.typed.i32",
                                  Type::getInt32Ty(Ctx));
  ASSERT_TRUE(Store);
  int32_t ToStore = 9;
  Store(Heap, 1, 0, 0, &ToStore, true);
  EXPECT_EQ(Storage[0], 3);
}

// (Roadmap L7a) `<2 x float>`/`<2 x i32>` typed-buffer load/store -- the
// shape a genuinely 2-channel `RWBuffer<float2>`/`RWBuffer<int2>` needs
// (e.g. `R32G32_FLOAT`/`R32G32_UINT`/`R32G32_SINT`), confirmed reachable
// by a real IR reduction of `Basic/Matrix/matrix_m-based_getter.test`'s
// own `RWBuffer<float2> OutVec2` write -- see
// `femeCpuResourceLoadTypedV2F32`/`StoreTypedV2F32`/`LoadTypedV2I32`/
// `StoreTypedV2I32` in FeMeRuntimeCPU.c and `isSupportedTexelElementType`'s
// own comment (SPIRVResourceLowering.cpp) for why this project's prior
// "never narrower than 4 or exactly 1" assumption was wrong for width 2.
TEST_F(RuntimeCPUTest, TypedLoadV2F32IdentityFormat) {
  float Storage[2] = {1.5f, -2.5f};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32_FLOAT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);

  LoadFn Load = getLoadWrapper("test_typed_load_v2f32",
                               "feme.cpu.resource.load.typed.v2f32");
  ASSERT_TRUE(Load);
  float Result[2] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_FLOAT_EQ(Result[0], 1.5f);
  EXPECT_FLOAT_EQ(Result[1], -2.5f);
}

TEST_F(RuntimeCPUTest, TypedLoadV2F32InactiveMaskReadsZero) {
  float Storage[2] = {5.0f, 5.0f};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32_FLOAT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);

  LoadFn Load = getLoadWrapper("test_typed_load_v2f32_inactive_mask",
                               "feme.cpu.resource.load.typed.v2f32");
  ASSERT_TRUE(Load);
  float Result[2] = {1.0f, 1.0f};
  Load(Heap, 1, 0, 0, /*mask=*/false, Result);
  EXPECT_FLOAT_EQ(Result[0], 0.0f);
  EXPECT_FLOAT_EQ(Result[1], 0.0f);
}

TEST_F(RuntimeCPUTest, TypedStoreV2F32RoundTrips) {
  // The exact shape `Basic/Matrix/matrix_m-based_getter.test`'s own real
  // IR reduction hit (`RWBuffer<float2> OutVec2; OutVec2[0] = m._m00_m01;`).
  float Storage[2] = {0.0f, 0.0f};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32_FLOAT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  StoreFn Store = getStoreWrapper(
      "test_typed_store_v2f32", "feme.cpu.resource.store.typed.v2f32",
      FixedVectorType::get(Type::getFloatTy(Ctx), 2));
  ASSERT_TRUE(Store);
  float ToStore[2] = {3.0f, 4.0f};
  Store(Heap, 1, 0, 0, ToStore, true);
  EXPECT_FLOAT_EQ(Storage[0], 3.0f);
  EXPECT_FLOAT_EQ(Storage[1], 4.0f);
}

TEST_F(RuntimeCPUTest, TypedStoreV2F32DroppedWithoutUavFlag) {
  float Storage[2] = {3.0f, 3.0f};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32_FLOAT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);

  StoreFn Store = getStoreWrapper(
      "test_typed_store_v2f32_no_uav", "feme.cpu.resource.store.typed.v2f32",
      FixedVectorType::get(Type::getFloatTy(Ctx), 2));
  ASSERT_TRUE(Store);
  float ToStore[2] = {9.0f, 9.0f};
  Store(Heap, 1, 0, 0, ToStore, true);
  EXPECT_FLOAT_EQ(Storage[0], 3.0f);
}

TEST_F(RuntimeCPUTest, TypedLoadV2I32IdentityFormat) {
  int32_t Storage[2] = {-7, 8};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32_SINT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);

  LoadFn Load = getLoadWrapper("test_typed_load_v2i32",
                               "feme.cpu.resource.load.typed.v2i32");
  ASSERT_TRUE(Load);
  int32_t Result[2] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_EQ(Result[0], -7);
  EXPECT_EQ(Result[1], 8);
}

TEST_F(RuntimeCPUTest, TypedStoreV2I32RoundTrips) {
  int32_t Storage[2] = {0, 0};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32_UINT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  StoreFn Store = getStoreWrapper(
      "test_typed_store_v2i32", "feme.cpu.resource.store.typed.v2i32",
      FixedVectorType::get(Type::getInt32Ty(Ctx), 2));
  ASSERT_TRUE(Store);
  int32_t ToStore[2] = {11, 12};
  Store(Heap, 1, 0, 0, ToStore, true);
  EXPECT_EQ(Storage[0], 11);
  EXPECT_EQ(Storage[1], 12);
}

TEST_F(RuntimeCPUTest, TypedStoreV2I32DroppedWithoutUavFlag) {
  int32_t Storage[2] = {3, 3};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32_UINT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);

  StoreFn Store = getStoreWrapper(
      "test_typed_store_v2i32_no_uav", "feme.cpu.resource.store.typed.v2i32",
      FixedVectorType::get(Type::getInt32Ty(Ctx), 2));
  ASSERT_TRUE(Store);
  int32_t ToStore[2] = {9, 9};
  Store(Heap, 1, 0, 0, ToStore, true);
  EXPECT_EQ(Storage[0], 3);
}

TEST_F(RuntimeCPUTest, GetDimensionsRawByteCountIsMetadataOnly) {
  RawGetDimensionsFn GetDimensions = getRawGetDimensionsFn();
  ASSERT_TRUE(GetDimensions);
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = reinterpret_cast<void *>(uintptr_t{1});
  Heap[0].SizeInBytes = 17;
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Raw);
  EXPECT_EQ(GetDimensions(Heap, 1, 0, 1, 0, true), 17u);
  EXPECT_EQ(GetDimensions(Heap, 1, 0, 1, 0, false), 0u);
  EXPECT_EQ(GetDimensions(Heap, 1, 0, 4, 1, true), 4u);
  EXPECT_EQ(GetDimensions(Heap, 1, 0, 0, 0, true), 0u);
  EXPECT_EQ(GetDimensions(Heap, 1, 0, 1, 18, true), 0u);
  Heap[0].Data = nullptr;
  EXPECT_EQ(GetDimensions(Heap, 1, 0, 1, 0, true), 0u);
}

TEST_F(RuntimeCPUTest, GetDimensionsStructuredCountsCompleteDeclaredElements) {
  RawGetDimensionsFn GetDimensions = getRawGetDimensionsFn();
  ASSERT_TRUE(GetDimensions);
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = reinterpret_cast<void *>(uintptr_t{1});
  Heap[0].SizeInBytes = 32;
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Structured);
  Heap[0].Stride = 4;
  EXPECT_EQ(GetDimensions(Heap, 1, 0, 12, 0, true), 2u);
  EXPECT_EQ(GetDimensions(Heap, 1, 0, 12, 0, false), 0u);
  Heap[0].SizeInBytes = 64;
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;
  EXPECT_EQ(GetDimensions(Heap, 1, 0, 20, 0, true), 3u);
  Heap[0].SizeInBytes = 8;
  EXPECT_EQ(GetDimensions(Heap, 1, 0, 12, 0, true), 0u);
  Heap[0].Data = nullptr;
  EXPECT_EQ(GetDimensions(Heap, 1, 0, 12, 0, true), 0u);
}

TEST_F(RuntimeCPUTest, GetDimensionsRawByteCountBoundsDoNotTouchHeap) {
  RawGetDimensionsFn GetDimensions = getRawGetDimensionsFn();
  ASSERT_TRUE(GetDimensions);
  EXPECT_EQ(GetDimensions(nullptr, 0, 0, 1, 0, true), 0u);
  EXPECT_EQ(GetDimensions(nullptr, 1, 1, 1, 0, true), 0u);
  EXPECT_EQ(GetDimensions(nullptr, 1, 0xffffffffu, 1, 0, true), 0u);
}

TEST_F(RuntimeCPUTest, GetDimensionsTypedReturnsElementCount) {
  // Roadmap H144: `Buffer<int4>`'s own `A.GetDimensions(dim)` -- a 4-wide
  // typed element format over a buffer sized for 3 elements.
  int32_t Storage[3][4] = {};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_UINT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);

  GetDimensionsFn GetDimensions =
      getGetDimensionsFn("feme.cpu.resource.getdimensions.typed.i32");
  ASSERT_TRUE(GetDimensions);
  EXPECT_EQ(GetDimensions(Heap, 1, 0, true), 3u);
}

TEST_F(RuntimeCPUTest, GetDimensionsTypedScalarFormatCountsWholeElements) {
  // `RWBuffer<float>`'s own `B.GetDimensions(dim)` -- a scalar (1-wide)
  // typed element format over a buffer sized for 5 elements.
  float Storage[5] = {};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32_FLOAT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  GetDimensionsFn GetDimensions =
      getGetDimensionsFn("feme.cpu.resource.getdimensions.typed.i32");
  ASSERT_TRUE(GetDimensions);
  EXPECT_EQ(GetDimensions(Heap, 1, 0, true), 5u);
}

TEST_F(RuntimeCPUTest, GetDimensionsTypedInactiveMaskReadsZero) {
  float Storage[5] = {};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32_FLOAT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);

  GetDimensionsFn GetDimensions =
      getGetDimensionsFn("feme.cpu.resource.getdimensions.typed.i32");
  ASSERT_TRUE(GetDimensions);
  EXPECT_EQ(GetDimensions(Heap, 1, 0, false), 0u);
}

TEST_F(RuntimeCPUTest, GetDimensionsTypedRGB32CountsOnlyCompleteElements) {
  GetDimensionsFn GetDimensions =
      getGetDimensionsFn("feme.cpu.resource.getdimensions.typed.i32");
  ASSERT_TRUE(GetDimensions);
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = reinterpret_cast<void *>(uintptr_t{1});
  Heap[0].SizeInBytes = 32;
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);
  for (ResourceFormat Format :
       {ResourceFormat::R32G32B32_UINT, ResourceFormat::R32G32B32_SINT}) {
    Heap[0].Format = static_cast<uint32_t>(Format);
    EXPECT_EQ(GetDimensions(Heap, 1, 0, true), 2u);
    EXPECT_EQ(GetDimensions(Heap, 1, 0, false), 0u);
  }
  Heap[0].Data = nullptr;
  EXPECT_EQ(GetDimensions(Heap, 1, 0, true), 0u);
}

TEST_F(RuntimeCPUTest, GetDimensionsTypedOutOfRangeIndexReadsZeroWithoutTouchingHeap) {
  // `femeRTLoadDescriptor` returns an all-zero `Loaded` (`Data = nullptr`)
  // for `DescriptorIndex >= HeapCount` without ever reading `Heap`'s own
  // memory -- pass a null heap pointer to prove that path is really taken,
  // mirroring `TypedLoadOutOfBoundsIndexReadsZeroWithoutTouchingHeap` above.
  GetDimensionsFn GetDimensions =
      getGetDimensionsFn("feme.cpu.resource.getdimensions.typed.i32");
  ASSERT_TRUE(GetDimensions);
  EXPECT_EQ(GetDimensions(/*Heap=*/nullptr, /*HeapCount=*/0,
                          /*DescriptorIndex=*/0, /*Mask=*/true),
            0u);
}

TEST_F(RuntimeCPUTest, TrustedFlagSkipsOffsetCheck) {
  // FEME_DESCRIPTOR_TRUSTED lets a deliberately over-reported access
  // through -- see "Per-descriptor control". The buffer is intentionally
  // undersized here to prove the check really was skipped.
  float Storage[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = 4; // Only one float's worth, not four.
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);
  Heap[0].Flags = FEME_DESCRIPTOR_TRUSTED;

  LoadFn Load = getLoadWrapper("test_typed_load_trusted",
                               "feme.cpu.resource.load.typed.v4f32");
  ASSERT_TRUE(Load);
  float Result[4] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_FLOAT_EQ(Result[0], 1.0f);
  EXPECT_FLOAT_EQ(Result[1], 2.0f);
}

TEST_F(RuntimeCPUTest, BufferWrappedScalarAccesses) {
  auto *RawLoad =
      addLoadWrapper("wrapped_raw_load", "feme.cpu.resource.load.raw.i32");
  auto *RawStore =
      addStoreWrapper("wrapped_raw_store", "feme.cpu.resource.store.raw.i32",
                      Type::getInt32Ty(Ctx));
  auto *TypedLoad =
      addLoadWrapper("wrapped_typed_load", "feme.cpu.resource.load.typed.i32");
  auto *TypedStore = addStoreWrapper("wrapped_typed_store",
                                     "feme.cpu.resource.store.typed.i32",
                                     Type::getInt32Ty(Ctx));
  auto *RawAtomic =
      getRuntimeFunction(*M, "feme.cpu.resource.atomic.add.raw.i32");
  auto *TypedAtomic =
      getRuntimeFunction(*M, "feme.cpu.resource.atomic.add.typed.i32");
  ASSERT_TRUE(RawAtomic);
  ASSERT_TRUE(TypedAtomic);
  keepForJIT(RawAtomic);
  keepForJIT(TypedAtomic);
  LoadFn Loads[]{resolve<LoadFn>(RawLoad), resolve<LoadFn>(TypedLoad)};
  StoreFn Stores[]{resolve<StoreFn>(RawStore), resolve<StoreFn>(TypedStore)};
  using AtomicFn =
      int32_t (*)(void *, uint32_t, uint32_t, uint64_t, int32_t, bool);
  AtomicFn Atomics[]{resolve<AtomicFn>(RawAtomic),
                     resolve<AtomicFn>(TypedAtomic)};
  unsigned Calls = 0;
  FemeResourceAccessGuard Guard{
      [](void *Context, uint64_t, uint64_t, uint32_t) -> int32_t {
        ++*static_cast<unsigned *>(Context);
        return 0;
      },
      [](void *, int32_t) { ADD_FAILURE() << "unexpected access failure"; },
      &Calls};
  // Wrapping accesses stay inside this allocation even before the fix.
  std::array<int32_t, 8> Before{91, 92, 93, 94, 11, 22, 33, 44};
  auto Storage = Before;
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage.data() + 4;
  Heap[0].SizeInBytes = 4 * sizeof(Storage[0]);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;
  Heap[0].AccessGuard = &Guard;
  for (auto Kind :
       {ResourceKind::Raw, ResourceKind::Structured, ResourceKind::Typed}) {
    bool Typed = Kind == ResourceKind::Typed;
    Heap[0].Kind = static_cast<uint32_t>(Kind);
    Heap[0].Stride = Kind == ResourceKind::Structured ? sizeof(int32_t) : 0;
    Heap[0].Format =
        Typed ? static_cast<uint32_t>(ResourceFormat::R32_UINT) : 0;
    std::array<uint64_t, 4> Indices =
        Typed ? std::array<uint64_t, 4>{uint64_t{1} << 62, UINT64_MAX,
                                        UINT64_MAX / 4, 4}
              : std::array<uint64_t, 4>{UINT64_MAX, UINT64_MAX - 3, 16, 13};
    for (auto Index : Indices) {
      Storage = Before;
      Calls = 0;
      int32_t Result = -1, Value = 99;
      Loads[Typed](Heap, 1, 0, Index, true, &Result);
      EXPECT_EQ(Result, 0);
      Stores[Typed](Heap, 1, 0, Index, &Value, true);
      if (Typed || Index % alignof(int32_t) == 0)
        EXPECT_EQ(Atomics[Typed](Heap, 1, 0, Index, 7, true), 0);
      EXPECT_EQ(Storage, Before);
      EXPECT_EQ(Calls, 0u);
    }
    Storage = Before;
    Calls = 0;
    uint64_t Last = Typed ? 3 : 12;
    int32_t Result = 0, Value = 99;
    Loads[Typed](Heap, 1, 0, Last, true, &Result);
    EXPECT_EQ(Result, 44);
    Stores[Typed](Heap, 1, 0, Last, &Value, true);
    EXPECT_EQ(Atomics[Typed](Heap, 1, 0, Last, 7, true), 99);
    auto Expected = Before;
    Expected.back() = 106;
    EXPECT_EQ(Storage, Expected);
    EXPECT_EQ(Calls, 3u);
  }
}

TEST_F(RuntimeCPUTest, TypedBufferWrappedVectorAccesses) {
  auto *LoadWrapper = addLoadWrapper("wrapped_vector_load",
                                     "feme.cpu.resource.load.typed.v4i32");
  auto *StoreWrapper = addStoreWrapper(
      "wrapped_vector_store", "feme.cpu.resource.store.typed.v4i32",
      FixedVectorType::get(Type::getInt32Ty(Ctx), 4));
  LoadFn Load = resolve<LoadFn>(LoadWrapper);
  StoreFn Store = resolve<StoreFn>(StoreWrapper);
  std::array<int32_t, 8> Before{91, 92, 93, 94, 11, 22, 33, 44};
  auto Storage = Before;
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage.data() + 4;
  Heap[0].SizeInBytes = 4 * sizeof(Storage[0]);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);
  Heap[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_UINT);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;
  std::array<int32_t, 4> Value{5, 6, 7, 8}, Zero{};
  for (auto Index : {uint64_t{1} << 60, UINT64_MAX, uint64_t{1}}) {
    Storage = Before;
    auto Result = Value;
    Load(Heap, 1, 0, Index, true, Result.data());
    EXPECT_EQ(Result, Zero);
    Store(Heap, 1, 0, Index, Value.data(), true);
    EXPECT_EQ(Storage, Before);
  }
}

TEST_F(RuntimeCPUTest, TypedBufferWrappedFloatAndPackedAccesses) {
  struct Access {
    const char *Suffix;
    ResourceFormat Format;
    Type *ValueTy;
    unsigned ElementSize;
    unsigned Components;
    uint32_t One;
    Function *LoadWrapper = nullptr;
    Function *StoreWrapper = nullptr;
  } Accesses[] = {
      {"f32", ResourceFormat::R32_FLOAT, Type::getFloatTy(Ctx), 4, 1,
       0x3f800000},
      {"v2f32", ResourceFormat::R32G32_FLOAT,
       FixedVectorType::get(Type::getFloatTy(Ctx), 2), 8, 2, 0x3f800000},
      {"v4f32", ResourceFormat::R32G32B32A32_FLOAT,
       FixedVectorType::get(Type::getFloatTy(Ctx), 4), 16, 4, 0x3f800000},
      {"v2i32", ResourceFormat::R32G32_UINT,
       FixedVectorType::get(Type::getInt32Ty(Ctx), 2), 8, 2, 1},
      {"i32", ResourceFormat::R8_UINT, Type::getInt32Ty(Ctx), 1, 1, 1},
      {"i32", ResourceFormat::R16_UINT, Type::getInt32Ty(Ctx), 2, 1, 1}};
  for (auto &Access : Accesses) {
    Access.LoadWrapper = addLoadWrapper(
        "wrapped_format_load",
        (Twine("feme.cpu.resource.load.typed.") + Access.Suffix).str());
    Access.StoreWrapper = addStoreWrapper(
        "wrapped_format_store",
        (Twine("feme.cpu.resource.store.typed.") + Access.Suffix).str(),
        Access.ValueTy);
  }
  for (const auto &Access : Accesses) {
    SCOPED_TRACE(Access.Suffix);
    SCOPED_TRACE(Access.ElementSize);
    LoadFn Load = resolve<LoadFn>(Access.LoadWrapper);
    StoreFn Store = resolve<StoreFn>(Access.StoreWrapper);
    std::array<uint32_t, 12> Before{};
    std::fill_n(Before.begin(), 4, 0x91929394);
    auto Storage = Before;
    FemeDescriptor Heap[1] = {};
    Heap[0].Data = Storage.data() + 4;
    Heap[0].SizeInBytes = 2 * Access.ElementSize;
    Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Typed);
    Heap[0].Format = static_cast<uint32_t>(Access.Format);
    Heap[0].Flags = FEME_DESCRIPTOR_UAV;
    std::array<uint32_t, 4> Value{Access.One, Access.One, Access.One,
                                  Access.One};
    for (uint64_t Index :
         {UINT64_MAX, UINT64_MAX / Access.ElementSize + 1, uint64_t{2}}) {
      if (!Index)
        continue;
      std::array<uint32_t, 4> Result{};
      std::fill_n(Result.begin(), Access.Components, 99);
      Load(Heap, 1, 0, Index, true, Result.data());
      EXPECT_EQ(Result, (std::array<uint32_t, 4>{}));
      Store(Heap, 1, 0, Index, Value.data(), true);
      EXPECT_EQ(Storage, Before);
    }
    Store(Heap, 1, 0, 1, Value.data(), true);
    std::array<uint32_t, 4> Result{};
    Load(Heap, 1, 0, 1, true, Result.data());
    for (unsigned I = 0; I < Access.Components; ++I)
      EXPECT_EQ(Result[I], Access.One);
    EXPECT_TRUE(
        std::equal(Storage.begin(), Storage.begin() + 4, Before.begin()));
  }
}

TEST_F(RuntimeCPUTest, RawLoadStoreRoundTrip) {
  int32_t Storage = 0;
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = &Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Raw);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  Function *StoreWrapper =
      addStoreWrapper("test_raw_store", "feme.cpu.resource.store.raw.i32",
                      Type::getInt32Ty(Ctx));
  Function *LoadWrapper =
      addLoadWrapper("test_raw_load", "feme.cpu.resource.load.raw.i32");
  StoreFn Store = resolve<StoreFn>(StoreWrapper);
  LoadFn Load = resolve<LoadFn>(LoadWrapper);
  ASSERT_TRUE(Store);
  ASSERT_TRUE(Load);

  int32_t ToStore = 42;
  Store(Heap, 1, 0, 0, &ToStore, true);
  EXPECT_EQ(Storage, 42);

  int32_t Result = 0;
  Load(Heap, 1, 0, 0, true, &Result);
  EXPECT_EQ(Result, 42);
}

// Regression test for roadmap L440(c): a local `ByteAddressBuffer`/
// `RWByteAddressBuffer` variable assigned from a global resource (e.g.
// `ByteAddressBuffer Local = gInput;`) makes `ResourceLoweringPass`'s
// `lowerRawLoad`/`lowerRawStore` fall back to a byte-granularity
// decomposition of the access rather than recognizing it as a single
// `i32` -- so until this milestone the CPU runtime never defined the
// scalar `.i8` helpers, and any such local-resource load/store hit a late
// JIT "Symbols not found" failure. Verify the new `.i8` helpers round-trip
// a single byte correctly, mirroring `RawLoadStoreRoundTrip` (`.i32`)
// above.
TEST_F(RuntimeCPUTest, RawLoadStoreRoundTripI8) {
  int8_t Storage = 0;
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = &Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Raw);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  Function *StoreWrapper =
      addStoreWrapper("test_raw_store_i8", "feme.cpu.resource.store.raw.i8",
                      Type::getInt8Ty(Ctx));
  Function *LoadWrapper =
      addLoadWrapper("test_raw_load_i8", "feme.cpu.resource.load.raw.i8");
  StoreFn Store = resolve<StoreFn>(StoreWrapper);
  LoadFn Load = resolve<LoadFn>(LoadWrapper);
  ASSERT_TRUE(Store);
  ASSERT_TRUE(Load);

  int8_t ToStore = -42;
  Store(Heap, 1, 0, 0, &ToStore, true);
  EXPECT_EQ(Storage, ToStore);

  int8_t Result = 0;
  Load(Heap, 1, 0, 0, true, &Result);
  EXPECT_EQ(Result, ToStore);
}

// Regression test for roadmap H137: an HLSL `int64_t`/`uint64_t` raw or
// structured-buffer element (e.g. `WaveOps/WaveActiveAllEqual.int64.test`'s
// own `StructuredBuffer<int64_t>` input) mangles to
// `feme.cpu.resource.load.raw.i64`/`.store.raw.i64` (`mangleResourceCallName`
// already handled the mangling generically for any integer bit width), but
// until this milestone the CPU runtime never defined the `i64`-element
// helpers -- so any such load/store hit a late JIT "Symbols not found"
// failure. Verify the new scalar `.i64` helpers round-trip a full 64-bit
// value (not truncated to 32 bits).
TEST_F(RuntimeCPUTest, RawLoadStoreRoundTripI64) {
  int64_t Storage = 0;
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = &Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Raw);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  Function *StoreWrapper =
      addStoreWrapper("test_raw_store_i64", "feme.cpu.resource.store.raw.i64",
                      Type::getInt64Ty(Ctx));
  Function *LoadWrapper =
      addLoadWrapper("test_raw_load_i64", "feme.cpu.resource.load.raw.i64");
  StoreFn Store = resolve<StoreFn>(StoreWrapper);
  LoadFn Load = resolve<LoadFn>(LoadWrapper);
  ASSERT_TRUE(Store);
  ASSERT_TRUE(Load);

  // A value whose high 32 bits are non-zero and differ from its low 32
  // bits, so a latent truncate-to-`i32` bug would be caught.
  int64_t ToStore = 0x1122334455667788LL;
  Store(Heap, 1, 0, 0, &ToStore, true);
  EXPECT_EQ(Storage, ToStore);

  int64_t Result = 0;
  Load(Heap, 1, 0, 0, true, &Result);
  EXPECT_EQ(Result, ToStore);
}

// The `.v2i64` sibling of `RawLoadStoreRoundTripI64` above -- same H127
// gap, for an HLSL `int64_t2`-typed raw/structured-buffer element.
// `.v3i64`/`.v4i64` are not exercised here: see the `FemeRTv2i64` comment
// in FeMeRuntimeCPU.c for why they are not yet defined.
TEST_F(RuntimeCPUTest, RawLoadStoreRoundTripV2I64) {
  int64_t Storage[2] = {0, 0};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Raw);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  Function *StoreWrapper = addStoreWrapper(
      "test_raw_store_v2i64", "feme.cpu.resource.store.raw.v2i64",
      FixedVectorType::get(Type::getInt64Ty(Ctx), 2));
  Function *LoadWrapper =
      addLoadWrapper("test_raw_load_v2i64", "feme.cpu.resource.load.raw.v2i64");
  StoreFn Store = resolve<StoreFn>(StoreWrapper);
  LoadFn Load = resolve<LoadFn>(LoadWrapper);
  ASSERT_TRUE(Store);
  ASSERT_TRUE(Load);

  int64_t ToStore[2] = {0x1122334455667788LL, -2};
  Store(Heap, 1, 0, 0, ToStore, true);
  for (int I = 0; I < 2; ++I)
    EXPECT_EQ(Storage[I], ToStore[I]);

  int64_t Result[2] = {};
  Load(Heap, 1, 0, 0, true, Result);
  for (int I = 0; I < 2; ++I)
    EXPECT_EQ(Result[I], ToStore[I]);
}

TEST_F(RuntimeCPUTest, StructuredBufferKindIsAccepted) {
  // The raw-family calls accept both `Kind::Raw` (ByteAddressBuffer) and
  // `Kind::Structured` (StructuredBuffer) -- see "Descriptor heaps".
  float Storage = 3.5f;
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = &Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Structured);

  LoadFn Load =
      getLoadWrapper("test_structured_load", "feme.cpu.resource.load.raw.f32");
  ASSERT_TRUE(Load);
  float Result = 0.0f;
  Load(Heap, 1, 0, 0, true, &Result);
  EXPECT_FLOAT_EQ(Result, 3.5f);
}

// Regression tests for roadmap H3a: ResourceCalls.cpp's mangleResourceCallName
// generically supports vector-typed raw/structured buffer element loads (e.g.
// a whole-`vec4` load out of a UBO/SSBO, as `out_color = color[idx]` lowers
// to), but until this milestone the CPU runtime only defined the scalar
// `feme.cpu.resource.load.raw.i32`/`.f32` helpers -- so any shader lowering
// to a vector raw load hit a late JIT "Symbols not found" failure. Verify the
// new `feme.cpu.resource.load.raw.v4f32`/`.store.raw.v4f32` helpers round-trip
// a whole `<4 x float>` correctly.
TEST_F(RuntimeCPUTest, RawLoadV4F32IdentityFormat) {
  float Storage[4] = {1.0f, -2.0f, 3.5f, -4.5f};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Raw);

  LoadFn Load = getLoadWrapper("test_raw_load_v4f32",
                               "feme.cpu.resource.load.raw.v4f32");
  ASSERT_TRUE(Load);
  float Result[4] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_FLOAT_EQ(Result[0], 1.0f);
  EXPECT_FLOAT_EQ(Result[1], -2.0f);
  EXPECT_FLOAT_EQ(Result[2], 3.5f);
  EXPECT_FLOAT_EQ(Result[3], -4.5f);
}

TEST_F(RuntimeCPUTest, RawLoadV4F32InactiveMaskReadsZero) {
  float Storage[4] = {9.0f, 9.0f, 9.0f, 9.0f};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Raw);

  LoadFn Load = getLoadWrapper("test_raw_load_v4f32_inactive_mask",
                               "feme.cpu.resource.load.raw.v4f32");
  ASSERT_TRUE(Load);
  float Result[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  Load(Heap, 1, 0, 0, /*mask=*/false, Result);
  EXPECT_FLOAT_EQ(Result[0], 0.0f);
}

TEST_F(RuntimeCPUTest, RawStoreV4F32RoundTrips) {
  float Storage[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Raw);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  StoreFn Store = getStoreWrapper(
      "test_raw_store_v4f32", "feme.cpu.resource.store.raw.v4f32",
      FixedVectorType::get(Type::getFloatTy(Ctx), 4));
  ASSERT_TRUE(Store);
  float ToStore[4] = {2.0f, 4.0f, 6.0f, 8.0f};
  Store(Heap, 1, 0, 0, ToStore, true);
  EXPECT_FLOAT_EQ(Storage[0], 2.0f);
  EXPECT_FLOAT_EQ(Storage[1], 4.0f);
  EXPECT_FLOAT_EQ(Storage[2], 6.0f);
  EXPECT_FLOAT_EQ(Storage[3], 8.0f);
}

TEST_F(RuntimeCPUTest, RawStoreV4F32DroppedWithoutUavFlag) {
  float Storage[4] = {3.0f, 3.0f, 3.0f, 3.0f};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Raw);

  StoreFn Store = getStoreWrapper(
      "test_raw_store_v4f32_no_uav", "feme.cpu.resource.store.raw.v4f32",
      FixedVectorType::get(Type::getFloatTy(Ctx), 4));
  ASSERT_TRUE(Store);
  float ToStore[4] = {9.0f, 9.0f, 9.0f, 9.0f};
  Store(Heap, 1, 0, 0, ToStore, true);
  EXPECT_FLOAT_EQ(Storage[0], 3.0f);
}

TEST_F(RuntimeCPUTest, RawLoadV4F32StructuredKindIsAccepted) {
  float Storage[4] = {1.0f, 2.0f, 3.0f, 4.0f};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Structured);

  LoadFn Load = getLoadWrapper("test_raw_load_v4f32_structured",
                               "feme.cpu.resource.load.raw.v4f32");
  ASSERT_TRUE(Load);
  float Result[4] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_FLOAT_EQ(Result[0], 1.0f);
  EXPECT_FLOAT_EQ(Result[3], 4.0f);
}

// Regression tests for roadmap H6g-b-a-i-a-i-c: a GLSL `vec2`/`vec3`/
// `ivec2`/`ivec3` mesh-shader input/output (e.g. a whole-`vec2` load out of
// a `uniform Foo { vec2 v[N]; }` block) needs a raw-buffer-load/store
// overload narrower than `V4F32`'s whole `<4 x float>`, or an integer one
// at all -- until this milestone the runtime only defined the scalar and
// full-`<4 x float>`-width overloads, so any shader lowering to one of
// these calls hit a late JIT "Symbols not found" failure at
// `vkCreateGraphicsPipelines` time. Verify each new
// `feme.cpu.resource.{load,store}.raw.{v2f32,v3f32,v2i32,v3i32,v4i32}`
// helper round-trips its value correctly.
TEST_F(RuntimeCPUTest, RawLoadStoreRoundTripV2F32) {
  float Storage[2] = {0.0f, 0.0f};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Raw);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  Function *StoreWrapper = addStoreWrapper(
      "test_raw_store_v2f32", "feme.cpu.resource.store.raw.v2f32",
      FixedVectorType::get(Type::getFloatTy(Ctx), 2));
  Function *LoadWrapper = addLoadWrapper("test_raw_load_v2f32",
                                        "feme.cpu.resource.load.raw.v2f32");
  StoreFn Store = resolve<StoreFn>(StoreWrapper);
  LoadFn Load = resolve<LoadFn>(LoadWrapper);
  ASSERT_TRUE(Store);
  ASSERT_TRUE(Load);

  float ToStore[2] = {1.5f, -2.5f};
  Store(Heap, 1, 0, 0, ToStore, true);
  EXPECT_FLOAT_EQ(Storage[0], 1.5f);
  EXPECT_FLOAT_EQ(Storage[1], -2.5f);

  float Result[2] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_FLOAT_EQ(Result[0], 1.5f);
  EXPECT_FLOAT_EQ(Result[1], -2.5f);
}

TEST_F(RuntimeCPUTest, RawLoadStoreRoundTripV3F32) {
  float Storage[3] = {0.0f, 0.0f, 0.0f};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Raw);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  Function *StoreWrapper = addStoreWrapper(
      "test_raw_store_v3f32", "feme.cpu.resource.store.raw.v3f32",
      FixedVectorType::get(Type::getFloatTy(Ctx), 3));
  Function *LoadWrapper = addLoadWrapper("test_raw_load_v3f32",
                                        "feme.cpu.resource.load.raw.v3f32");
  StoreFn Store = resolve<StoreFn>(StoreWrapper);
  LoadFn Load = resolve<LoadFn>(LoadWrapper);
  ASSERT_TRUE(Store);
  ASSERT_TRUE(Load);

  float ToStore[3] = {11.0f, 22.0f, 33.0f};
  Store(Heap, 1, 0, 0, ToStore, true);
  EXPECT_FLOAT_EQ(Storage[0], 11.0f);
  EXPECT_FLOAT_EQ(Storage[1], 22.0f);
  EXPECT_FLOAT_EQ(Storage[2], 33.0f);

  float Result[3] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_FLOAT_EQ(Result[0], 11.0f);
  EXPECT_FLOAT_EQ(Result[1], 22.0f);
  EXPECT_FLOAT_EQ(Result[2], 33.0f);
}

TEST_F(RuntimeCPUTest, RawLoadStoreRoundTripV2I32) {
  int32_t Storage[2] = {0, 0};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Raw);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  Function *StoreWrapper = addStoreWrapper(
      "test_raw_store_v2i32", "feme.cpu.resource.store.raw.v2i32",
      FixedVectorType::get(Type::getInt32Ty(Ctx), 2));
  Function *LoadWrapper = addLoadWrapper("test_raw_load_v2i32",
                                        "feme.cpu.resource.load.raw.v2i32");
  StoreFn Store = resolve<StoreFn>(StoreWrapper);
  LoadFn Load = resolve<LoadFn>(LoadWrapper);
  ASSERT_TRUE(Store);
  ASSERT_TRUE(Load);

  int32_t ToStore[2] = {7, -13};
  Store(Heap, 1, 0, 0, ToStore, true);
  EXPECT_EQ(Storage[0], 7);
  EXPECT_EQ(Storage[1], -13);

  int32_t Result[2] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_EQ(Result[0], 7);
  EXPECT_EQ(Result[1], -13);
}

TEST_F(RuntimeCPUTest, RawLoadStoreRoundTripV3I32) {
  int32_t Storage[3] = {0, 0, 0};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Raw);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  Function *StoreWrapper = addStoreWrapper(
      "test_raw_store_v3i32", "feme.cpu.resource.store.raw.v3i32",
      FixedVectorType::get(Type::getInt32Ty(Ctx), 3));
  Function *LoadWrapper = addLoadWrapper("test_raw_load_v3i32",
                                        "feme.cpu.resource.load.raw.v3i32");
  StoreFn Store = resolve<StoreFn>(StoreWrapper);
  LoadFn Load = resolve<LoadFn>(LoadWrapper);
  ASSERT_TRUE(Store);
  ASSERT_TRUE(Load);

  int32_t ToStore[3] = {1, -2, 3};
  Store(Heap, 1, 0, 0, ToStore, true);
  EXPECT_EQ(Storage[0], 1);
  EXPECT_EQ(Storage[1], -2);
  EXPECT_EQ(Storage[2], 3);

  int32_t Result[3] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_EQ(Result[0], 1);
  EXPECT_EQ(Result[1], -2);
  EXPECT_EQ(Result[2], 3);
}

TEST_F(RuntimeCPUTest, RawLoadStoreRoundTripV4I32) {
  int32_t Storage[4] = {0, 0, 0, 0};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Raw);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  Function *StoreWrapper = addStoreWrapper(
      "test_raw_store_v4i32", "feme.cpu.resource.store.raw.v4i32",
      FixedVectorType::get(Type::getInt32Ty(Ctx), 4));
  Function *LoadWrapper = addLoadWrapper("test_raw_load_v4i32",
                                        "feme.cpu.resource.load.raw.v4i32");
  StoreFn Store = resolve<StoreFn>(StoreWrapper);
  LoadFn Load = resolve<LoadFn>(LoadWrapper);
  ASSERT_TRUE(Store);
  ASSERT_TRUE(Load);

  int32_t ToStore[4] = {4, -3, 2, -1};
  Store(Heap, 1, 0, 0, ToStore, true);
  EXPECT_EQ(Storage[0], 4);
  EXPECT_EQ(Storage[3], -1);

  int32_t Result[4] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_EQ(Result[0], 4);
  EXPECT_EQ(Result[3], -1);
}

// Regression tests for roadmap H124c: `WaveOps/*.fp16.test`/`*.int16.test`
// hit a late JIT "Symbols not found" failure for `feme.cpu.resource.
// {load,store}.raw.{f16,v2f16,v3f16,v4f16,i16,v2i16,v3i16,v4i16}` --
// `mangleResourceCallName` (ResourceCalls.cpp) already mangled a `half`-
// or 16-bit-integer-element raw/structured-buffer load or store call
// generically, but the runtime only defined the matching 32-bit-element
// overloads. Verify each new width round-trips its value correctly. Half-
// precision values are exercised as raw IEEE 754 binary16 bit patterns
// (`0x3C00` == 1.0f, `0xC000` == -2.0f, ...), matching how `ExecutorTest.cpp`
// already tests `R16G16B16A16_FLOAT` elsewhere in this codebase, since the
// host test binary need not itself use `_Float16` arithmetic to exercise a
// bare `memcpy`-based load/store.
TEST_F(RuntimeCPUTest, RawLoadStoreRoundTripF16) {
  uint16_t Storage = 0;
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = &Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Raw);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  Function *StoreWrapper = addStoreWrapper(
      "test_raw_store_f16", "feme.cpu.resource.store.raw.f16",
      Type::getHalfTy(Ctx));
  Function *LoadWrapper =
      addLoadWrapper("test_raw_load_f16", "feme.cpu.resource.load.raw.f16");
  StoreFn Store = resolve<StoreFn>(StoreWrapper);
  LoadFn Load = resolve<LoadFn>(LoadWrapper);
  ASSERT_TRUE(Store);
  ASSERT_TRUE(Load);

  uint16_t ToStore = 0x3C00; // 1.0f.
  Store(Heap, 1, 0, 0, &ToStore, true);
  EXPECT_EQ(Storage, 0x3C00);

  uint16_t Result = 0;
  Load(Heap, 1, 0, 0, true, &Result);
  EXPECT_EQ(Result, 0x3C00);
}

TEST_F(RuntimeCPUTest, RawLoadStoreRoundTripV2F16) {
  uint16_t Storage[2] = {0, 0};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Raw);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  Function *StoreWrapper = addStoreWrapper(
      "test_raw_store_v2f16", "feme.cpu.resource.store.raw.v2f16",
      FixedVectorType::get(Type::getHalfTy(Ctx), 2));
  Function *LoadWrapper = addLoadWrapper("test_raw_load_v2f16",
                                        "feme.cpu.resource.load.raw.v2f16");
  StoreFn Store = resolve<StoreFn>(StoreWrapper);
  LoadFn Load = resolve<LoadFn>(LoadWrapper);
  ASSERT_TRUE(Store);
  ASSERT_TRUE(Load);

  uint16_t ToStore[2] = {0x3C00, 0xC000}; // 1.0f, -2.0f.
  Store(Heap, 1, 0, 0, ToStore, true);
  EXPECT_EQ(Storage[0], 0x3C00);
  EXPECT_EQ(Storage[1], 0xC000);

  uint16_t Result[2] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_EQ(Result[0], 0x3C00);
  EXPECT_EQ(Result[1], 0xC000);
}

TEST_F(RuntimeCPUTest, RawLoadStoreRoundTripV3F16) {
  uint16_t Storage[3] = {0, 0, 0};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Raw);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  Function *StoreWrapper = addStoreWrapper(
      "test_raw_store_v3f16", "feme.cpu.resource.store.raw.v3f16",
      FixedVectorType::get(Type::getHalfTy(Ctx), 3));
  Function *LoadWrapper = addLoadWrapper("test_raw_load_v3f16",
                                        "feme.cpu.resource.load.raw.v3f16");
  StoreFn Store = resolve<StoreFn>(StoreWrapper);
  LoadFn Load = resolve<LoadFn>(LoadWrapper);
  ASSERT_TRUE(Store);
  ASSERT_TRUE(Load);

  uint16_t ToStore[3] = {0x3C00, 0xC000, 0x4000}; // 1.0f, -2.0f, 2.0f.
  Store(Heap, 1, 0, 0, ToStore, true);
  EXPECT_EQ(Storage[0], 0x3C00);
  EXPECT_EQ(Storage[1], 0xC000);
  EXPECT_EQ(Storage[2], 0x4000);

  uint16_t Result[3] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_EQ(Result[0], 0x3C00);
  EXPECT_EQ(Result[1], 0xC000);
  EXPECT_EQ(Result[2], 0x4000);
}

TEST_F(RuntimeCPUTest, RawLoadStoreRoundTripV4F16) {
  uint16_t Storage[4] = {0, 0, 0, 0};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Raw);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  Function *StoreWrapper = addStoreWrapper(
      "test_raw_store_v4f16", "feme.cpu.resource.store.raw.v4f16",
      FixedVectorType::get(Type::getHalfTy(Ctx), 4));
  Function *LoadWrapper = addLoadWrapper("test_raw_load_v4f16",
                                        "feme.cpu.resource.load.raw.v4f16");
  StoreFn Store = resolve<StoreFn>(StoreWrapper);
  LoadFn Load = resolve<LoadFn>(LoadWrapper);
  ASSERT_TRUE(Store);
  ASSERT_TRUE(Load);

  uint16_t ToStore[4] = {0x3C00, 0xC000, 0x4000, 0x0000};
  Store(Heap, 1, 0, 0, ToStore, true);
  EXPECT_EQ(Storage[0], 0x3C00);
  EXPECT_EQ(Storage[3], 0x0000);

  uint16_t Result[4] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_EQ(Result[0], 0x3C00);
  EXPECT_EQ(Result[3], 0x0000);
}

TEST_F(RuntimeCPUTest, RawLoadStoreRoundTripI16) {
  int16_t Storage = 0;
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = &Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Raw);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  Function *StoreWrapper = addStoreWrapper(
      "test_raw_store_i16", "feme.cpu.resource.store.raw.i16",
      Type::getInt16Ty(Ctx));
  Function *LoadWrapper =
      addLoadWrapper("test_raw_load_i16", "feme.cpu.resource.load.raw.i16");
  StoreFn Store = resolve<StoreFn>(StoreWrapper);
  LoadFn Load = resolve<LoadFn>(LoadWrapper);
  ASSERT_TRUE(Store);
  ASSERT_TRUE(Load);

  int16_t ToStore = -1234;
  Store(Heap, 1, 0, 0, &ToStore, true);
  EXPECT_EQ(Storage, -1234);

  int16_t Result = 0;
  Load(Heap, 1, 0, 0, true, &Result);
  EXPECT_EQ(Result, -1234);
}

TEST_F(RuntimeCPUTest, RawLoadStoreRoundTripV2I16) {
  int16_t Storage[2] = {0, 0};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Raw);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  Function *StoreWrapper = addStoreWrapper(
      "test_raw_store_v2i16", "feme.cpu.resource.store.raw.v2i16",
      FixedVectorType::get(Type::getInt16Ty(Ctx), 2));
  Function *LoadWrapper = addLoadWrapper("test_raw_load_v2i16",
                                        "feme.cpu.resource.load.raw.v2i16");
  StoreFn Store = resolve<StoreFn>(StoreWrapper);
  LoadFn Load = resolve<LoadFn>(LoadWrapper);
  ASSERT_TRUE(Store);
  ASSERT_TRUE(Load);

  int16_t ToStore[2] = {15, -25};
  Store(Heap, 1, 0, 0, ToStore, true);
  EXPECT_EQ(Storage[0], 15);
  EXPECT_EQ(Storage[1], -25);

  int16_t Result[2] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_EQ(Result[0], 15);
  EXPECT_EQ(Result[1], -25);
}

TEST_F(RuntimeCPUTest, RawLoadStoreRoundTripV3I16) {
  int16_t Storage[3] = {0, 0, 0};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Raw);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  Function *StoreWrapper = addStoreWrapper(
      "test_raw_store_v3i16", "feme.cpu.resource.store.raw.v3i16",
      FixedVectorType::get(Type::getInt16Ty(Ctx), 3));
  Function *LoadWrapper = addLoadWrapper("test_raw_load_v3i16",
                                        "feme.cpu.resource.load.raw.v3i16");
  StoreFn Store = resolve<StoreFn>(StoreWrapper);
  LoadFn Load = resolve<LoadFn>(LoadWrapper);
  ASSERT_TRUE(Store);
  ASSERT_TRUE(Load);

  int16_t ToStore[3] = {11, -22, 33};
  Store(Heap, 1, 0, 0, ToStore, true);
  EXPECT_EQ(Storage[0], 11);
  EXPECT_EQ(Storage[1], -22);
  EXPECT_EQ(Storage[2], 33);

  int16_t Result[3] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_EQ(Result[0], 11);
  EXPECT_EQ(Result[1], -22);
  EXPECT_EQ(Result[2], 33);
}

TEST_F(RuntimeCPUTest, RawLoadStoreRoundTripV4I16) {
  int16_t Storage[4] = {0, 0, 0, 0};
  FemeDescriptor Heap[1] = {};
  Heap[0].Data = Storage;
  Heap[0].SizeInBytes = sizeof(Storage);
  Heap[0].Kind = static_cast<uint32_t>(ResourceKind::Raw);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;

  Function *StoreWrapper = addStoreWrapper(
      "test_raw_store_v4i16", "feme.cpu.resource.store.raw.v4i16",
      FixedVectorType::get(Type::getInt16Ty(Ctx), 4));
  Function *LoadWrapper = addLoadWrapper("test_raw_load_v4i16",
                                        "feme.cpu.resource.load.raw.v4i16");
  StoreFn Store = resolve<StoreFn>(StoreWrapper);
  LoadFn Load = resolve<LoadFn>(LoadWrapper);
  ASSERT_TRUE(Store);
  ASSERT_TRUE(Load);

  int16_t ToStore[4] = {4, -3, 2, -1};
  Store(Heap, 1, 0, 0, ToStore, true);
  EXPECT_EQ(Storage[0], 4);
  EXPECT_EQ(Storage[3], -1);

  int16_t Result[4] = {};
  Load(Heap, 1, 0, 0, true, Result);
  EXPECT_EQ(Result[0], 4);
  EXPECT_EQ(Result[3], -1);
}

// Inactive-mask/no-UAV/out-of-bounds behaviour is already covered by the
// `TypedLoad*`/`RawLoad(Store)?V4F32*` tests above -- `femeRTLoadDescriptor`
// and `femeRTCheckAccess` are shared by every `Raw`/`Structured` overload
// regardless of element width, so those checks aren't re-tested per width;
// this row only needs to confirm each new width's own descriptor-offset
// size (`sizeof(FemeRTv2f32)`/etc.) and its call name are wired up
// correctly, which the round-trip tests above already do.

// `feme.cpu.rt.coopmat.copy`: the whole-matrix load/store SIMDize emits.
class CoopMatCopyTest : public RuntimeCPUJITTest {
protected:
  using CopyFn = void (*)(void *, uint64_t, int64_t, uint64_t, uint64_t,
                          uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                          uint32_t);
  static constexpr uint64_t NoBound = ~uint64_t{0};
  CopyFn get() {
    Function *F = getRuntimeFunction(*M, "feme.cpu.rt.coopmat.copy");
    EXPECT_TRUE(F);
    return F ? resolve<CopyFn>(F) : nullptr;
  }
};

TEST_F(CoopMatCopyTest, RowMajorLoadHonorsStride) {
  CopyFn Copy = get();
  ASSERT_TRUE(Copy);
  // A 2x3 matrix of uint16_t with a 4-element (8-byte) row stride.
  uint16_t Mem[8] = {1, 2, 3, 99, 4, 5, 6, 99};
  uint16_t Packed[6] = {};
  Copy(Packed, reinterpret_cast<uintptr_t>(Mem), 8, 0, NoBound, 2, 3, 0, 2, 0,
       1);
  const uint16_t Expected[6] = {1, 2, 3, 4, 5, 6};
  for (unsigned I = 0; I != 6; ++I)
    EXPECT_EQ(Packed[I], Expected[I]) << I;
}

TEST_F(CoopMatCopyTest, ColumnMajorStoreHonorsStride) {
  CopyFn Copy = get();
  ASSERT_TRUE(Copy);
  // Row-major 2x3 floats stored column-major, 3 floats (12 bytes) per column:
  // element (r, c) lands at c * 3 + r; the third slot of each column is
  // untouched.
  float Packed[6] = {1, 2, 3, 4, 5, 6};
  float Mem[9];
  std::fill(std::begin(Mem), std::end(Mem), -1.0f);
  Copy(Packed, reinterpret_cast<uintptr_t>(Mem), 12, 0, NoBound, 2, 3, 1, 4, 1,
       1);
  const float Expected[9] = {1, 4, -1, 2, 5, -1, 3, 6, -1};
  for (unsigned I = 0; I != 9; ++I)
    EXPECT_EQ(Mem[I], Expected[I]) << I;
}

TEST_F(CoopMatCopyTest, InactiveCopiesNothing) {
  CopyFn Copy = get();
  ASSERT_TRUE(Copy);
  uint8_t Packed[4] = {1, 2, 3, 4};
  uint8_t Mem[4] = {};
  Copy(Packed, reinterpret_cast<uintptr_t>(Mem), 2, 0, NoBound, 2, 2, 0, 1, 1,
       0);
  for (uint8_t V : Mem)
    EXPECT_EQ(V, 0);
}

TEST_F(CoopMatCopyTest, OutOfBoundsElementsLoadZeroAndAreNotStored) {
  CopyFn Copy = get();
  ASSERT_TRUE(Copy);
  // A 2x2 byte matrix with a 4-byte stride whose bound covers only Mem[1..4]:
  // (0, 0) at Mem[0] and (1, 1) at Mem[5] are outside it.
  uint8_t Mem[8] = {10, 11, 12, 13, 14, 15, 16, 17};
  uintptr_t Addr = reinterpret_cast<uintptr_t>(Mem);
  uint8_t Packed[4] = {};
  Copy(Packed, Addr, 4, Addr + 1, 4, 2, 2, 0, 1, 0, 1);
  const uint8_t Loaded[4] = {0, 11, 14, 0};
  for (unsigned I = 0; I != 4; ++I)
    EXPECT_EQ(Packed[I], Loaded[I]) << I;
  const uint8_t Stored[4] = {1, 2, 3, 4};
  std::copy(std::begin(Stored), std::end(Stored), Packed);
  Copy(Packed, Addr, 4, Addr + 1, 4, 2, 2, 0, 1, 1, 1);
  const uint8_t After[8] = {10, 2, 12, 13, 3, 15, 16, 17};
  for (unsigned I = 0; I != 8; ++I)
    EXPECT_EQ(Mem[I], After[I]) << I;
}

// `feme.cpu.rt.coopmat.muladd` (see "Cooperative matrices" in
// feme/docs/FeMeVulkanDesign.md): `TypeCodes` packs A | B << 4 | C << 8 |
// D << 12 using its own component-type codes, `Flags` is SPIR-V's
// Cooperative Matrix Operands mask.
class CoopMatMulAddTest : public RuntimeCPUJITTest {
protected:
  using MulAddFn = void (*)(void *, const void *, const void *, const void *,
                            uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
  enum : uint32_t {
    F16 = 0,
    F32 = 1,
    BF16 = 3,
    E4M3 = 4,
    E5M2 = 5,
    I8 = 6,
    I16 = 7,
    I32 = 8,
  };
  static uint32_t codes(uint32_t A, uint32_t B, uint32_t C, uint32_t D) {
    return A | B << 4 | C << 8 | D << 12;
  }
  MulAddFn get() {
    Function *F = getRuntimeFunction(*M, "feme.cpu.rt.coopmat.muladd");
    EXPECT_TRUE(F);
    return F ? resolve<MulAddFn>(F) : nullptr;
  }
};

TEST_F(CoopMatMulAddTest, F32RowMajorProduct) {
  MulAddFn MulAdd = get();
  ASSERT_TRUE(MulAdd);
  // A is 2x3, B is 3x2: D = A * B + C.
  float A[6] = {1, 2, 3, 4, 5, 6};
  float B[6] = {7, 8, 9, 10, 11, 12};
  float C[4] = {0.5f, -1, 2, 100};
  float D[4] = {};
  MulAdd(D, A, B, C, 2, 2, 3, codes(F32, F32, F32, F32), 0);
  EXPECT_EQ(D[0], 58.5f);
  EXPECT_EQ(D[1], 63.0f);
  EXPECT_EQ(D[2], 141.0f);
  EXPECT_EQ(D[3], 254.0f);
}

TEST_F(CoopMatMulAddTest, F32SumsProductsBeforeAddingC) {
  MulAddFn MulAdd = get();
  ASSERT_TRUE(MulAdd);
  // Adding C last gives 0, since 2^24 + 1 rounds to 2^24 in float (like the
  // CTS's own reference); adding it first would give 1.
  float A[2] = {16777216.0f, 1.0f};
  float B[2] = {1.0f, 1.0f};
  float C[1] = {-16777216.0f};
  float D[1] = {};
  MulAdd(D, A, B, C, 1, 1, 2, codes(F32, F32, F32, F32), 0);
  EXPECT_EQ(D[0], 0.0f);
}

TEST_F(CoopMatMulAddTest, F16RoundsResultToNearestEven) {
  MulAddFn MulAdd = get();
  ASSERT_TRUE(MulAdd);
  // 1 + 2^-11 is exactly halfway between half 1.0 and its successor, so it
  // rounds to even (1.0, 0x3C00); 1 + 3 * 2^-11 rounds up to 0x3C02.
  uint16_t A[1] = {0x3C00}, B[1] = {0x3C00};
  float C[1] = {0x1p-11f};
  uint16_t D[1] = {};
  MulAdd(D, A, B, C, 1, 1, 1, codes(F16, F16, F32, F16), 0);
  EXPECT_EQ(D[0], 0x3C00);
  C[0] = 3 * 0x1p-11f;
  MulAdd(D, A, B, C, 1, 1, 1, codes(F16, F16, F32, F16), 0);
  EXPECT_EQ(D[0], 0x3C02);
}

TEST_F(CoopMatMulAddTest, BFloat16AndFloat8Inputs) {
  MulAddFn MulAdd = get();
  ASSERT_TRUE(MulAdd);
  // bf16 1.5 (0x3FC0) * 2.0 (0x4000) summed over K = 2, + 0.25 = 6.25.
  uint16_t ABF[2] = {0x3FC0, 0x3FC0}, BBF[2] = {0x4000, 0x4000};
  float C[1] = {0.25f};
  float D[1] = {};
  MulAdd(D, ABF, BBF, C, 1, 1, 2, codes(BF16, BF16, F32, F32), 0);
  EXPECT_EQ(D[0], 6.25f);
  // E4M3 1.5 is 0x3C, 2.0 is 0x40; the smallest subnormal 2^-9 is 0x01.
  uint8_t A43[2] = {0x3C, 0x01}, B43[2] = {0x40, 0x40};
  MulAdd(D, A43, B43, C, 1, 1, 2, codes(E4M3, E4M3, F32, F32), 0);
  EXPECT_EQ(D[0], 3.25f + 0x1p-8f);
  // E5M2 1.5 is 0x3E, 2.0 is 0x40, -inf is 0xFC.
  uint8_t A52[2] = {0x3E, 0x3E}, B52[2] = {0x40, 0x40};
  MulAdd(D, A52, B52, C, 1, 1, 2, codes(E5M2, E5M2, F32, F32), 0);
  EXPECT_EQ(D[0], 6.25f);
  A52[1] = 0xFC;
  MulAdd(D, A52, B52, C, 1, 1, 2, codes(E5M2, E5M2, F32, F32), 0);
  EXPECT_EQ(D[0], -std::numeric_limits<float>::infinity());
}

TEST_F(CoopMatMulAddTest, BFloat16AndFloat8Results) {
  MulAddFn MulAdd = get();
  ASSERT_TRUE(MulAdd);
  float A[1] = {1.0f}, B[1] = {1.0f}, C[1] = {};
  auto Run = [&](uint32_t DCode, float Value) {
    C[0] = Value;
    uint16_t D = 0;
    MulAdd(&D, A, B, C, 1, 1, 1, codes(F32, F32, F32, DCode), 0);
    return D;
  };
  // bf16's ulp at 2.0 is 2^-6: 2 + 2^-7 is halfway and rounds to even
  // (0x4000), 2 + 3 * 2^-7 is halfway the other way (up to 0x4002).
  EXPECT_EQ(Run(BF16, 1.0f + 0x1p-7f), 0x4000);
  EXPECT_EQ(Run(BF16, 1.0f + 3 * 0x1p-7f), 0x4002);
  // E4M3's ulp at 2.0 is 0.25: 2.125 rounds to even 2.0 (0x40), 2.375 up
  // to 2.5 (0x42).
  EXPECT_EQ(Run(E4M3, 1.125f), 0x40);
  EXPECT_EQ(Run(E4M3, 1.375f), 0x42);
  // 448 is E4M3's largest finite value; anything rounding past it is NaN.
  EXPECT_EQ(Run(E4M3, 447.0f), 0x7E);
  EXPECT_EQ(Run(E4M3, 1000.0f), 0x7F);
  EXPECT_EQ(Run(E4M3, -1000.0f), 0xFF);
  // E5M2's largest finite value is 57344 (0x7B); past it is infinity.
  EXPECT_EQ(Run(E5M2, 57343.0f), 0x7B);
  EXPECT_EQ(Run(E5M2, 1.0e6f), 0x7C);
  // Subnormal results round to nearest even too: with A * B = 2^-10, the
  // sum 1.5 * 2^-9 is halfway between E4M3 subnormals 0x01 and 0x02.
  A[0] = 0x1p-10f;
  EXPECT_EQ(Run(E4M3, 0x1p-9f), 0x02);
}

TEST_F(CoopMatMulAddTest, IntegerSignednessAndWrapping) {
  MulAddFn MulAdd = get();
  ASSERT_TRUE(MulAdd);
  // u8 * u8 -> u32: 255 * 255 * 2 + 1.
  uint8_t A[2] = {255, 255}, B[2] = {255, 255};
  uint32_t C[1] = {1}, D[1] = {};
  MulAdd(D, A, B, C, 1, 1, 2, codes(I8, I8, I32, I32), 0);
  EXPECT_EQ(D[0], 130051u);
  // The same bytes as s8 * s8 (-1 * -1 * 2) + 1 = 3.
  MulAdd(D, A, B, C, 1, 1, 2, codes(I8, I8, I32, I32), 0xF);
  EXPECT_EQ(D[0], 3u);
  // Signed A (-1) times unsigned B (255), + signed C (-1).
  C[0] = UINT32_MAX;
  MulAdd(D, A, B, C, 1, 1, 2, codes(I8, I8, I32, I32), 0x1 | 0x4 | 0x8);
  EXPECT_EQ(static_cast<int32_t>(D[0]), -511);
  // Non-saturating 8-bit results wrap: 255 * 255 * 2 + 0 = 0x1FC02 -> 0x02.
  uint8_t C8[1] = {0}, D8[1] = {};
  MulAdd(D8, A, B, C8, 1, 1, 2, codes(I8, I8, I8, I8), 0);
  EXPECT_EQ(D8[0], 0x02);
}

TEST_F(CoopMatMulAddTest, SaturatingAccumulation) {
  MulAddFn MulAdd = get();
  ASSERT_TRUE(MulAdd);
  constexpr uint32_t Sat = 0x10, AllSigned = 0xF;
  uint8_t A[1] = {1}, B[1] = {1};
  int32_t C[1] = {INT32_MAX}, D[1] = {};
  MulAdd(D, A, B, C, 1, 1, 1, codes(I8, I8, I32, I32), AllSigned | Sat);
  EXPECT_EQ(D[0], INT32_MAX);
  MulAdd(D, A, B, C, 1, 1, 1, codes(I8, I8, I32, I32), AllSigned);
  EXPECT_EQ(D[0], INT32_MIN);
  A[0] = 0xFF; // -1
  C[0] = INT32_MIN;
  MulAdd(D, A, B, C, 1, 1, 1, codes(I8, I8, I32, I32), AllSigned | Sat);
  EXPECT_EQ(D[0], INT32_MIN);
  // Unsigned: 255 + 1 saturates to UINT32_MAX's 8-bit analogue, 255.
  uint8_t A8[1] = {255}, B8[1] = {1}, C8[1] = {1}, D8[1] = {};
  MulAdd(D8, A8, B8, C8, 1, 1, 1, codes(I8, I8, I8, I8), Sat);
  EXPECT_EQ(D8[0], 255);
  MulAdd(D8, A8, B8, C8, 1, 1, 1, codes(I8, I8, I8, I8), 0);
  EXPECT_EQ(D8[0], 0);
  // Signed 8-bit: 127 + 1 saturates to 127, -128 - 1 to -128.
  int8_t SA[1] = {127}, SB[1] = {1}, SC[1] = {1}, SD[1] = {};
  MulAdd(SD, SA, SB, SC, 1, 1, 1, codes(I8, I8, I8, I8), AllSigned | Sat);
  EXPECT_EQ(SD[0], 127);
  SA[0] = -128;
  SC[0] = -1;
  MulAdd(SD, SA, SB, SC, 1, 1, 1, codes(I8, I8, I8, I8), AllSigned | Sat);
  EXPECT_EQ(SD[0], -128);
}

TEST_F(CoopMatMulAddTest, SixteenBitAndNarrowingIntegerCombinations) {
  MulAddFn MulAdd = get();
  ASSERT_TRUE(MulAdd);
  constexpr uint32_t Sat = 0x10, AllSigned = 0xF;
  // u16 * u16 -> u32: 65535 * 65535 + 1 = 0xFFFE0002.
  uint16_t A[1] = {65535}, B[1] = {65535};
  uint32_t C[1] = {1}, D[1] = {};
  MulAdd(D, A, B, C, 1, 1, 1, codes(I16, I16, I32, I32), 0);
  EXPECT_EQ(D[0], 0xFFFE0002u);
  // The same bits as s16 (-1 * -1) + -1 = 0 into s16.
  int16_t C16[1] = {-1}, D16[1] = {};
  MulAdd(D16, A, B, C16, 1, 1, 1, codes(I16, I16, I16, I16), AllSigned);
  EXPECT_EQ(D16[0], 0);
  // s16 300 * 300 + 0 = 90000 wraps to 24464 or saturates to 32767.
  int16_t SA[1] = {300}, SB[1] = {300};
  C16[0] = 0;
  MulAdd(D16, SA, SB, C16, 1, 1, 1, codes(I16, I16, I16, I16), AllSigned);
  EXPECT_EQ(D16[0], 24464);
  MulAdd(D16, SA, SB, C16, 1, 1, 1, codes(I16, I16, I16, I16), AllSigned | Sat);
  EXPECT_EQ(D16[0], 32767);
  // s32 * s32 -> s8: -20 * 10 + 0 = -200 wraps to 56 or saturates to -128.
  int32_t A32[1] = {-20}, B32[1] = {10};
  int8_t C8[1] = {0}, D8[1] = {};
  MulAdd(D8, A32, B32, C8, 1, 1, 1, codes(I32, I32, I8, I8), AllSigned);
  EXPECT_EQ(D8[0], 56);
  MulAdd(D8, A32, B32, C8, 1, 1, 1, codes(I32, I32, I8, I8), AllSigned | Sat);
  EXPECT_EQ(D8[0], -128);
  // u32 * u32 -> u8: 16 * 16 = 256 wraps to 0 or saturates to 255.
  uint32_t UA[1] = {16}, UB[1] = {16};
  uint8_t UC[1] = {0}, UD[1] = {};
  MulAdd(UD, UA, UB, UC, 1, 1, 1, codes(I32, I32, I8, I8), 0);
  EXPECT_EQ(UD[0], 0);
  MulAdd(UD, UA, UB, UC, 1, 1, 1, codes(I32, I32, I8, I8), Sat);
  EXPECT_EQ(UD[0], 255);
}

} // namespace
