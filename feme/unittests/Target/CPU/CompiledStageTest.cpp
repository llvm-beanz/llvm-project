//===- CompiledStageTest.cpp - Tests for feme::cpu::CompiledStage --------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Covers `feme::cpu::CompiledStage` at the fine-grained `invokeGroup`
// (roadmap milestone R21) granularity JITEngineTest doesn't exercise
// directly: a `PreparedDispatch` built once and invoked per group, including
// concurrently from multiple threads, which is the whole point of factoring
// this out of `JITEngine` (see CompiledStage.h's file comment).
//
//===----------------------------------------------------------------------===//

#include "feme/Target/CPU/CompiledStage.h"

#include "feme/Core/Context.h"
#include "feme/Core/Module.h"
#include "feme/Core/Signature.h"
#include "feme/Graphics/StageStorage.h"
#include "feme/Target/CPU/JITEngine.h"
#include "feme/Transforms/DXIL/SignatureImport.h"
#include "feme/Transforms/Graphics/CanonicalizeStage.h"
#include "llvm/AsmParser/Parser.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Memory.h"
#include "llvm/Support/Process.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/ThreadPool.h"
#include "llvm/Testing/Support/Error.h"
#include "gtest/gtest.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <new>
#include <system_error>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include "llvm/Support/Windows/WindowsSupport.h"
#else
#include <sys/mman.h>
#endif

using namespace feme;
using namespace feme::cpu;
using namespace llvm;

namespace {

// Same shape as JITEngineTest's own shader: writes each group's id (as an
// i32) to an unstructured byte-address buffer at that group's own byte
// offset, i.e. `RWByteAddressBuffer.Store(gid * 4, gid)` -- a group of
// exactly one lane (`numthreads(1,1,1)`), so each `invokeGroup` call writes
// exactly one element and every group is independent, matching the
// concurrent-invocation test below.
constexpr char ShaderIR[] = R"(
  define void @main() #0 {
    %h = call target("dx.RawBuffer", i8, 1, 0)
        @llvm.dx.resource.handlefromheap(i32 0)
    %gid = call i32 @llvm.dx.group.id(i32 0)
    %offset = mul i32 %gid, 4
    call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %h, i32 %offset, i32 poison, i32 %gid)
    ret void
  }
  declare target("dx.RawBuffer", i8, 1, 0)
      @llvm.dx.resource.handlefromheap(i32)
  declare void @llvm.dx.resource.store.rawbuffer.i32(
      target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
  declare i32 @llvm.dx.group.id(i32)
  attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="1,1,1" }
)";

Expected<std::unique_ptr<CompiledStage>>
compile(Context &Ctx, unsigned WaveSize = 4, bool Cooperative = false,
        StringRef IR = ShaderIR, bool RuntimeBindings = false) {
  SMDiagnostic Err;
  auto LLVMMod = parseAssemblyString(IR, Err, Ctx.getLLVMContext());
  if (!LLVMMod)
    return createStringError(inconvertibleErrorCode(), "parse error: %s",
                             Err.getMessage().str().c_str());
  if (Cooperative)
    LLVMMod->addModuleFlag(llvm::Module::Warning,
                           "feme.cpu.cooperative_execution", 1);
  if (RuntimeBindings)
    LLVMMod->addModuleFlag(llvm::Module::Warning, "feme.cpu.unbounded_bindings",
                           1);

  feme::Module Mod = feme::Module::fromLLVMIR(std::move(LLVMMod));
  JITOptions Opts;
  Opts.WaveSize = WaveSize;
  return CompiledStage::create(Ctx, std::move(Mod), Opts);
}

TEST(CompiledStageTest, MovedStagesRebindBorrowedRuntimeReflection) {
  Context Ctx;
  auto Original = compile(Ctx);
  ASSERT_THAT_EXPECTED(Original, Succeeded());
  CompiledStage Moved(std::move(**Original));
  const ExecutableStage &MovedRuntime = Moved;
  EXPECT_EQ(MovedRuntime.getResourceInfo().EntryName.data(),
            Moved.getResourceInfo().EntryName.data());
  Original->reset();

  auto Destination = compile(Ctx);
  ASSERT_THAT_EXPECTED(Destination, Succeeded());
  **Destination = std::move(Moved);
  const ExecutableStage &Runtime = **Destination;
  EXPECT_EQ(Runtime.getResourceInfo().EntryName.data(),
            (*Destination)->getResourceInfo().EntryName.data());
  EXPECT_EQ(Runtime.getResourceInfo().StaticHeapIndices.data(),
            (*Destination)->getResourceInfo().StaticHeapIndices.data());

  uint32_t Output[] = {99, 99, 99};
  FemeDescriptor Descriptor{};
  Descriptor.Data = Output;
  Descriptor.SizeInBytes = sizeof(Output);
  Descriptor.Kind = uint32_t(ResourceKind::Raw);
  Descriptor.Flags = FEME_DESCRIPTOR_UAV;
  DispatchResources Resources;
  Resources.ResourceHeap = {&Descriptor, 1};
  FemeDescriptor Heap{};
  DispatchStorage Storage;
  Storage.ResourceHeap = {&Heap, 1};
  auto Prepared = PreparedDispatch::createBorrowedChecked(
      Runtime.getResourceInfo(), Resources, {3, 1, 1}, Storage);
  ASSERT_THAT_EXPECTED(Prepared, Succeeded());
  for (uint32_t I = 0; I < 3; ++I)
    ASSERT_THAT_ERROR(Runtime.invokeGroup(*Prepared, {I, 0, 0}, {}),
                      Succeeded());
  EXPECT_EQ(ArrayRef(Output), ArrayRef<uint32_t>({0, 1, 2}));
}

TEST(CompiledStageTest, DispatchRecordsCompletedWorkgroupsWithAndWithoutPool) {
  Context Ctx;
  auto Stage = compile(Ctx);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  llvm::DefaultThreadPool Pool(llvm::hardware_concurrency(2));
  for (llvm::ThreadPoolInterface *Workers :
       std::array<llvm::ThreadPoolInterface *, 2>{nullptr, &Pool}) {
    uint32_t Output[8];
    std::fill_n(Output, 8, 99);
    FemeDescriptor Descriptor{};
    Descriptor.Data = Output;
    Descriptor.SizeInBytes = sizeof(Output);
    Descriptor.Kind = uint32_t(ResourceKind::Raw);
    Descriptor.Flags = FEME_DESCRIPTOR_UAV;
    DispatchResources Resources;
    Resources.ResourceHeap = {&Descriptor, 1};
    auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                             Resources, {8, 1, 1});
    std::atomic<unsigned> Completions{0};
    ASSERT_THAT_ERROR(dispatchGroups(**Stage, Prepared, {0, 0, 0}, {8, 1, 1},
                                     Workers,
                                     [&] { Completions.fetch_add(1); }),
                      Succeeded());
    EXPECT_EQ(Completions.load(), 8u);
    EXPECT_EQ(ArrayRef(Output), ArrayRef<uint32_t>({0, 1, 2, 3, 4, 5, 6, 7}));
  }
}

struct CooperativePolicy {
  unsigned Calls = 0;
  unsigned CancelAt = 64;
  int32_t Failure = 0;
  unsigned Recorded = 0;

  static int32_t validate(void *Context) {
    auto &Policy = *static_cast<CooperativePolicy *>(Context);
    if (Policy.Failure)
      return Policy.Failure;
    return ++Policy.Calls >= Policy.CancelAt ? -7 : 0;
  }

  static void record(void *Context, int32_t Result) {
    auto &Policy = *static_cast<CooperativePolicy *>(Context);
    if (!Policy.Failure) {
      Policy.Failure = Result;
      ++Policy.Recorded;
    }
  }
};

TEST(CompiledStageTest, DispatchStopsSchedulingAfterCooperativeCancellation) {
  Context Ctx;
  auto Stage = compile(Ctx, 4, true);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  ASSERT_TRUE((*Stage)->SupportsExecutionGuard);
  uint32_t Output[8];
  std::fill_n(Output, 8, 99);
  FemeDescriptor Descriptor{};
  Descriptor.Data = Output;
  Descriptor.SizeInBytes = sizeof(Output);
  Descriptor.Kind = uint32_t(ResourceKind::Raw);
  Descriptor.Flags = FEME_DESCRIPTOR_UAV;
  CooperativePolicy Policy;
  FemeExecutionGuard Guard{CooperativePolicy::validate,
                           CooperativePolicy::record, &Policy};
  DispatchResources Resources;
  Resources.ResourceHeap = {&Descriptor, 1};
  Resources.ExecutionGuard = &Guard;
  auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                           Resources, {8, 1, 1});
  unsigned Completions = 0;
  ASSERT_THAT_ERROR(dispatchGroups(**Stage, Prepared, {0, 0, 0}, {8, 1, 1},
                                   nullptr,
                                   [&] {
                                     ++Completions;
                                     CooperativePolicy::record(&Policy, -7);
                                   }),
                    Succeeded());
  EXPECT_EQ(Completions, 1u);
  EXPECT_EQ(Policy.Recorded, 1u);
  EXPECT_EQ(ArrayRef(Output),
            ArrayRef<uint32_t>({0, 99, 99, 99, 99, 99, 99, 99}));
}

struct DescriptorPolicy : CooperativePolicy {
  std::array<std::array<unsigned, 8>, 3> Accesses{};
  uint32_t RejectClass = UINT32_MAX;
  uint32_t RejectIndex = UINT32_MAX;
  int32_t *UniformSource = nullptr;

  static int32_t validateDescriptor(void *Context, uint32_t Class,
                                    uint32_t Index) {
    auto &Policy = *static_cast<DescriptorPolicy *>(Context);
    assert(Class < Policy.Accesses.size() &&
           Index < Policy.Accesses[Class].size());
    ++Policy.Accesses[Class][Index];
    if (Policy.Failure)
      return Policy.Failure;
    if (Class == Policy.RejectClass && Index == Policy.RejectIndex)
      return -11;
    if (Policy.UniformSource && Class == 0 && Index == 0)
      ++*Policy.UniformSource;
    return 0;
  }
};

TEST(CompiledStageTest, CooperativeExecutionValidatesUniformDescriptorResults) {
  constexpr char IR[] = R"(
    define void @main() #0 {
      %h = call target("dx.RawBuffer", i8, 1, 0)
        @llvm.dx.resource.handlefromheap(i32 0)
      %out = call target("dx.RawBuffer", i8, 1, 0)
        @llvm.dx.resource.handlefromheap(i32 1)
      %load = call {i32, i1} @llvm.dx.resource.load.rawbuffer(
        target("dx.RawBuffer", i8, 1, 0) %h, i32 0, i32 4)
      %value = extractvalue {i32, i1} %load, 0
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %offset = mul i32 %tid, 4
      call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %out,
        i32 %offset, i32 poison, i32 %value)
      ret void
    }
    declare target("dx.RawBuffer", i8, 1, 0)
      @llvm.dx.resource.handlefromheap(i32)
    declare {i32, i1} @llvm.dx.resource.load.rawbuffer(
      target("dx.RawBuffer", i8, 1, 0), i32, i32)
    declare void @llvm.dx.resource.store.rawbuffer.i32(
      target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="5,1,1" }
  )";
  Context Ctx;
  auto Stage = compile(Ctx, 4, true, IR);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  int32_t Source = 0, Output[] = {-99, -1, -1, -1, -1, -1, -99};
  FemeDescriptor Descriptors[2]{};
  for (auto &D : Descriptors) {
    D.Kind = uint32_t(ResourceKind::Raw);
    D.Flags = FEME_DESCRIPTOR_UAV;
  }
  Descriptors[0].Data = &Source;
  Descriptors[0].SizeInBytes = 4;
  Descriptors[1].Data = Output + 1;
  Descriptors[1].SizeInBytes = 20;
  DescriptorPolicy Policy;
  Policy.UniformSource = &Source;
  FemeExecutionGuard Guard{CooperativePolicy::validate,
                           CooperativePolicy::record, &Policy,
                           DescriptorPolicy::validateDescriptor};
  DispatchResources Resources;
  Resources.ResourceHeap = Descriptors;
  Resources.ExecutionGuard = &Guard;
  auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                           Resources, {1, 1, 1});
  ASSERT_THAT_ERROR((*Stage)->invokeGroup(Prepared, {0, 0, 0}, {}),
                    Succeeded());
  EXPECT_EQ(ArrayRef(Output), ArrayRef<int32_t>({-99, 1, 2, 3, 4, 5, -99}));
  EXPECT_EQ(Policy.Accesses[0][0], 5u);
  EXPECT_EQ(Policy.Accesses[0][1], 5u);
  EXPECT_EQ(Policy.Recorded, 0u);

  Guard.ValidateDescriptor = nullptr;
  ASSERT_THAT_ERROR((*Stage)->invokeGroup(Prepared, {0, 0, 0}, {}),
                    Succeeded());
  EXPECT_EQ(ArrayRef(Output), ArrayRef<int32_t>({-99, 5, 5, 5, 5, 5, -99}));
}

TEST(CompiledStageTest, CooperativeExecutionValidatesOnlyExecutedRuntimeSlots) {
  constexpr char IR[] = R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %h = call target("dx.RawBuffer", i8, 1, 0)
        @llvm.dx.resource.handlefrombinding(
          i32 0, i32 3, i32 -1, i32 %tid, ptr null)
      %out = call target("dx.RawBuffer", i8, 1, 0)
        @llvm.dx.resource.handlefromheap(i32 0)
      %bit = and i32 %tid, 1
      %even = icmp eq i32 %bit, 0
      br i1 %even, label %read, label %merge
    read:
      %load = call {i32, i1} @llvm.dx.resource.load.rawbuffer(
        target("dx.RawBuffer", i8, 1, 0) %h, i32 0, i32 4)
      %value = extractvalue {i32, i1} %load, 0
      br label %merge
    merge:
      %result = phi i32 [ %value, %read ], [ 100, %0 ]
      %offset = mul i32 %tid, 4
      call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %out,
        i32 %offset, i32 poison, i32 %result)
      ret void
    }
    declare target("dx.RawBuffer", i8, 1, 0)
      @llvm.dx.resource.handlefrombinding(i32, i32, i32, i32, ptr)
    declare target("dx.RawBuffer", i8, 1, 0)
      @llvm.dx.resource.handlefromheap(i32)
    declare {i32, i1} @llvm.dx.resource.load.rawbuffer(
      target("dx.RawBuffer", i8, 1, 0), i32, i32)
    declare void @llvm.dx.resource.store.rawbuffer.i32(
      target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="5,1,1" }
  )";
  Context Ctx;
  auto Stage = compile(Ctx, 4, true, IR, true);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  int32_t Source[] = {7, 8, 9};
  int32_t Output[] = {-99, -1, -1, -1, -1, -1, -99};
  FemeDescriptor Inputs[3]{}, Out{};
  for (unsigned I = 0; I != 3; ++I) {
    Inputs[I].Data = &Source[I];
    Inputs[I].SizeInBytes = 4;
    Inputs[I].Kind = uint32_t(ResourceKind::Raw);
    Inputs[I].Flags = FEME_DESCRIPTOR_UAV;
  }
  Inputs[1].Data = reinterpret_cast<void *>(uintptr_t{1});
  Out.Data = Output + 1;
  Out.SizeInBytes = 20;
  Out.Kind = uint32_t(ResourceKind::Raw);
  Out.Flags = FEME_DESCRIPTOR_UAV;
  const BoundResourceBinding Binding{0, 3, Inputs, BoundResourceNamespace::UAV};
  DescriptorPolicy Policy;
  Policy.RejectClass = 0;
  Policy.RejectIndex = 2;
  FemeExecutionGuard Guard{CooperativePolicy::validate,
                           CooperativePolicy::record, &Policy,
                           DescriptorPolicy::validateDescriptor};
  DispatchResources Resources;
  Resources.ResourceHeap = ArrayRef(&Out, 1);
  Resources.BoundResources = ArrayRef(&Binding, 1);
  Resources.ExecutionGuard = &Guard;
  auto Prepared = PreparedDispatch::createChecked((*Stage)->getResourceInfo(),
                                                  Resources, {1, 1, 1});
  ASSERT_THAT_EXPECTED(Prepared, Succeeded());
  ASSERT_THAT_ERROR((*Stage)->invokeGroup(*Prepared, {0, 0, 0}, {}),
                    Succeeded());
  EXPECT_EQ(ArrayRef(Output), ArrayRef<int32_t>({-99, 7, 100, 9, 100, 0, -99}));
  EXPECT_EQ(Policy.Accesses[0][0], 5u);
  EXPECT_EQ(Policy.Accesses[0][1], 1u);
  EXPECT_EQ(Policy.Accesses[0][2], 0u);
  EXPECT_EQ(Policy.Accesses[0][3], 1u);
  EXPECT_EQ(Policy.Recorded, 0u);

  Policy = DescriptorPolicy{};
  Policy.RejectClass = 0;
  Policy.RejectIndex = 3;
  Inputs[2].Data = reinterpret_cast<void *>(uintptr_t{1});
  std::fill(Output + 1, Output + 6, -1);
  Prepared = PreparedDispatch::createChecked((*Stage)->getResourceInfo(),
                                             Resources, {1, 1, 1});
  ASSERT_THAT_EXPECTED(Prepared, Succeeded());
  ASSERT_THAT_ERROR((*Stage)->invokeGroup(*Prepared, {0, 0, 0}, {}),
                    Succeeded());
  EXPECT_EQ(ArrayRef(Output),
            ArrayRef<int32_t>({-99, -1, -1, -1, -1, -1, -99}));
  EXPECT_EQ(Policy.Failure, -11);
  EXPECT_EQ(Policy.Recorded, 1u);
  EXPECT_EQ(Policy.Accesses[0][2], 0u);
}

TEST(CompiledStageTest, ResourceStoresKeepBranchAndLoopMasks) {
  constexpr char IR[] = R"(
    define void @main(ptr %resource_heap, i32 %resource_heap_count,
        ptr %sampler_heap, i32 %sampler_heap_count,
        ptr %root_constants, i32 %root_constant_size,
        ptr %image_heap, i32 %image_heap_count) #0 {
    entry:
      %id = call i32 @llvm.dx.thread.id(i32 0)
      %write = icmp ne i32 %id, 3
      %offset32 = mul i32 %id, 4
      %offset = zext i32 %offset32 to i64
      br label %loop
    loop:
      %i = phi i32 [0, %entry], [%next, %latch]
      %more = icmp ult i32 %i, %id
      br i1 %more, label %body, label %done
    body:
      %result = add i32 %i, 1
      call void @feme.cpu.resource.store.raw.i32(
          ptr %resource_heap, i32 %resource_heap_count,
          i32 0, i64 %offset, i32 %result, i1 %write)
      br label %latch
    latch:
      %next = add i32 %i, 1
      br label %loop
    done:
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare void @feme.cpu.resource.store.raw.i32(
        ptr, i32, i32, i64, i32, i1)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="7,1,1" }
  )";
  for (unsigned Width : {4u, 8u}) {
    SCOPED_TRACE(Width);
    Context Ctx;
    auto Stage = compile(Ctx, Width, false, IR);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    std::array<int32_t, 9> Output;
    FemeDescriptor Out{};
    Out.Data = Output.data() + 1;
    Out.SizeInBytes = 7 * sizeof(int32_t);
    Out.Kind = uint32_t(ResourceKind::Raw);
    Out.Flags = FEME_DESCRIPTOR_UAV;
    DispatchResources Resources;
    Resources.ResourceHeap = ArrayRef(&Out, 1);
    auto Prepared = PreparedDispatch::createChecked((*Stage)->getResourceInfo(),
                                                    Resources, {1, 1, 1});
    ASSERT_THAT_EXPECTED(Prepared, Succeeded());
    Output.fill(-99);
    ASSERT_THAT_ERROR((*Stage)->invokeGroup(*Prepared, {0, 0, 0}, {}),
                      Succeeded());
    EXPECT_EQ(Output.front(), -99);
    EXPECT_EQ(Output.back(), -99);
    for (unsigned Lane = 0; Lane != 7; ++Lane) {
      int32_t Expected = Lane && Lane != 3 ? Lane : -99;
      EXPECT_EQ(Output[Lane + 1], Expected) << "lane " << Lane;
    }
  }
}

TEST(CompiledStageTest, PreservesEarlyExitValuesAcrossUniformHeaderExit) {
  constexpr char IR[] = R"(
    define void @main(ptr %resource_heap, i32 %resource_heap_count,
        ptr %sampler_heap, i32 %sampler_heap_count,
        ptr %root_constants, i32 %root_constant_size,
        ptr %image_heap, i32 %image_heap_count) #0 {
    entry:
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      br label %header
    header:
      %i = phi i32 [0, %entry], [%next, %latch]
      %continue = icmp slt i32 %i, 3
      br i1 %continue, label %body, label %exit
    body:
      %break = icmp eq i32 %tid, %i
      %early = add i32 %tid, 100
      br i1 %break, label %exit, label %latch
    latch:
      %next = add i32 %i, 1
      br label %header
    exit:
      %result = phi i32 [777, %header], [%early, %body]
      %offset32 = mul i32 %tid, 4
      %offset = zext i32 %offset32 to i64
      call void @feme.cpu.resource.store.raw.i32(
        ptr %resource_heap, i32 %resource_heap_count,
        i32 0, i64 %offset, i32 %result, i1 true)
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare void @feme.cpu.resource.store.raw.i32(
      ptr, i32, i32, i64, i32, i1)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="5,1,1" }
  )";
  Context Ctx;
  auto Stage = compile(Ctx, 4, false, IR);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  int32_t Output[] = {-99, -1, -1, -1, -1, -1, -99};
  FemeDescriptor Out{};
  Out.Data = Output + 1;
  Out.SizeInBytes = 20;
  Out.Kind = uint32_t(ResourceKind::Raw);
  Out.Flags = FEME_DESCRIPTOR_UAV;
  DispatchResources Resources;
  Resources.ResourceHeap = ArrayRef(&Out, 1);
  auto Prepared = PreparedDispatch::createChecked((*Stage)->getResourceInfo(),
                                                  Resources, {1, 1, 1});
  ASSERT_THAT_EXPECTED(Prepared, Succeeded());
  ASSERT_THAT_ERROR((*Stage)->invokeGroup(*Prepared, {0, 0, 0}, {}),
                    Succeeded());
  EXPECT_EQ(ArrayRef(Output),
            ArrayRef<int32_t>({-99, 100, 101, 102, 777, 777, -99}));
}

TEST(CompiledStageTest, NarrowsPremaskedMemoryInsideDivergentLoop) {
  constexpr char IR[] = R"(
    define void @main(ptr %resource_heap, i32 %resource_heap_count,
        ptr %sampler_heap, i32 %sampler_heap_count,
        ptr %root_constants, i32 %root_constant_size,
        ptr %image_heap, i32 %image_heap_count) #0 {
    entry:
      %counters = alloca [5 x i32]
      store [5 x i32] zeroinitializer, ptr %counters
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %counter = getelementptr [5 x i32], ptr %counters, i32 0, i32 %tid
      %limit = add i32 %tid, 1
      %selected = icmp slt i32 %tid, 3
      br label %header
    header:
      %i = phi i32 [0, %entry], [%next, %latch]
      %continue = icmp slt i32 %i, %limit
      br i1 %continue, label %body, label %exit
    body:
      br i1 %selected, label %increment, label %latch
    increment:
      %old = load i32, ptr %counter
      %value = add i32 %old, 1
      store i32 %value, ptr %counter
      br label %latch
    latch:
      %next = add i32 %i, 1
      br label %header
    exit:
      %result = load i32, ptr %counter
      %offset32 = mul i32 %tid, 4
      %offset = zext i32 %offset32 to i64
      call void @feme.cpu.resource.store.raw.i32(
        ptr %resource_heap, i32 %resource_heap_count,
        i32 0, i64 %offset, i32 %result, i1 true)
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare void @feme.cpu.resource.store.raw.i32(
      ptr, i32, i32, i64, i32, i1)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="5,1,1" }
  )";
  Context Ctx;
  auto Stage = compile(Ctx, 4, false, IR);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  int32_t Output[] = {-99, -1, -1, -1, -1, -1, -99};
  FemeDescriptor Out{};
  Out.Data = Output + 1;
  Out.SizeInBytes = 20;
  Out.Kind = uint32_t(ResourceKind::Raw);
  Out.Flags = FEME_DESCRIPTOR_UAV;
  DispatchResources Resources;
  Resources.ResourceHeap = ArrayRef(&Out, 1);
  auto Prepared = PreparedDispatch::createChecked((*Stage)->getResourceInfo(),
                                                  Resources, {1, 1, 1});
  ASSERT_THAT_EXPECTED(Prepared, Succeeded());
  ASSERT_THAT_ERROR((*Stage)->invokeGroup(*Prepared, {0, 0, 0}, {}),
                    Succeeded());
  EXPECT_EQ(ArrayRef(Output), ArrayRef<int32_t>({-99, 1, 2, 3, 0, 0, -99}));
}

TEST(CompiledStageTest, PreservesUniformLoopExitAfterDivergentDiamond) {
  // Keep the resource read before the exit-check block so the diamond walk
  // visits it rather than stopping at the loop-control boundary.
  constexpr char IR[] = R"(
    define void @main(ptr %resource_heap, i32 %resource_heap_count,
        ptr %sampler_heap, i32 %sampler_heap_count,
        ptr %root_constants, i32 %root_constant_size,
        ptr %image_heap, i32 %image_heap_count) #0 {
    entry:
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %offset32 = mul i32 %tid, 4
      %offset = zext i32 %offset32 to i64
      %selected = icmp slt i32 %tid, 3
      br label %header
    header:
      %i = phi i32 [0, %entry], [%next, %latch]
      %next = add i32 %i, 1
      %continue = icmp slt i32 %i, 6
      br i1 %continue, label %body, label %exit
    body:
      br i1 %selected, label %increment, label %merge
    increment:
      %old = call i32 @feme.cpu.resource.load.raw.i32(
        ptr %resource_heap, i32 %resource_heap_count,
        i32 0, i64 %offset, i1 true)
      %value = add i32 %old, 10
      call void @feme.cpu.resource.store.raw.i32(
        ptr %resource_heap, i32 %resource_heap_count,
        i32 0, i64 %offset, i32 %value, i1 true)
      br label %merge
    merge:
      %limit = call i32 @feme.cpu.resource.load.raw.i32(
        ptr %resource_heap, i32 %resource_heap_count,
        i32 1, i64 0, i1 true)
      br label %exit.check
    exit.check:
      %done = icmp sge i32 %next, %limit
      br i1 %done, label %exit, label %latch
    latch:
      br label %header
    exit:
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare i32 @feme.cpu.resource.load.raw.i32(ptr, i32, i32, i64, i1)
    declare void @feme.cpu.resource.store.raw.i32(
      ptr, i32, i32, i64, i32, i1)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="5,1,1" }
  )";
  Context Ctx;
  auto Stage = compile(Ctx, 4, false, IR);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  int32_t Output[] = {-99, 0, 1, 2, 3, 4, -99};
  int32_t Limit = 3;
  FemeDescriptor Heap[2]{};
  Heap[0].Data = Output + 1;
  Heap[0].SizeInBytes = 20;
  Heap[0].Kind = uint32_t(ResourceKind::Raw);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;
  Heap[1].Data = &Limit;
  Heap[1].SizeInBytes = sizeof(Limit);
  Heap[1].Kind = uint32_t(ResourceKind::Raw);
  DispatchResources Resources;
  Resources.ResourceHeap = Heap;
  auto Prepared = PreparedDispatch::createChecked((*Stage)->getResourceInfo(),
                                                  Resources, {1, 1, 1});
  ASSERT_THAT_EXPECTED(Prepared, Succeeded());
  ASSERT_THAT_ERROR((*Stage)->invokeGroup(*Prepared, {0, 0, 0}, {}),
                    Succeeded());
  EXPECT_EQ(ArrayRef(Output), ArrayRef<int32_t>({-99, 30, 31, 32, 3, 4, -99}));
}

TEST(CompiledStageTest, PreservesLoopBodyDiamondWhilePeelingExitRelays) {
  constexpr char IR[] = R"(
    define void @main(ptr %resource_heap, i32 %resource_heap_count,
        ptr %sampler_heap, i32 %sampler_heap_count,
        ptr %root_constants, i32 %root_constant_size,
        ptr %image_heap, i32 %image_heap_count) #0 {
    entry:
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %last = icmp eq i32 %tid, 4
      %limit = select i1 %last, i32 12, i32 %tid
      br label %header
    header:
      %i = phi i32 [0, %entry], [%next, %increment]
      %bounded = icmp slt i32 %i, 10
      br i1 %bounded, label %body, label %exit
    body:
      %selected = icmp ne i32 %tid, 3
      br i1 %selected, label %second, label %exit
    second:
      %continue = icmp slt i32 %i, %limit
      br i1 %continue, label %increment, label %exit
    increment:
      %next = add i32 %i, 1
      br label %header
    exit:
      %reason = phi i32 [300, %header], [100, %body], [200, %second]
      %result = add i32 %reason, %i
      %offset32 = mul i32 %tid, 4
      %offset = zext i32 %offset32 to i64
      call void @feme.cpu.resource.store.raw.i32(
        ptr %resource_heap, i32 %resource_heap_count,
        i32 0, i64 %offset, i32 %result, i1 true)
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare void @feme.cpu.resource.store.raw.i32(
      ptr, i32, i32, i64, i32, i1)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="5,1,1" }
  )";
  Context Ctx;
  auto Stage = compile(Ctx, 4, false, IR);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  int32_t Output[] = {-99, -1, -1, -1, -1, -1, -99};
  FemeDescriptor Out{};
  Out.Data = Output + 1;
  Out.SizeInBytes = 20;
  Out.Kind = uint32_t(ResourceKind::Raw);
  Out.Flags = FEME_DESCRIPTOR_UAV;
  DispatchResources Resources;
  Resources.ResourceHeap = ArrayRef(&Out, 1);
  auto Prepared = PreparedDispatch::createChecked((*Stage)->getResourceInfo(),
                                                  Resources, {1, 1, 1});
  ASSERT_THAT_EXPECTED(Prepared, Succeeded());
  ASSERT_THAT_ERROR((*Stage)->invokeGroup(*Prepared, {0, 0, 0}, {}),
                    Succeeded());
  EXPECT_EQ(ArrayRef(Output),
            ArrayRef<int32_t>({-99, 200, 201, 202, 100, 310, -99}));
}

TEST(CompiledStageTest, MasksResourceExitBeforeNestedLoop) {
  constexpr char IR[] = R"(
    define void @main(ptr %resource_heap, i32 %resource_heap_count,
        ptr %sampler_heap, i32 %sampler_heap_count,
        ptr %root_constants, i32 %root_constant_size,
        ptr %image_heap, i32 %image_heap_count) #0 {
    entry:
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %iterations = add i32 %tid, 1
      br label %header
    header:
      %i = phi i32 [0, %entry], [%next.i, %latch]
      %count = phi i32 [0, %entry], [%inner.count, %latch]
      %continue = icmp slt i32 %i, %iterations
      br i1 %continue, label %body, label %exit
    body:
      %limit = call i32 @feme.cpu.resource.load.raw.i32(
        ptr %resource_heap, i32 %resource_heap_count,
        i32 1, i64 0, i1 true)
      %below.limit = icmp slt i32 %count, %limit
      br i1 %below.limit, label %inner, label %exit
    inner:
      %j = phi i32 [0, %body], [%next.j, %inner.body]
      %inner.count = phi i32 [%count, %body], [%incremented, %inner.body]
      %inner.continue = icmp slt i32 %j, 1
      br i1 %inner.continue, label %inner.body, label %latch
    inner.body:
      %incremented = add i32 %inner.count, 1
      %next.j = add i32 %j, 1
      br label %inner
    latch:
      %next.i = add i32 %i, 1
      br label %header
    exit:
      %offset32 = mul i32 %tid, 4
      %offset = zext i32 %offset32 to i64
      call void @feme.cpu.resource.store.raw.i32(
        ptr %resource_heap, i32 %resource_heap_count,
        i32 0, i64 %offset, i32 %count, i1 true)
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare i32 @feme.cpu.resource.load.raw.i32(ptr, i32, i32, i64, i1)
    declare void @feme.cpu.resource.store.raw.i32(
      ptr, i32, i32, i64, i32, i1)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="5,1,1" }
  )";
  Context Ctx;
  auto Stage = compile(Ctx, 4, false, IR);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  int32_t Output[] = {-99, -1, -1, -1, -1, -1, -99};
  int32_t Limit = 2;
  FemeDescriptor Heap[2]{};
  Heap[0].Data = Output + 1;
  Heap[0].SizeInBytes = 20;
  Heap[0].Kind = uint32_t(ResourceKind::Raw);
  Heap[0].Flags = FEME_DESCRIPTOR_UAV;
  Heap[1].Data = &Limit;
  Heap[1].SizeInBytes = sizeof(Limit);
  Heap[1].Kind = uint32_t(ResourceKind::Raw);
  DispatchResources Resources;
  Resources.ResourceHeap = Heap;
  auto Prepared = PreparedDispatch::createChecked((*Stage)->getResourceInfo(),
                                                  Resources, {1, 1, 1});
  ASSERT_THAT_EXPECTED(Prepared, Succeeded());
  ASSERT_THAT_ERROR((*Stage)->invokeGroup(*Prepared, {0, 0, 0}, {}),
                    Succeeded());
  EXPECT_EQ(ArrayRef(Output), ArrayRef<int32_t>({-99, 1, 2, 2, 2, 2, -99}));
}

TEST(CompiledStageTest, SingleWaveNestedBarriersPreserveSharedReads) {
  constexpr char IR[] = R"(
    @shared = internal addrspace(3) global [3 x i32] undef
    define void @main(ptr %resource_heap, i32 %resource_heap_count,
        ptr %sampler_heap, i32 %sampler_heap_count,
        ptr %root_constants, i32 %root_constant_size,
        ptr %image_heap, i32 %image_heap_count) #0 {
    entry:
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %value = add i32 %tid, 10
      %slot = getelementptr [3 x i32], ptr addrspace(3) @shared, i32 0, i32 %tid
      store i32 %value, ptr addrspace(3) %slot
      %next.tid = add i32 %tid, 1
      %neighbor = urem i32 %next.tid, 3
      %neighbor.slot = getelementptr [3 x i32],
        ptr addrspace(3) @shared, i32 0, i32 %neighbor
      br label %outer
    outer:
      %i = phi i32 [0, %entry], [%next.i, %outer.latch]
      %sum = phi i32 [0, %entry], [%inner.sum, %outer.latch]
      %outer.continue = icmp ult i32 %i, 2
      br i1 %outer.continue, label %inner, label %exit
    inner:
      %j = phi i32 [0, %outer], [%next.j, %body]
      %inner.sum = phi i32 [%sum, %outer], [%added, %body]
      %inner.continue = icmp ult i32 %j, 3
      br i1 %inner.continue, label %body, label %outer.latch
    body:
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %read = load i32, ptr addrspace(3) %neighbor.slot
      %added = add i32 %inner.sum, %read
      %next.j = add i32 %j, 1
      br label %inner
    outer.latch:
      %next.i = add i32 %i, 1
      br label %outer
    exit:
      %offset32 = mul i32 %tid, 4
      %offset = zext i32 %offset32 to i64
      call void @feme.cpu.resource.store.raw.i32(
        ptr %resource_heap, i32 %resource_heap_count,
        i32 0, i64 %offset, i32 %sum, i1 true)
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    declare void @feme.cpu.resource.store.raw.i32(
      ptr, i32, i32, i64, i32, i1)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="3,1,1" }
  )";
  Context Ctx;
  auto Stage = compile(Ctx, 4, false, IR);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  int32_t Output[] = {-99, -1, -1, -1, -99};
  FemeDescriptor Out{};
  Out.Data = Output + 1;
  Out.SizeInBytes = 12;
  Out.Kind = uint32_t(ResourceKind::Raw);
  Out.Flags = FEME_DESCRIPTOR_UAV;
  DispatchResources Resources;
  Resources.ResourceHeap = ArrayRef(&Out, 1);
  auto Prepared = PreparedDispatch::createChecked((*Stage)->getResourceInfo(),
                                                  Resources, {1, 1, 1});
  ASSERT_THAT_EXPECTED(Prepared, Succeeded());
  ASSERT_THAT_ERROR((*Stage)->invokeGroup(*Prepared, {0, 0, 0}, {}),
                    Succeeded());
  EXPECT_EQ(ArrayRef(Output), ArrayRef<int32_t>({-99, 66, 72, 60, -99}));
}

TEST(CompiledStageTest, MultiWaveNestedBarriersPreserveSharedAndPrivateState) {
  constexpr char IR[] = R"(
    @shared = internal addrspace(3) global [7 x i32] undef
    define void @main(ptr %resource_heap, i32 %resource_heap_count,
        ptr %sampler_heap, i32 %sampler_heap_count,
        ptr %root_constants, i32 %root_constant_size,
        ptr %image_heap, i32 %image_heap_count) #0 {
    entry:
      %private = alloca i32, align 32
      %tid = call i32 @llvm.dx.thread.id.in.group(i32 0)
      %private.value = mul i32 %tid, 2
      store i32 %private.value, ptr %private, align 32
      %value = add i32 %tid, 10
      %slot = getelementptr [7 x i32], ptr addrspace(3) @shared, i32 0, i32 %tid
      store i32 %value, ptr addrspace(3) %slot
      %next.tid = add i32 %tid, 1
      %neighbor = urem i32 %next.tid, 7
      %neighbor.slot = getelementptr [7 x i32],
        ptr addrspace(3) @shared, i32 0, i32 %neighbor
      br label %outer
    outer:
      %i = phi i32 [0, %entry], [%next.i, %outer.latch]
      %sum = phi i32 [0, %entry], [%inner.sum, %outer.latch]
      %outer.continue = icmp ult i32 %i, 2
      br i1 %outer.continue, label %inner, label %exit
    inner:
      %j = phi i32 [0, %outer], [%next.j, %body]
      %inner.sum = phi i32 [%sum, %outer], [%added, %body]
      %inner.continue = icmp ult i32 %j, 3
      br i1 %inner.continue, label %body, label %outer.latch
    body:
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %read = load i32, ptr addrspace(3) %neighbor.slot
      %added = add i32 %inner.sum, %read
      call void @llvm.dx.group.memory.barrier.with.group.sync()
      %updated = add i32 %read, 1
      store i32 %updated, ptr addrspace(3) %slot
      %next.j = add i32 %j, 1
      br label %inner
    outer.latch:
      %next.i = add i32 %i, 1
      br label %outer
    exit:
      %saved = load i32, ptr %private, align 32
      %result = add i32 %sum, %saved
      %offset32 = mul i32 %tid, 4
      %offset = zext i32 %offset32 to i64
      call void @feme.cpu.resource.store.raw.i32(
        ptr %resource_heap, i32 %resource_heap_count,
        i32 0, i64 %offset, i32 %result, i1 true)
      ret void
    }
    declare i32 @llvm.dx.thread.id.in.group(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    declare void @feme.cpu.resource.store.raw.i32(
      ptr, i32, i32, i64, i32, i1)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="7,1,1" }
  )";
  Context Ctx;
  auto Stage = compile(Ctx, 4, false, IR);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  int32_t Output[] = {-99, -1, -1, -1, -1, -1, -1, -1, -99};
  FemeDescriptor Out{};
  Out.Data = Output + 1;
  Out.SizeInBytes = 28;
  Out.Kind = uint32_t(ResourceKind::Raw);
  Out.Flags = FEME_DESCRIPTOR_UAV;
  DispatchResources Resources;
  Resources.ResourceHeap = ArrayRef(&Out, 1);
  auto Prepared = PreparedDispatch::createChecked((*Stage)->getResourceInfo(),
                                                  Resources, {1, 1, 1});
  ASSERT_THAT_EXPECTED(Prepared, Succeeded());
  ASSERT_THAT_ERROR((*Stage)->invokeGroup(*Prepared, {0, 0, 0}, {}),
                    Succeeded());
  EXPECT_EQ(ArrayRef(Output),
            ArrayRef<int32_t>({-99, 96, 97, 98, 99, 100, 101, 102, -99}));
}

TEST(CompiledStageTest, CooperativeExecutionValidatesUnmaskedImageMetadata) {
  constexpr char IR[] = R"(
    define void @main(ptr %resource_heap, i32 %resource_heap_count,
        ptr %sampler_heap, i32 %sampler_heap_count,
        ptr %root_constants, i32 %root_constant_size,
        ptr %image_heap, i32 %image_heap_count) #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %levels = call i32 @feme.cpu.image.querylevels.i32(
        ptr %image_heap, i32 %image_heap_count, i32 %tid)
      %samples = call i32 @feme.cpu.image.querysamples.i32(
        ptr %image_heap, i32 %image_heap_count, i32 %tid)
      %result = add i32 %levels, %samples
      %offset32 = mul i32 %tid, 4
      %offset = zext i32 %offset32 to i64
      call void @feme.cpu.resource.store.raw.i32(
        ptr %resource_heap, i32 %resource_heap_count,
        i32 0, i64 %offset, i32 %result, i1 true)
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare i32 @feme.cpu.image.querylevels.i32(ptr, i32, i32)
    declare i32 @feme.cpu.image.querysamples.i32(ptr, i32, i32)
    declare void @feme.cpu.resource.store.raw.i32(
      ptr, i32, i32, i64, i32, i1)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="5,1,1" }
  )";
  Context Ctx;
  auto Stage = compile(Ctx, 4, true, IR);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  int32_t Output[] = {-99, -1, -1, -1, -1, -1, -99};
  FemeDescriptor Out{};
  Out.Data = Output + 1;
  Out.SizeInBytes = 20;
  Out.Kind = uint32_t(ResourceKind::Raw);
  Out.Flags = FEME_DESCRIPTOR_UAV;
  FemeImageDescriptor Images[2]{};
  for (unsigned I = 0; I != 2; ++I) {
    Images[I].Data = reinterpret_cast<void *>(uintptr_t{1});
    Images[I].Dimension = uint32_t(ImageDimension::Texture2D);
    Images[I].Format = uint32_t(ResourceFormat::R32_FLOAT);
    Images[I].MipLevels = 3 + 2 * I;
    Images[I].SampleCount = 4 + 4 * I;
    Images[I].Flags = FEME_IMAGE_SAMPLED;
  }
  DescriptorPolicy Policy;
  FemeExecutionGuard Guard{CooperativePolicy::validate,
                           CooperativePolicy::record, &Policy,
                           DescriptorPolicy::validateDescriptor};
  DispatchResources Resources;
  Resources.ResourceHeap = ArrayRef(&Out, 1);
  Resources.ImageHeap = Images;
  Resources.ExecutionGuard = &Guard;
  auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                           Resources, {1, 1, 1});
  ASSERT_THAT_ERROR((*Stage)->invokeGroup(Prepared, {0, 0, 0}, {}),
                    Succeeded());
  EXPECT_EQ(ArrayRef(Output), ArrayRef<int32_t>({-99, 7, 13, 0, 0, 0, -99}));
  EXPECT_EQ(Policy.Accesses[1][0], 2u);
  EXPECT_EQ(Policy.Accesses[1][1], 2u);
  EXPECT_EQ(Policy.Accesses[0][0], 5u);
  Policy = DescriptorPolicy{};
  Policy.RejectClass = 1;
  Policy.RejectIndex = 0;
  std::fill(Output + 1, Output + 6, -1);
  ASSERT_THAT_ERROR((*Stage)->invokeGroup(Prepared, {0, 0, 0}, {}),
                    Succeeded());
  EXPECT_EQ(ArrayRef(Output),
            ArrayRef<int32_t>({-99, -1, -1, -1, -1, -1, -99}));
  EXPECT_EQ(Policy.Failure, -11);
  EXPECT_EQ(Policy.Recorded, 1u);
}

TEST(CompiledStageTest,
     RuntimeBindingsResolveMultipleRangesAndPreserveDynamic) {
  constexpr char IR[] = R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %a = call target("dx.RawBuffer", i8, 1, 0)
        @llvm.dx.resource.handlefrombinding(
          i32 3, i32 7, i32 -1, i32 %tid, ptr null)
      %b = call target("dx.RawBuffer", i8, 1, 0)
        @llvm.dx.resource.handlefrombinding(
          i32 4, i32 7, i32 0, i32 %tid, ptr null)
      %out = call target("dx.RawBuffer", i8, 1, 0)
        @llvm.dx.resource.handlefrombinding(
          i32 0, i32 9, i32 1, i32 0, ptr null)
      %dyn = call target("dx.RawBuffer", i8, 1, 0)
        @llvm.dx.resource.handlefromheap(i32 0)
      %av = call {i32, i1} @llvm.dx.resource.load.rawbuffer(
        target("dx.RawBuffer", i8, 1, 0) %a, i32 0, i32 4)
      %bv = call {i32, i1} @llvm.dx.resource.load.rawbuffer(
        target("dx.RawBuffer", i8, 1, 0) %b, i32 0, i32 4)
      %dv = call {i32, i1} @llvm.dx.resource.load.rawbuffer(
        target("dx.RawBuffer", i8, 1, 0) %dyn, i32 0, i32 4)
      %ai = extractvalue {i32, i1} %av, 0
      %bi = extractvalue {i32, i1} %bv, 0
      %di = extractvalue {i32, i1} %dv, 0
      %sum = add i32 %ai, %bi
      %value = add i32 %sum, %di
      %offset = mul i32 %tid, 4
      call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %out,
        i32 %offset, i32 poison, i32 %value)
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare target("dx.RawBuffer", i8, 1, 0)
      @llvm.dx.resource.handlefrombinding(i32, i32, i32, i32, ptr)
    declare target("dx.RawBuffer", i8, 1, 0)
      @llvm.dx.resource.handlefromheap(i32)
    declare {i32, i1} @llvm.dx.resource.load.rawbuffer(
      target("dx.RawBuffer", i8, 1, 0), i32, i32)
    declare void @llvm.dx.resource.store.rawbuffer.i32(
      target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="5,1,1" }
  )";
  Context Ctx;
  EXPECT_THAT_EXPECTED(compile(Ctx, 4, false, IR), Failed());
  auto Stage = compile(Ctx, 4, false, IR, true);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  const auto &Info = (*Stage)->getResourceInfo();
  EXPECT_EQ(Info.ReservedResourceHeapSize, 1u);
  ASSERT_EQ(Info.BoundRanges.size(), 3u);
  EXPECT_EQ(Info.BoundRanges[1].RangeSize, UINT32_MAX);
  EXPECT_EQ(Info.BoundRanges[2].RangeSize, UINT32_MAX);
  int32_t A[] = {1, 2}, B[] = {10, 20, 30}, Dynamic = 1000;
  int32_t Output[] = {-99, -1, -1, -1, -1, -1, -99};
  auto Descriptor = [](void *Data, uint64_t Size) {
    FemeDescriptor D{};
    D.Data = Data;
    D.SizeInBytes = Size;
    D.Kind = uint32_t(ResourceKind::Raw);
    D.Flags = FEME_DESCRIPTOR_UAV;
    return D;
  };
  std::vector<FemeDescriptor> AD = {Descriptor(&A[0], 4), Descriptor(&A[1], 4)};
  std::vector<FemeDescriptor> BD = {Descriptor(&B[0], 4), Descriptor(&B[1], 4),
                                    Descriptor(&B[2], 4)};
  FemeDescriptor OutD = Descriptor(Output + 1, 20);
  FemeDescriptor DynD = Descriptor(&Dynamic, 4);
  BoundResourceBinding Bindings[] = {
      {4, 7, BD, BoundResourceNamespace::UAV},
      {0, 9, ArrayRef(&OutD, 1), BoundResourceNamespace::UAV},
      {3, 7, AD, BoundResourceNamespace::UAV}};
  DispatchResources Resources;
  Resources.BoundResources = Bindings;
  Resources.ResourceHeap = ArrayRef(&DynD, 1);
  auto Prepared = PreparedDispatch::createChecked(Info, Resources, {1, 1, 1});
  ASSERT_THAT_EXPECTED(Prepared, Succeeded());
  ASSERT_THAT_ERROR((*Stage)->invokeGroup(*Prepared, {0, 0, 0}, {}),
                    Succeeded());
  EXPECT_EQ(ArrayRef(Output),
            ArrayRef<int32_t>({-99, 1011, 1022, 1030, 1000, 1000, -99}));
  Bindings[0].Descriptors = {};
  Bindings[2].Descriptors = ArrayRef(AD).take_front(1);
  auto Resized = PreparedDispatch::createChecked(Info, Resources, {1, 1, 1});
  ASSERT_THAT_EXPECTED(Resized, Succeeded());
  ASSERT_THAT_ERROR((*Stage)->invokeGroup(*Resized, {0, 0, 0}, {}),
                    Succeeded());
  EXPECT_EQ(ArrayRef(Output),
            ArrayRef<int32_t>({-99, 1001, 1000, 1000, 1000, 1000, -99}));
  auto Wrong = PreparedDispatch::create(ResourceInfo{}, {}, {1, 1, 1});
  EXPECT_THAT_ERROR((*Stage)->invokeGroup(Wrong, {0, 0, 0}, {}),
                    FailedWithMessage(testing::HasSubstr("wrong extent")));
}

TEST(CompiledStageTest, RuntimeBindingsResolveImageAndSamplerExtents) {
  auto IR = R"(
    define void @main() #0 {
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %tex = call target("dx.Texture", <4 x float>, 0, 0, 0, 2)
        @llvm.dx.resource.handlefrombinding.img(
          i32 1, i32 0, i32 -1, i32 %tid, ptr null)
      %sampler = call target("dx.Sampler", 0)
        @llvm.dx.resource.handlefrombinding.samp(
          i32 2, i32 0, i32 -1, i32 %tid, ptr null)
      %sample = call <4 x float> @llvm.dx.resource.samplelevel.img(
        target("dx.Texture", <4 x float>, 0, 0, 0, 2) %tex,
        target("dx.Sampler", 0) %sampler,
        <2 x float> <float 0.5, float 0.5>, float 0.0,
        <2 x i32> zeroinitializer)
      %value = extractelement <4 x float> %sample, i32 0
      %bits = bitcast float %value to i32
      %out = call target("dx.RawBuffer", i8, 1, 0)
        @llvm.dx.resource.handlefrombinding.out(
          i32 0, i32 9, i32 1, i32 0, ptr null)
      %offset = mul i32 %tid, 4
      call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %out, i32 %offset, i32 poison, i32 %bits)
      ret void
    }
    declare i32 @llvm.dx.thread.id(i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 2)
      @llvm.dx.resource.handlefrombinding.img(i32, i32, i32, i32, ptr)
    declare target("dx.Sampler", 0)
      @llvm.dx.resource.handlefrombinding.samp(i32, i32, i32, i32, ptr)
    declare target("dx.RawBuffer", i8, 1, 0)
      @llvm.dx.resource.handlefrombinding.out(i32, i32, i32, i32, ptr)
    declare <4 x float> @llvm.dx.resource.samplelevel.img(
      target("dx.Texture", <4 x float>, 0, 0, 0, 2),
      target("dx.Sampler", 0), <2 x float>, float, <2 x i32>)
    declare void @llvm.dx.resource.store.rawbuffer.i32(
      target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="5,1,1" }
  )";
  Context Ctx;
  auto Stage = compile(Ctx, 4, false, IR, true);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  float A[] = {1, 9}, B[] = {10, 30};
  float Output[] = {-99, -1, -1, -1, -1, -1, -99};
  FemeImageSubresourceLayout Layout{0, 8, 8, 0};
  auto Image = [&Layout](float *Data) {
    FemeImageDescriptor D{};
    D.Data = Data;
    D.SizeInBytes = 8;
    D.Dimension = uint32_t(ImageDimension::Texture2D);
    D.Format = uint32_t(ResourceFormat::R32_FLOAT);
    D.Width = 2;
    D.Height = D.Depth = D.MipLevels = D.ArrayLayers = D.PlaneCount =
        D.SampleCount = 1;
    D.Flags = FEME_IMAGE_SAMPLED;
    D.MipLayouts = &Layout;
    D.MipLayoutCount = 1;
    return D;
  };
  FemeImageDescriptor Images[] = {Image(A), Image(B)};
  FemeImageDescriptor DynamicImage = Image(B);
  FemeSamplerDescriptor Samplers[2]{};
  for (auto &Sampler : Samplers)
    Sampler.AddressU = Sampler.AddressV = Sampler.AddressW =
        uint32_t(SamplerAddressMode::ClampToEdge);
  Samplers[1].MinFilter = Samplers[1].MagFilter =
      uint32_t(SamplerFilter::Linear);
  FemeSamplerDescriptor DynamicSampler = Samplers[1];
  FemeDescriptor Out{};
  Out.Data = Output + 1;
  Out.SizeInBytes = 20;
  Out.Kind = uint32_t(ResourceKind::Raw);
  Out.Flags = FEME_DESCRIPTOR_UAV;
  const BoundResourceBinding BufferBinding{0, 9, ArrayRef(&Out, 1),
                                           BoundResourceNamespace::UAV};
  const BoundImageBinding ImageBinding{1, 0, Images,
                                       BoundResourceNamespace::SRV};
  BoundSamplerBinding SamplerBinding{2, 0, Samplers};
  DispatchResources Resources;
  Resources.BoundResources = ArrayRef(&BufferBinding, 1);
  Resources.BoundImages = ArrayRef(&ImageBinding, 1);
  Resources.BoundSamplers = ArrayRef(&SamplerBinding, 1);
  Resources.ImageHeap = ArrayRef(&DynamicImage, 1);
  Resources.SamplerHeap = ArrayRef(&DynamicSampler, 1);
  auto Prepared = PreparedDispatch::createChecked((*Stage)->getResourceInfo(),
                                                  Resources, {1, 1, 1});
  ASSERT_THAT_EXPECTED(Prepared, Succeeded());
  ASSERT_THAT_ERROR((*Stage)->invokeGroup(*Prepared, {0, 0, 0}, {}),
                    Succeeded());
  EXPECT_EQ(ArrayRef(Output), ArrayRef<float>({-99, 9, 20, 0, 0, 0, -99}));
  SamplerBinding.Descriptors = ArrayRef(Samplers).take_front(1);
  auto Resized = PreparedDispatch::createChecked((*Stage)->getResourceInfo(),
                                                 Resources, {1, 1, 1});
  ASSERT_THAT_EXPECTED(Resized, Succeeded());
  ASSERT_THAT_ERROR((*Stage)->invokeGroup(*Resized, {0, 0, 0}, {}),
                    Succeeded());
  // Out-of-range samplers retain the runtime's default nearest filtering.
  EXPECT_EQ(ArrayRef(Output), ArrayRef<float>({-99, 9, 30, 0, 0, 0, -99}));

  auto GuardedStage = compile(Ctx, 4, true, IR, true);
  ASSERT_THAT_EXPECTED(GuardedStage, Succeeded());
  DescriptorPolicy Policy;
  FemeExecutionGuard Guard{CooperativePolicy::validate,
                           CooperativePolicy::record, &Policy,
                           DescriptorPolicy::validateDescriptor};
  Resources.ExecutionGuard = &Guard;
  auto Guarded = PreparedDispatch::createChecked(
      (*GuardedStage)->getResourceInfo(), Resources, {1, 1, 1});
  ASSERT_THAT_EXPECTED(Guarded, Succeeded());
  ASSERT_THAT_ERROR((*GuardedStage)->invokeGroup(*Guarded, {0, 0, 0}, {}),
                    Succeeded());
  EXPECT_EQ(ArrayRef(Output), ArrayRef<float>({-99, 9, 30, 0, 0, 0, -99}));
  EXPECT_EQ(Policy.Accesses[0][0], 5u);
  EXPECT_EQ(Policy.Accesses[1][0], 0u);
  EXPECT_EQ(Policy.Accesses[1][1], 1u);
  EXPECT_EQ(Policy.Accesses[1][2], 1u);
  EXPECT_EQ(Policy.Accesses[2][0], 0u);
  EXPECT_EQ(Policy.Accesses[2][1], 1u);
  for (uint32_t Class : {1u, 2u}) {
    Policy = DescriptorPolicy{};
    Policy.RejectClass = Class;
    Policy.RejectIndex = 1;
    std::fill(Output + 1, Output + 6, -1.0f);
    ASSERT_THAT_ERROR((*GuardedStage)->invokeGroup(*Guarded, {0, 0, 0}, {}),
                      Succeeded());
    EXPECT_EQ(ArrayRef(Output),
              ArrayRef<float>({-99, -1, -1, -1, -1, -1, -99}));
    EXPECT_EQ(Policy.Failure, -11);
    EXPECT_EQ(Policy.Recorded, 1u);
    EXPECT_EQ(Policy.Accesses[2][1], Class == 2 ? 1u : 0u);
  }
}

TEST(CompiledStageTest, RuntimeBindingsRejectInvalidFlagsAndReference) {
  for (unsigned Flag : {2u, 1u}) {
    Context Ctx;
    SMDiagnostic Err;
    auto M = parseAssemblyString(ShaderIR, Err, Ctx.getLLVMContext());
    ASSERT_TRUE(M) << Err.getMessage().str();
    M->addModuleFlag(llvm::Module::Warning, "feme.cpu.unbounded_bindings",
                     Flag);
    JITOptions Opts;
    Opts.Reference = Flag == 1;
    EXPECT_THAT_EXPECTED(
        CompiledStage::create(Ctx, feme::Module::fromLLVMIR(std::move(M)),
                              Opts),
        FailedWithMessage(testing::HasSubstr(Flag == 1 ? "non-reference compute"
                                                       : "module flag")));
  }
  Context Ctx;
  SMDiagnostic Err;
  auto M = parseAssemblyString(ShaderIR, Err, Ctx.getLLVMContext());
  ASSERT_TRUE(M) << Err.getMessage().str();
  M->addModuleFlag(llvm::Module::Warning, "feme.cpu.unbounded_bindings", 1);
  StageCompileOptions Opts;
  // Graphics stages read bound ranges from FemeShaderResources; mesh stages
  // have no range table.
  Opts.Stage = ShaderStage::Mesh;
  EXPECT_THAT_EXPECTED(
      CompiledStage::create(Ctx, feme::Module::fromLLVMIR(std::move(M)), Opts),
      FailedWithMessage(testing::HasSubstr("non-reference compute")));
  EXPECT_THAT_EXPECTED(compile(Ctx, 4, false, R"(
    @feme.cpu.bound.index = alias i32 (i32, i32), ptr @resolver
    define i32 @resolver(i32 %x, i32 %y) { ret i32 %x }
    define void @main() #0 {
      %h = call target("dx.RawBuffer", i8, 1, 0)
        @llvm.dx.resource.handlefrombinding(
          i32 0, i32 0, i32 -1, i32 0, ptr null)
      call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %h, i32 0, i32 poison, i32 1)
      ret void
    }
    declare target("dx.RawBuffer", i8, 1, 0)
      @llvm.dx.resource.handlefrombinding(i32, i32, i32, i32, ptr)
    declare void @llvm.dx.resource.store.rawbuffer.i32(
      target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="1,1,1" }
  )",
                               true),
                       Failed());
}

TEST(CompiledStageTest, CooperativeExecutionStopsResourceFreeInfiniteLoop) {
  Context Ctx;
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    define void @main() #0 {
    entry:
      %gid = call i32 @llvm.dx.group.id(i32 0)
      %forever = icmp eq i32 %gid, 0
      br label %spin
    spin:
      br i1 %forever, label %spin, label %after
    after:
      ret void
    }
    declare i32 @llvm.dx.group.id(i32)
    attributes #0 = {
      memory(none) "hlsl.shader"="compute" "hlsl.numthreads"="5,1,1"
    }
  )",
                               Err, Ctx.getLLVMContext());
  ASSERT_TRUE(M) << Err.getMessage().str();
  M->addModuleFlag(llvm::Module::Warning, "feme.cpu.cooperative_execution", 1);
  StageCompileOptions Opts;
  Opts.Stage = ShaderStage::Compute;
  auto Stage =
      CompiledStage::create(Ctx, feme::Module::fromLLVMIR(std::move(M)), Opts);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  CooperativePolicy Policy;
  FemeExecutionGuard Guard{CooperativePolicy::validate,
                           CooperativePolicy::record, &Policy};
  DispatchResources Resources;
  Resources.ExecutionGuard = &Guard;
  auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                           Resources, {1, 1, 1});
  ASSERT_THAT_ERROR((*Stage)->invokeGroup(Prepared, {0, 0, 0}, {}),
                    Succeeded());
  EXPECT_EQ(Policy.Calls, 64u);
  EXPECT_EQ(Policy.Failure, -7);
  EXPECT_EQ(Policy.Recorded, 1u);
}

TEST(CompiledStageTest, CooperativeExecutionStopsUnconditionalSelfLoop) {
  Context Ctx;
  auto Stage = compile(Ctx, 4, true, R"(
    define void @main() #0 {
    entry:
      br label %spin
    spin:
      br label %spin
    }
    attributes #0 = {
      noreturn memory(none) "hlsl.shader"="compute" "hlsl.numthreads"="5,1,1"
    }
  )");
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  CooperativePolicy Policy;
  FemeExecutionGuard Guard{CooperativePolicy::validate,
                           CooperativePolicy::record, &Policy};
  DispatchResources Resources;
  Resources.ExecutionGuard = &Guard;
  auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                           Resources, {1, 1, 1});
  ASSERT_THAT_ERROR((*Stage)->invokeGroup(Prepared, {0, 0, 0}, {}),
                    Succeeded());
  EXPECT_EQ(Policy.Calls, 64u);
  EXPECT_EQ(Policy.Failure, -7);
  EXPECT_EQ(Policy.Recorded, 1u);
}

TEST(CompiledStageTest, CooperativeExecutionValidatesOptInAndCallbacks) {
  for (bool Cooperative : {false, true}) {
    Context Ctx;
    auto Stage = compile(Ctx, 4, Cooperative);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    CooperativePolicy Policy;
    FemeExecutionGuard Guard{CooperativePolicy::validate,
                             CooperativePolicy::record, &Policy};
    DispatchResources Resources;
    Resources.ExecutionGuard = &Guard;
    auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                             Resources, {1, 1, 1});
    if (!Cooperative) {
      EXPECT_THAT_ERROR((*Stage)->invokeGroup(Prepared, {0, 0, 0}, {}),
                        Failed());
      EXPECT_EQ(Policy.Calls, 0u);
      continue;
    }
    Guard.Validate = nullptr;
    EXPECT_THAT_ERROR((*Stage)->invokeGroup(Prepared, {0, 0, 0}, {}), Failed());
    Guard.Validate = CooperativePolicy::validate;
    Guard.RecordFailure = nullptr;
    EXPECT_THAT_ERROR((*Stage)->invokeGroup(Prepared, {0, 0, 0}, {}), Failed());
    EXPECT_EQ(Policy.Calls, 0u);
  }
}

TEST(CompiledStageTest, CooperativeExecutionRejectsInvalidFlagsAndReference) {
  for (unsigned Case = 0; Case != 3; ++Case) {
    Context Ctx;
    SMDiagnostic Err;
    auto M = parseAssemblyString(ShaderIR, Err, Ctx.getLLVMContext());
    ASSERT_TRUE(M) << Err.getMessage().str();
    if (Case == 0)
      M->addModuleFlag(llvm::Module::Warning, "feme.cpu.cooperative_execution",
                       2);
    else if (Case == 1)
      M->addModuleFlag(llvm::Module::Warning, "feme.cpu.cooperative_execution",
                       MDString::get(Ctx.getLLVMContext(), "invalid"));
    else
      M->addModuleFlag(llvm::Module::Warning, "feme.cpu.cooperative_execution",
                       1);
    JITOptions Opts;
    Opts.Reference = Case == 2;
    auto Stage = CompiledStage::create(
        Ctx, feme::Module::fromLLVMIR(std::move(M)), Opts);
    EXPECT_THAT_EXPECTED(Stage, Failed());
  }
}

TEST(CompiledStageTest, UnreadExplicitContractSurvivesBothBackends) {
  for (bool HasHeap : {false, true})
    for (bool Reference : {false, true}) {
      Context Ctx;
      SMDiagnostic Err;
      auto M = parseAssemblyString(HasHeap ? ShaderIR : R"(
            define void @main() #0 { ret void }
            attributes #0 = {
              "hlsl.shader"="compute" "hlsl.numthreads"="1,1,1"
            }
          )",
                                   Err, Ctx.getLLVMContext());
      ASSERT_TRUE(M) << Err.getMessage().str();
      auto Word = [&](uint32_t Value) {
        return ConstantAsMetadata::get(
            ConstantInt::get(Type::getInt32Ty(Ctx.getLLVMContext()), Value));
      };
      M->getFunction("main")->setMetadata(
          "feme.cpu.rootconstantbinding",
          MDNode::get(Ctx.getLLVMContext(), {Word(7), Word(3), Word(32)}));
      JITOptions Opts;
      Opts.WaveSize = 4;
      Opts.Reference = Reference;
      auto Stage = CompiledStage::create(
          Ctx, feme::Module::fromLLVMIR(std::move(M)), Opts);
      ASSERT_THAT_EXPECTED(Stage, Succeeded());
      const auto &Info = (*Stage)->getResourceInfo();
      EXPECT_EQ(Info.RootConstantSize, 32u);
      EXPECT_EQ(Info.RootConstantSpace, 7u);
      EXPECT_EQ(Info.RootConstantRegister, 3u);
      auto Artifact = (*Stage)->getArtifactInfo();
      EXPECT_EQ(Artifact.RootConstantSize, 32u);
      EXPECT_EQ(Artifact.RootConstantSpace, 7u);
      EXPECT_EQ(Artifact.RootConstantRegister, 3u);
    }
}

TEST(CompiledStageTest, InvokeGroupRunsExactlyOneGroup) {
  Context Ctx;
  Expected<std::unique_ptr<CompiledStage>> Stage = compile(Ctx);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());

  EXPECT_EQ((*Stage)->getGroupSize(), (std::array<uint32_t, 3>{1, 1, 1}));

  std::vector<int32_t> Buffer(4, -1);
  FemeDescriptor Desc{};
  Desc.Data = Buffer.data();
  Desc.SizeInBytes = Buffer.size() * sizeof(int32_t);
  Desc.Kind = static_cast<uint32_t>(ResourceKind::Raw);
  Desc.Flags = FEME_DESCRIPTOR_UAV;

  DispatchResources Resources;
  Resources.ResourceHeap = ArrayRef<FemeDescriptor>(&Desc, 1);
  PreparedDispatch Prepared = PreparedDispatch::create(
      (*Stage)->getResourceInfo(), Resources, {4, 1, 1});

  ASSERT_THAT_ERROR(
      (*Stage)->invokeGroup(Prepared, {2, 0, 0}, /*GroupShared=*/{}),
      Succeeded());

  // Only group 2's own slot was written; the dispatch's other groups were
  // never invoked, since this test calls `invokeGroup` directly rather than
  // looping over `GroupCount` the way `JITEngine::dispatch` does.
  EXPECT_EQ(Buffer, (std::vector<int32_t>{-1, -1, 2, -1}));
}

TEST(CompiledStageTest, ConcurrentInvokeGroupCallsAreSafeForIndependentGroups) {
  Context Ctx;
  Expected<std::unique_ptr<CompiledStage>> Stage = compile(Ctx);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());

  constexpr uint32_t NumGroups = 64;
  std::vector<int32_t> Buffer(NumGroups, -1);
  FemeDescriptor Desc{};
  Desc.Data = Buffer.data();
  Desc.SizeInBytes = Buffer.size() * sizeof(int32_t);
  Desc.Kind = static_cast<uint32_t>(ResourceKind::Raw);
  Desc.Flags = FEME_DESCRIPTOR_UAV;

  DispatchResources Resources;
  Resources.ResourceHeap = ArrayRef<FemeDescriptor>(&Desc, 1);
  PreparedDispatch Prepared = PreparedDispatch::create(
      (*Stage)->getResourceInfo(), Resources, {NumGroups, 1, 1});

  // Every group writes its own, disjoint slot, so running them from several
  // threads at once needs no synchronization beyond joining -- exactly the
  // property `JITEngine::dispatch` relies on to hand groups to a worker
  // pool (see JITEngine.cpp).
  std::vector<std::thread> Threads;
  for (uint32_t T = 0; T != 8; ++T)
    Threads.emplace_back([&, T] {
      for (uint32_t X = T; X < NumGroups; X += 8)
        cantFail((*Stage)->invokeGroup(Prepared, {X, 0, 0},
                                       /*GroupShared=*/{}));
    });
  for (std::thread &T : Threads)
    T.join();

  std::vector<int32_t> Expected(NumGroups);
  for (uint32_t X = 0; X != NumGroups; ++X)
    Expected[X] = static_cast<int32_t>(X);
  EXPECT_EQ(Buffer, Expected);
}

TEST(CompiledStageTest, GetArtifactInfoReflectsResolvedExecutionShape) {
  Context Ctx;
  Expected<std::unique_ptr<CompiledStage>> Stage = compile(Ctx, /*WaveSize=*/8);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());

  StageArtifactInfo Artifact = (*Stage)->getArtifactInfo();
  EXPECT_EQ(Artifact.Stage, feme::ShaderStage::Compute);
  EXPECT_EQ(Artifact.WaveSize, 8u);
  EXPECT_EQ(Artifact.GroupSize[0], 1u);
  EXPECT_EQ(Artifact.GroupSize[1], 1u);
  EXPECT_EQ(Artifact.GroupSize[2], 1u);
  // `ShaderIR` declares no `addrspace(3)` global.
  EXPECT_EQ(Artifact.GroupSharedSize, 0u);
}

TEST(CompiledStageTest,
     ConcurrentCompilationAndRepeatedExecutionOutliveContexts) {
  constexpr unsigned StageCount = 2;
  constexpr unsigned RepeatCount = 3;
  std::array<std::unique_ptr<CompiledStage>, StageCount> Stages;
  std::array<std::string, StageCount> Errors;
  std::array<std::thread, StageCount> Threads;
  for (unsigned I = 0; I != StageCount; ++I)
    Threads[I] = std::thread([&, I] {
      Context Ctx;
      auto Stage = compile(Ctx, I == 0 ? 4 : 8);
      if (!Stage) {
        Errors[I] = toString(Stage.takeError());
        return;
      }
      Stages[I] = std::move(*Stage);
    });
  for (auto &Thread : Threads)
    Thread.join();
  for (unsigned I = 0; I != StageCount; ++I) {
    ASSERT_TRUE(Errors[I].empty()) << Errors[I];
    ASSERT_NE(Stages[I], nullptr);
    EXPECT_EQ(Stages[I]->getWaveSize(), I == 0 ? 4u : 8u);
  }

  std::array<std::array<std::vector<int32_t>, RepeatCount>, StageCount>
      Snapshots;
  for (unsigned I = 0; I != StageCount; ++I)
    Threads[I] = std::thread([&, I] {
      std::vector<int32_t> Buffer(6);
      FemeDescriptor Desc{};
      Desc.Data = Buffer.data() + 1;
      Desc.SizeInBytes = 4 * sizeof(int32_t);
      Desc.Kind = static_cast<uint32_t>(ResourceKind::Raw);
      Desc.Flags = FEME_DESCRIPTOR_UAV;
      DispatchResources Resources;
      Resources.ResourceHeap = ArrayRef<FemeDescriptor>(&Desc, 1);
      PreparedDispatch Prepared = PreparedDispatch::create(
          Stages[I]->getResourceInfo(), Resources, {4, 1, 1});
      for (unsigned Repeat = 0; Repeat != RepeatCount; ++Repeat) {
        std::fill(Buffer.begin(), Buffer.end(),
                  -static_cast<int32_t>(Repeat) - 1);
        for (uint32_t Group = 0; Group != 4; ++Group)
          if (Error E = Stages[I]->invokeGroup(Prepared, {Group, 0, 0}, {})) {
            Errors[I] = toString(std::move(E));
            return;
          }
        Snapshots[I][Repeat] = Buffer;
      }
    });
  for (auto &Thread : Threads)
    Thread.join();
  for (unsigned I = 0; I != StageCount; ++I) {
    ASSERT_TRUE(Errors[I].empty()) << Errors[I];
    for (unsigned Repeat = 0; Repeat != RepeatCount; ++Repeat) {
      int32_t Guard = -static_cast<int32_t>(Repeat) - 1;
      EXPECT_EQ(Snapshots[I][Repeat],
                (std::vector<int32_t>{Guard, 0, 1, 2, 3, Guard}));
    }
  }
}

constexpr char GroupSharedShaderIR[] = R"(
  @tile = addrspace(3) global [4 x i32] zeroinitializer, align 16

  define void @main() #0 {
    ret void
  }
  attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="1,1,1" }
)";

TEST(CompiledStageTest, GetArtifactInfoReportsGroupSharedRequirements) {
  Context Ctx;
  SMDiagnostic Err;
  auto LLVMMod =
      parseAssemblyString(GroupSharedShaderIR, Err, Ctx.getLLVMContext());
  ASSERT_TRUE(LLVMMod) << Err.getMessage().str();

  feme::Module Mod = feme::Module::fromLLVMIR(std::move(LLVMMod));
  JITOptions Opts;
  Expected<std::unique_ptr<CompiledStage>> Stage =
      CompiledStage::create(Ctx, std::move(Mod), Opts);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());

  StageArtifactInfo Artifact = (*Stage)->getArtifactInfo();
  EXPECT_EQ(Artifact.GroupSharedSize, 16u);
  EXPECT_EQ(Artifact.GroupSharedAlign, 16u);
}

// Mirrors the SPIR-V execution model's own triple-derived `DataLayout`
// (`SPIRVToLLVMTranslator`'s, e.g. for the "vulkan" environment) that a real
// module still carries at this point (roadmap H82's `clearHostAgnosticMetadata`
// deliberately leaves it untouched until `feme::cpu::runPipeline`'s own
// `CanonicalizeStagePass` finishes) -- unlike `GroupSharedShaderIR` above,
// whose default (empty) `DataLayout` happens to already agree with most real
// hosts for a 16-byte-aligned `i32` array. This one gives no explicit
// `align` for `@tile` (a `[4 x i8]`, so its layout-derived preferred
// alignment differs between this `DataLayout` and a real host one) to
// exercise `getGroupSharedRequirements`'s own `DataLayout`-dependent
// alignment computation.
constexpr char GroupSharedSPIRVLayoutShaderIR[] = R"(
  target datalayout = "e-ve-i64:64-n8:16:32:64-G10"

  @tile = addrspace(3) global [4 x i8] zeroinitializer

  define void @main() #0 {
    ret void
  }
  attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="1,1,1" }
)";

// Regression test for roadmap H82's own datalayout-ordering bug class,
// found latent in `CompiledStage::createStage`'s own
// `getGroupSharedRequirements` call: it ran on the module's
// still-SPIR-V-triple-derived `DataLayout` (needed, unmodified, by
// `CanonicalizeStagePass` inside `runPipeline`, which had not yet run),
// rather than the real host `DataLayout` the same `groupshared` globals get
// relaid-out against later (`SIMDizePass`/`EntryWrapperPass`, both
// downstream of `runPipeline`'s own host-layout substitution) -- sizing/
// aligning the host-side scratch allocation
// (`StageArtifactInfo::GroupSharedAlign`) against the wrong layout.
TEST(CompiledStageTest,
     GetArtifactInfoUsesHostDataLayoutForGroupSharedAlignment) {
  Context Ctx;
  SMDiagnostic Err;
  auto LLVMMod = parseAssemblyString(GroupSharedSPIRVLayoutShaderIR, Err,
                                     Ctx.getLLVMContext());
  ASSERT_TRUE(LLVMMod) << Err.getMessage().str();

  feme::Module Mod = feme::Module::fromLLVMIR(std::move(LLVMMod));
  JITOptions Opts;
  Expected<std::unique_ptr<CompiledStage>> Stage =
      CompiledStage::create(Ctx, std::move(Mod), Opts);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());

  Expected<DataLayout> HostDL = getHostDataLayout();
  ASSERT_THAT_EXPECTED(HostDL, Succeeded());
  unsigned ExpectedAlign =
      HostDL->getPrefTypeAlign(Type::getInt8Ty(Ctx.getLLVMContext())).value();

  StageArtifactInfo Artifact = (*Stage)->getArtifactInfo();
  EXPECT_EQ(Artifact.GroupSharedSize, 4u);
  EXPECT_EQ(Artifact.GroupSharedAlign, ExpectedAlign);
}

// A uniform loop with a group-sync barrier in its body -- the
// `feme::cpu::EntryWrapperPass` "LoopShape" path (`buildWrapperForLoop`),
// which (unlike the no-barrier and straight-line-barrier paths) always
// erases the original wave-body function once wrapped, since none of its
// own outlined prefix/body/suffix regions are obligated to keep that
// function's identity.
constexpr char LoopWithBarrierShaderIR[] = R"(
  @shared = internal addrspace(3) global [4 x i32] undef
  define void @main() #0 {
  entry:
    br label %header
  header:
    %i = phi i32 [ 0, %entry ], [ %i.next, %flow ]
    %cmp = icmp ult i32 %i, 4
    br i1 %cmp, label %flow, label %after
  flow:
    %ptr = getelementptr inbounds [4 x i32], ptr addrspace(3) @shared, i32 0, i32 %i
    store i32 %i, ptr addrspace(3) %ptr
    call void @llvm.dx.group.memory.barrier.with.group.sync()
    %i.next = add i32 %i, 1
    br label %header
  after:
    %h = call target("dx.RawBuffer", i8, 1, 0)
        @llvm.dx.resource.handlefromheap(i32 0)
    %ptr3 = getelementptr inbounds [4 x i32], ptr addrspace(3) @shared, i32 0, i32 3
    %val = load i32, ptr addrspace(3) %ptr3
    call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %h, i32 0, i32 poison, i32 %val)
    ret void
  }
  declare target("dx.RawBuffer", i8, 1, 0)
      @llvm.dx.resource.handlefromheap(i32)
  declare void @llvm.dx.resource.store.rawbuffer.i32(
      target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
  declare void @llvm.dx.group.memory.barrier.with.group.sync()
  attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }
)";

// Regression test for a `CompiledStage::createStage` bug found while
// implementing roadmap H155: `GroupSize` (and, before this fix, an
// outright "entry point 'main' did not survive the CPU pipeline" error)
// used to be read from a post-pipeline `Mod.getFunction(EntryName)`
// lookup, which silently assumed a function literally named `EntryName`
// always survives `feme::cpu::EntryWrapperPass`. That only holds for its
// no-barrier and straight-line-barrier paths; its `LoopShape`/
// `BranchShape` paths always erase the original function once wrapped
// (see `LoopWithBarrierShaderIR`'s own comment above), so this exact
// shape used to fail `CompiledStage::create` outright even though
// `EntryWrapperPass` itself wrapped it correctly -- this masked every
// otherwise-fixed loop-with-barrier case in the H124e/H124e(a)/H155
// roadmap bucket behind a completely unrelated failure one layer up the
// stack. `GroupSize` is now read from the entry point before the
// pipeline runs, matching how `SideEffectFlags`/`Signature` already do.
TEST(CompiledStageTest, LoopWithBarrierSurvivesCompiledStageCreation) {
  Context Ctx;
  SMDiagnostic Err;
  auto LLVMMod =
      parseAssemblyString(LoopWithBarrierShaderIR, Err, Ctx.getLLVMContext());
  ASSERT_TRUE(LLVMMod) << Err.getMessage().str();
  feme::Module Mod = feme::Module::fromLLVMIR(std::move(LLVMMod));
  StageCompileOptions Opts;
  Opts.Stage = ShaderStage::Compute;
  Opts.WaveSize = 4;
  Expected<std::unique_ptr<CompiledStage>> Stage =
      CompiledStage::create(Ctx, std::move(Mod), Opts);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());

  EXPECT_EQ((*Stage)->getGroupSize(), (std::array<uint32_t, 3>{4, 1, 1}));

  std::vector<int32_t> Buffer(1, -1);
  FemeDescriptor Desc{};
  Desc.Data = Buffer.data();
  Desc.SizeInBytes = Buffer.size() * sizeof(int32_t);
  Desc.Kind = static_cast<uint32_t>(ResourceKind::Raw);
  Desc.Flags = FEME_DESCRIPTOR_UAV;

  DispatchResources Resources;
  Resources.ResourceHeap = ArrayRef<FemeDescriptor>(&Desc, 1);
  PreparedDispatch Prepared = PreparedDispatch::create(
      (*Stage)->getResourceInfo(), Resources, {1, 1, 1});

  ASSERT_THAT_ERROR(
      (*Stage)->invokeGroup(Prepared, {0, 0, 0}, /*GroupShared=*/{}),
      Succeeded());
  // The loop stores each of `I`'s 4 iterations (`0`..`3`) into `@shared`
  // at its own index, so index 3's own final value is `3`.
  EXPECT_EQ(Buffer[0], 3);
}

TEST(CompiledStageTest, InactiveIntegerDivisionDoesNotPoisonOtherLanes) {
  constexpr char IR[] = R"(
    define void @main() #0 {
    entry:
      %h = call target("dx.RawBuffer", i8, 1, 0)
          @llvm.dx.resource.handlefromheap(i32 0)
      %id = call i32 @llvm.dx.thread.id(i32 0)
      %input = mul i32 %id, 8
      %divisor.offset = add i32 %input, 4
      %n = call {i32, i1} @llvm.dx.resource.load.rawbuffer(
          target("dx.RawBuffer", i8, 1, 0) %h, i32 %input, i32 poison)
      %d = call {i32, i1} @llvm.dx.resource.load.rawbuffer(
          target("dx.RawBuffer", i8, 1, 0) %h, i32 %divisor.offset, i32 poison)
      %numerator = extractvalue {i32, i1} %n, 0
      %denominator = extractvalue {i32, i1} %d, 0
      %odd = and i32 %id, 1
      %take = icmp eq i32 %odd, 0
      br i1 %take, label %work, label %skip
    work:
      %value = OPCODE i32 %numerator, %denominator
      br label %done
    skip:
      br label %done
    done:
      %result = phi i32 [%value, %work], [-77, %skip]
      %byte = mul i32 %id, 4
      %output = add i32 %byte, 56
      call void @llvm.dx.resource.store.rawbuffer.i32(
          target("dx.RawBuffer", i8, 1, 0) %h, i32 %output,
          i32 poison, i32 %result)
      ret void
    }
    declare target("dx.RawBuffer", i8, 1, 0)
        @llvm.dx.resource.handlefromheap(i32)
    declare {i32, i1} @llvm.dx.resource.load.rawbuffer(
        target("dx.RawBuffer", i8, 1, 0), i32, i32)
    declare void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="7,1,1" }
  )";
  constexpr std::array<int32_t, 7> Numerators = {21, 17, -23,      INT32_MIN,
                                                 -1, 42, INT32_MIN};
  constexpr std::array<int32_t, 7> Divisors = {3, 0, 4, -1, 5, 0, 1};
  for (StringRef Opcode : {"sdiv", "udiv", "srem", "urem"}) {
    for (unsigned Width : {4u, 8u}) {
      SCOPED_TRACE(Opcode.str() + " width=" + std::to_string(Width));
      Context Ctx;
      std::string Shader = IR;
      Shader.replace(Shader.find("OPCODE"), strlen("OPCODE"), Opcode.str());
      auto Stage = compile(Ctx, Width, false, Shader);
      ASSERT_THAT_EXPECTED(Stage, Succeeded());
      std::array<int32_t, 23> Buffer;
      Buffer.fill(-9);
      for (unsigned I = 0; I != 7; ++I) {
        Buffer[1 + 2 * I] = Numerators[I];
        Buffer[2 + 2 * I] = Divisors[I];
      }
      FemeDescriptor Desc{};
      Desc.Data = Buffer.data() + 1;
      Desc.SizeInBytes = 21 * sizeof(int32_t);
      Desc.Kind = static_cast<uint32_t>(ResourceKind::Raw);
      Desc.Flags = FEME_DESCRIPTOR_UAV;
      DispatchResources Resources;
      Resources.ResourceHeap = {&Desc, 1};
      auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                               Resources, {1, 1, 1});
      ASSERT_THAT_ERROR((*Stage)->invokeGroup(Prepared, {0, 0, 0}, {}),
                        Succeeded());
      EXPECT_EQ(Buffer.front(), -9);
      EXPECT_EQ(Buffer.back(), -9);
      for (unsigned I = 0; I != 7; ++I) {
        uint32_t Expected = static_cast<uint32_t>(-77);
        if (I % 2 == 0) {
          if (Opcode == "sdiv")
            Expected = static_cast<uint32_t>(Numerators[I] / Divisors[I]);
          else if (Opcode == "srem")
            Expected = static_cast<uint32_t>(Numerators[I] % Divisors[I]);
          else if (Opcode == "udiv")
            Expected = static_cast<uint32_t>(Numerators[I]) /
                       static_cast<uint32_t>(Divisors[I]);
          else
            Expected = static_cast<uint32_t>(Numerators[I]) %
                       static_cast<uint32_t>(Divisors[I]);
        }
        EXPECT_EQ(static_cast<uint32_t>(Buffer[15 + I]), Expected);
        EXPECT_EQ(Buffer[1 + 2 * I], Numerators[I]);
        EXPECT_EQ(Buffer[2 + 2 * I], Divisors[I]);
      }
    }
  }
}

TEST(CompiledStageTest, PureChildLoopKeepsMaskedResourceBoundAndAccumulator) {
  constexpr char IR[] = R"(
    define void @main() #0 {
    entry:
      %h = call target("dx.RawBuffer", i8, 1, 0)
          @llvm.dx.resource.handlefromheap(i32 0)
      %id = call i32 @llvm.dx.thread.id(i32 0)
      %limit = add i32 %id, 1
      br label %outer
    outer:
      %i = phi i32 [0, %entry], [%next.i, %inner.done]
      %sum = phi i32 [0, %entry], [%inner.sum, %inner.done]
      %more = icmp ult i32 %i, %limit
      br i1 %more, label %outer.body, label %done
    outer.body:
      %loaded = call {i32, i1} @llvm.dx.resource.load.rawbuffer(
          target("dx.RawBuffer", i8, 1, 0) %h, i32 0, i32 poison)
      %bound = extractvalue {i32, i1} %loaded, 0
      %weight = add i32 %i, 1
      br label %inner
    inner:
      %j = phi i32 [0, %outer.body], [%next.j, %inner.body]
      %inner.sum = phi i32 [%sum, %outer.body], [%next.sum, %inner.body]
      %inner.more = icmp ult i32 %j, %bound
      br i1 %inner.more, label %inner.body, label %inner.done
    inner.body:
      %next.j = add i32 %j, 1
      %term = mul i32 %weight, %next.j
      %next.sum = add i32 %inner.sum, %term
      br label %inner
    inner.done:
      %next.i = add i32 %i, 1
      br label %outer
    done:
      %byte = mul i32 %id, 4
      %offset = add i32 %byte, 4
      call void @llvm.dx.resource.store.rawbuffer.i32(
          target("dx.RawBuffer", i8, 1, 0) %h, i32 %offset, i32 poison, i32 %sum)
      ret void
    }
    declare target("dx.RawBuffer", i8, 1, 0)
        @llvm.dx.resource.handlefromheap(i32)
    declare {i32, i1} @llvm.dx.resource.load.rawbuffer(
        target("dx.RawBuffer", i8, 1, 0), i32, i32)
    declare void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="7,1,1" }
  )";
  for (bool HasBodyExit : {false, true}) {
    SCOPED_TRACE(HasBodyExit);
    Context Ctx;
    std::string LoopIR = IR;
    if (HasBodyExit) {
      auto Replace = [&](StringRef Before, StringRef After) {
        auto Pos = LoopIR.find(Before.str());
        ASSERT_NE(Pos, std::string::npos);
        LoopIR.replace(Pos, Before.size(), After.str());
      };
      Replace("%next.j, %inner.body", "%next.j, %inner.work");
      Replace("%next.sum, %inner.body", "%next.sum, %inner.work");
      Replace("    inner.body:\n",
              "    inner.body:\n"
              "      %stop = icmp uge i32 %j, %id\n"
              "      br i1 %stop, label %inner.done, label %inner.work\n"
              "    inner.work:\n");
    }
    auto Stage = compile(Ctx, 4, false, LoopIR);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    for (int32_t Bound : {0, 1, 3}) {
      std::array<int32_t, 10> Buffer;
      Buffer.fill(-9);
      Buffer[1] = Bound;
      FemeDescriptor Desc{};
      Desc.Data = Buffer.data() + 1;
      Desc.SizeInBytes = 8 * sizeof(int32_t);
      Desc.Kind = static_cast<uint32_t>(ResourceKind::Raw);
      Desc.Flags = FEME_DESCRIPTOR_UAV;
      DispatchResources Resources;
      Resources.ResourceHeap = {&Desc, 1};
      auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                               Resources, {1, 1, 1});
      ASSERT_THAT_ERROR((*Stage)->invokeGroup(Prepared, {0, 0, 0}, {}),
                        Succeeded());
      EXPECT_EQ(Buffer.front(), -9);
      EXPECT_EQ(Buffer.back(), -9);
      EXPECT_EQ(Buffer[1], Bound);
      for (int32_t I = 0; I != 7; ++I) {
        int32_t Count = HasBodyExit ? std::min(Bound, I) : Bound;
        EXPECT_EQ(Buffer[I + 2], Count * (Count + 1) * (I + 1) * (I + 2) / 4);
      }
    }
  }
}

TEST(CompiledStageTest, UniformBranchPreservesNonReturningResourceWrites) {
  constexpr char IR[] = R"(
    define void @main() #0 {
    entry:
      %h = call target("dx.RawBuffer", i8, 1, 0)
          @llvm.dx.resource.handlefromheap(i32 0)
      %loaded = call {i32, i1} @llvm.dx.resource.load.rawbuffer(
          target("dx.RawBuffer", i8, 1, 0) %h, i32 0, i32 poison)
      %flag = extractvalue {i32, i1} %loaded, 0
      %again = icmp ne i32 %flag, 0
      %id = call i32 @llvm.dx.thread.id(i32 0)
      %byte = mul i32 %id, 4
      %offset = add i32 %byte, 4
      br i1 %again, label %spin, label %done
    spin:
      call void @llvm.dx.resource.store.rawbuffer.i32(
          target("dx.RawBuffer", i8, 1, 0) %h, i32 %offset, i32 poison, i32 -1)
      br label %spin
    done:
      %value = add i32 %id, 10
      call void @llvm.dx.resource.store.rawbuffer.i32(
          target("dx.RawBuffer", i8, 1, 0) %h, i32 %offset, i32 poison, i32 %value)
      ret void
    }
    declare target("dx.RawBuffer", i8, 1, 0)
        @llvm.dx.resource.handlefromheap(i32)
    declare {i32, i1} @llvm.dx.resource.load.rawbuffer(
        target("dx.RawBuffer", i8, 1, 0), i32, i32)
    declare void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="7,1,1" }
  )";
  for (bool Cooperative : {false, true}) {
    Context Ctx;
    auto Stage = compile(Ctx, 4, Cooperative, IR);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    for (int32_t Flag = 0; Flag <= int32_t(Cooperative); ++Flag) {
      std::array<int32_t, 10> Buffer;
      Buffer.fill(-9);
      Buffer[1] = Flag;
      FemeDescriptor Desc{};
      Desc.Data = Buffer.data() + 1;
      Desc.SizeInBytes = 8 * sizeof(int32_t);
      Desc.Kind = static_cast<uint32_t>(ResourceKind::Raw);
      Desc.Flags = FEME_DESCRIPTOR_UAV;
      CooperativePolicy Policy;
      FemeExecutionGuard Guard{CooperativePolicy::validate,
                               CooperativePolicy::record, &Policy};
      DispatchResources Resources;
      Resources.ResourceHeap = {&Desc, 1};
      if (Cooperative)
        Resources.ExecutionGuard = &Guard;
      auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                               Resources, {1, 1, 1});
      ASSERT_THAT_ERROR((*Stage)->invokeGroup(Prepared, {0, 0, 0}, {}),
                        Succeeded());
      EXPECT_EQ(Buffer.front(), -9);
      EXPECT_EQ(Buffer.back(), -9);
      EXPECT_EQ(Buffer[1], Flag);
      if (!Flag) {
        for (unsigned I = 0; I != 7; ++I)
          EXPECT_EQ(Buffer[I + 2], int32_t(I + 10));
        EXPECT_EQ(Policy.Failure, 0);
      } else {
        EXPECT_EQ(Policy.Calls, Policy.CancelAt);
        EXPECT_EQ(Policy.Failure, -7);
        EXPECT_EQ(Policy.Recorded, 1u);
        EXPECT_EQ(Buffer[2], -1);
        for (unsigned I = 0; I != 7; ++I)
          EXPECT_TRUE(Buffer[I + 2] == -1 || Buffer[I + 2] == -9);
      }
    }
  }
}

TEST(CompiledStageTest, CooperativeExecutionStopsUniformBarrierLoop) {
  Context Ctx;
  SMDiagnostic Err;
  std::string IR = LoopWithBarrierShaderIR;
  auto Replace = [&](StringRef Before, StringRef After) {
    auto Pos = IR.find(Before.str());
    ASSERT_NE(Pos, std::string::npos);
    IR.replace(Pos, Before.size(), After.str());
  };
  Replace("icmp ult i32 %i, 4", "icmp ult i32 %i, -2");
  Replace("flow:\n", "flow:\n    %slot = urem i32 %i, 4\n");
  Replace("i32 0, i32 %i\n", "i32 0, i32 %slot\n");
  Replace("\"hlsl.numthreads\"=\"4,1,1\"", "\"hlsl.numthreads\"=\"5,1,1\"");
  auto M = parseAssemblyString(IR, Err, Ctx.getLLVMContext());
  ASSERT_TRUE(M) << Err.getMessage().str();
  M->addModuleFlag(llvm::Module::Warning, "feme.cpu.cooperative_execution", 1);
  StageCompileOptions Opts;
  Opts.Stage = ShaderStage::Compute;
  auto Stage =
      CompiledStage::create(Ctx, feme::Module::fromLLVMIR(std::move(M)), Opts);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  CooperativePolicy Policy;
  FemeExecutionGuard Guard{CooperativePolicy::validate,
                           CooperativePolicy::record, &Policy};
  std::array<int32_t, 3> Buffer{-1, -1, -1};
  FemeDescriptor Desc{};
  Desc.Data = Buffer.data() + 1;
  Desc.SizeInBytes = sizeof(int32_t);
  Desc.Kind = static_cast<uint32_t>(ResourceKind::Raw);
  Desc.Flags = FEME_DESCRIPTOR_UAV;
  DispatchResources Resources;
  Resources.ResourceHeap = {&Desc, 1};
  Resources.ExecutionGuard = &Guard;
  auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                           Resources, {1, 1, 1});
  ASSERT_THAT_ERROR((*Stage)->invokeGroup(Prepared, {0, 0, 0}, {}),
                    Succeeded());
  EXPECT_EQ(Policy.Calls, 64u);
  EXPECT_EQ(Policy.Failure, -7);
  EXPECT_EQ(Policy.Recorded, 1u);
  EXPECT_EQ(Buffer, (std::array<int32_t, 3>{-1, -1, -1}));
}

constexpr char VertexShaderIR[] = R"(
  define void @vs_main() #0 {
    %in = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %vid = call i32 @feme.stage.input.load.i32(i32 1, i32 0, i32 0, i32 0)
    %vidf = uitofp i32 %vid to float
    %sum = fadd float %in, %vidf
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %sum, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare i32 @feme.stage.input.load.i32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="vertex" }
)";

constexpr char FragmentShaderIR[] = R"(
  define void @ps_main() #0 {
    %in = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %dx = call float @feme.stage.derivative.x.fine.f32(float %in)
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %dx, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare float @feme.stage.derivative.x.fine.f32(float)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="fragment" }
)";

// Each control point reads its own `OutputControlPointID`-indexed input
// attribute and doubles it -- the common per-control-point-independent
// shape `feme::cpu::HullWrapperPass` supports (see HullWrapper.cpp).
constexpr char HullShaderIR[] = R"(
  define void @hs_main() #0 {
    %id = call i32 @feme.stage.input.load.i32(i32 1, i32 0, i32 0, i32 0)
    %in = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 %id)
    %doubled = fmul float %in, 2.0
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %doubled, i32 0)
    ret void
  }
  declare i32 @feme.stage.input.load.i32(i32, i32, i32, i32)
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="hull" }
)";

// Reads two output control points' attributes -- not just "its own", see
// PatchConstantWrapper.cpp -- and writes their sum as a patch-constant
// output.
constexpr char PatchConstantShaderIR[] = R"(
  define void @pc_main() #0 {
    %a = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %b = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 1)
    %sum = fadd float %a, %b
    call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %sum, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="hull" }
)";

// Reads one control point from the original `InputPatch` (element 0,
// `FromInputPatch`) and one from the completed `OutputPatch` (element 1),
// writing their difference -- proving the two blocks address distinct
// storage rather than aliasing one another.
constexpr char PatchConstantShaderWithInputPatchIR[] = R"(
  define void @pc_main() #0 {
    %orig = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %completed = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
    %diff = fsub float %completed, %orig
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %diff, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="hull" }
)";

// Evaluates the completed patch at this invocation's own domain location:
// linearly blends control points 0 and 1 by `u` and scales the result by a
// per-patch constant -- one load from each of the domain stage's three
// input sources (see DomainWrapper.cpp).
constexpr char DomainShaderIR[] = R"(
  define void @ds_main() #0 {
    %u = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
    %p0 = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %p1 = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 1)
    %k = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 0)
    %d = fsub float %p1, %p0
    %s = fmul float %d, %u
    %b = fadd float %p0, %s
    %r = fmul float %b, %k
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %r, i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "feme.shader.stage"="domain" }
)";

SignatureElement makeFloatInput(uint32_t ElementID) {
  SignatureElement Elt;
  Elt.ElementID = ElementID;
  Elt.Direction = SignatureDirection::Input;
  Elt.ComponentType = SignatureComponentType::Float;
  Elt.BitWidth = 32;
  return Elt;
}

SignatureElement makeFloatOutput(uint32_t ElementID) {
  SignatureElement Elt = makeFloatInput(ElementID);
  Elt.Direction = SignatureDirection::Output;
  return Elt;
}

SignatureElement makeVertexIDInput(uint32_t ElementID) {
  SignatureElement Elt;
  Elt.ElementID = ElementID;
  Elt.Direction = SignatureDirection::Input;
  Elt.SystemValue = SignatureSystemValue::VertexID;
  Elt.ComponentType = SignatureComponentType::UInt;
  Elt.BitWidth = 32;
  return Elt;
}

SignatureElement makeOutputControlPointIDInput(uint32_t ElementID) {
  SignatureElement Elt;
  Elt.ElementID = ElementID;
  Elt.Direction = SignatureDirection::Input;
  Elt.SystemValue = SignatureSystemValue::OutputControlPointID;
  Elt.ComponentType = SignatureComponentType::UInt;
  Elt.BitWidth = 32;
  return Elt;
}

SignatureElement makeFloatPatchOutput(uint32_t ElementID) {
  SignatureElement Elt = makeFloatInput(ElementID);
  Elt.Direction = SignatureDirection::PatchOutput;
  Elt.Frequency = SignatureFrequency::PerPatch;
  return Elt;
}

SignatureElement makeFloatInputPatchInput(uint32_t ElementID) {
  SignatureElement Elt = makeFloatInput(ElementID);
  Elt.FromInputPatch = true;
  return Elt;
}

SignatureElement makeDomainLocationInput(uint32_t ElementID) {
  SignatureElement Elt;
  Elt.ElementID = ElementID;
  Elt.Direction = SignatureDirection::Input;
  Elt.SystemValue = SignatureSystemValue::DomainLocation;
  Elt.ComponentType = SignatureComponentType::Float;
  Elt.ComponentCount = 3;
  Elt.BitWidth = 32;
  return Elt;
}

SignatureElement makeFloatPatchInput(uint32_t ElementID) {
  SignatureElement Elt = makeFloatInput(ElementID);
  Elt.Direction = SignatureDirection::PatchInput;
  Elt.Frequency = SignatureFrequency::PerPatch;
  return Elt;
}

Expected<std::unique_ptr<CompiledStage>>
compileGraphicsStage(Context &Ctx, StringRef IR, StringRef EntryName,
                     const EntrySignature &Sig, ShaderStage Stage,
                     unsigned WaveSize) {
  SMDiagnostic Err;
  auto LLVMMod = parseAssemblyString(IR, Err, Ctx.getLLVMContext());
  if (!LLVMMod)
    return createStringError(inconvertibleErrorCode(), "parse error: %s",
                             Err.getMessage().str().c_str());
  dxil::setEntrySignature(*LLVMMod->getFunction(EntryName), Sig);
  feme::Module Mod = feme::Module::fromLLVMIR(std::move(LLVMMod));
  StageCompileOptions Opts;
  Opts.Stage = Stage;
  Opts.WaveSize = WaveSize;
  return CompiledStage::create(Ctx, std::move(Mod), Opts);
}

TEST(CompiledStageTest, InvokeVerticesRunsStageAwarePath) {
  Context Ctx;
  EntrySignature Sig;
  Sig.Elements = {makeFloatInput(0), makeVertexIDInput(1), makeFloatOutput(2)};
  Expected<std::unique_ptr<CompiledStage>> Stage = compileGraphicsStage(
      Ctx, VertexShaderIR, "vs_main", Sig, ShaderStage::Vertex, 4);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  EXPECT_EQ((*Stage)->getStage(), ShaderStage::Vertex);

  FemeStageElement InputElements[2] = {};
  InputElements[0].ElementID = 0;
  InputElements[0].FirstComponent = 0;
  InputElements[0].ComponentCount = 1;
  InputElements[0].RowCount = 1;
  InputElements[0].InvocationStride = 4;
  InputElements[1].ElementID = 1;
  FemeStageLayout InputLayout{};
  InputLayout.Elements = InputElements;
  InputLayout.ElementCount = 2;

  FemeStageElement OutputElements[3] = {};
  OutputElements[2].ElementID = 2;
  OutputElements[2].FirstComponent = 0;
  OutputElements[2].ComponentCount = 1;
  OutputElements[2].RowCount = 1;
  OutputElements[2].InvocationStride = 4;
  FemeStageLayout OutputLayout{};
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 3;

  std::vector<float> Inputs = {1.0f, 2.0f, 3.0f};
  std::vector<float> Outputs(3, -1.0f);
  FemeVertexInvocation Invocations[3] = {};
  Invocations[0].VertexID = 0;
  Invocations[1].VertexID = 10;
  Invocations[2].VertexID = 20;

  VertexResources Resources;
  Resources.InputLayout = &InputLayout;
  Resources.Inputs = Inputs.data();
  Resources.OutputLayout = &OutputLayout;
  Resources.Outputs = Outputs.data();
  Resources.Invocations = Invocations;
  PreparedVertexBatch Prepared =
      PreparedVertexBatch::create((*Stage)->getResourceInfo(), Resources);

  ASSERT_THAT_ERROR((*Stage)->invokeVertices(Prepared), Succeeded());
  EXPECT_EQ(Outputs[0], 1.0f);
  EXPECT_EQ(Outputs[1], 12.0f);
  EXPECT_EQ(Outputs[2], 23.0f);

  StageArtifactInfo Artifact = (*Stage)->getArtifactInfo();
  EXPECT_EQ(Artifact.Stage, ShaderStage::Vertex);
  EXPECT_FALSE(Artifact.Signature.empty());
}

TEST(CompiledStageTest, InvokeFragmentsRunsStageAwarePath) {
  Context Ctx;
  EntrySignature Sig;
  Sig.Elements = {makeFloatInput(0), makeFloatOutput(1)};
  Expected<std::unique_ptr<CompiledStage>> Stage = compileGraphicsStage(
      Ctx, FragmentShaderIR, "ps_main", Sig, ShaderStage::Fragment, 4);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  EXPECT_EQ((*Stage)->getStage(), ShaderStage::Fragment);

  FemeStageElement InputElements[1] = {};
  InputElements[0].ElementID = 0;
  InputElements[0].FirstComponent = 0;
  InputElements[0].ComponentCount = 1;
  InputElements[0].RowCount = 1;
  InputElements[0].InvocationStride = 4;
  FemeStageLayout InputLayout{};
  InputLayout.Elements = InputElements;
  InputLayout.ElementCount = 1;

  FemeStageElement OutputElements[2] = {};
  OutputElements[1].ElementID = 1;
  OutputElements[1].FirstComponent = 0;
  OutputElements[1].ComponentCount = 1;
  OutputElements[1].RowCount = 1;
  OutputElements[1].InvocationStride = 4;
  FemeStageLayout OutputLayout{};
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 2;

  std::vector<float> Inputs = {0.0f, 1.0f, 10.0f, 11.0f};
  std::vector<float> Outputs(4, -1.0f);
  FemeFragmentInvocation Invocation{};
  Invocation.LiveMask = 0xf;
  Invocation.SideEffectMask = 0x7;
  FemeFragmentResult Result{};

  FragmentResources Resources;
  Resources.InputLayout = &InputLayout;
  Resources.Inputs = Inputs.data();
  Resources.OutputLayout = &OutputLayout;
  Resources.Outputs = Outputs.data();
  Resources.Invocations = ArrayRef<FemeFragmentInvocation>(&Invocation, 1);
  Resources.Results = MutableArrayRef<FemeFragmentResult>(&Result, 1);
  PreparedFragmentBatch Prepared =
      PreparedFragmentBatch::create((*Stage)->getResourceInfo(), Resources);

  ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
  EXPECT_EQ(Outputs[0], 1.0f);
  EXPECT_EQ(Outputs[1], 1.0f);
  EXPECT_EQ(Outputs[2], 1.0f);
  EXPECT_EQ(Outputs[3], -1.0f);
  EXPECT_EQ(Result.LiveMask, 0xfu);
  EXPECT_EQ(Result.SideEffectMask, 0x7u);
}

TEST(CompiledStageTest, FragmentOutputKeepsBranchAndLoopMasks) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
    entry:
      %input = call float @feme.stage.input.load.f32(
          i32 0, i32 0, i32 0, i32 0)
      %limit = fptosi float %input to i32
      %take = fcmp one float %input, 0.0
      call void @feme.stage.output.store.f32(
          i32 1, i32 0, i32 0, float 0.0, i32 0)
      br label %loop
    loop:
      %i = phi i32 [0, %entry], [%next, %latch]
      %more = icmp slt i32 %i, %limit
      br i1 %more, label %body, label %done
    body:
      %value = add i32 %i, 10
      %result = uitofp i32 %value to float
      call void @feme.cpu.masked.stage.output.store.f32(
          i32 1, i32 0, i32 0, float %result, i32 0, i1 %take)
      br label %latch
    latch:
      %next = add i32 %i, 1
      br label %loop
    done:
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    declare void @feme.cpu.masked.stage.output.store.f32(
        i32, i32, i32, float, i32, i1)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  for (unsigned Width : {4u, 8u}) {
    SCOPED_TRACE(Width);
    Context Ctx;
    EntrySignature Sig;
    Sig.Elements = {makeFloatInput(0), makeFloatOutput(1)};
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, Width);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    FemeStageElement InputElement{};
    InputElement.ElementID = 0;
    InputElement.ComponentCount = 1;
    InputElement.RowCount = 1;
    InputElement.InvocationStride = sizeof(float);
    FemeStageLayout InputLayout{};
    InputLayout.Elements = &InputElement;
    InputLayout.ElementCount = 1;
    std::array<FemeStageElement, 2> OutputElements{};
    OutputElements[1] = InputElement;
    OutputElements[1].ElementID = 1;
    FemeStageLayout OutputLayout{};
    OutputLayout.Elements = OutputElements.data();
    OutputLayout.ElementCount = OutputElements.size();
    for (unsigned QuadCount : {1u, 3u}) {
      for (uint32_t SideEffectMask : {0xfu, 0xbu}) {
        SCOPED_TRACE(std::to_string(QuadCount) +
                     " quads, mask=" + std::to_string(SideEffectMask));
        std::vector<float> Inputs(QuadCount * 4 + 2, -9.0f);
        std::vector<float> Outputs(Inputs.size(), -9.0f);
        std::vector<FemeFragmentInvocation> Invocations(QuadCount);
        std::vector<FemeFragmentResult> Results(QuadCount);
        constexpr std::array<float, 4> Limits{-1.0f, 1.0f, 3.0f, 0.0f};
        for (unsigned Q = 0; Q != QuadCount; ++Q) {
          Invocations[Q].LiveMask = Q + 1 == QuadCount ? 0xb : 0xf;
          Invocations[Q].SideEffectMask =
              SideEffectMask & Invocations[Q].LiveMask;
          for (unsigned Lane = 0; Lane != 4; ++Lane)
            Inputs[1 + Q * 4 + Lane] = Limits[Lane];
        }
        FragmentResources Resources;
        Resources.InputLayout = &InputLayout;
        Resources.Inputs = Inputs.data() + 1;
        Resources.OutputLayout = &OutputLayout;
        Resources.Outputs = Outputs.data() + 1;
        Resources.Invocations = Invocations;
        Resources.Results = Results;
        auto Prepared = PreparedFragmentBatch::create(
            (*Stage)->getResourceInfo(), Resources);
        ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
        EXPECT_EQ(Outputs.front(), -9.0f);
        EXPECT_EQ(Outputs.back(), -9.0f);
        for (unsigned Q = 0; Q != QuadCount; ++Q) {
          EXPECT_EQ(Results[Q].LiveMask, Invocations[Q].LiveMask);
          EXPECT_EQ(Results[Q].SideEffectMask, Invocations[Q].SideEffectMask);
          for (unsigned Lane = 0; Lane != 4; ++Lane) {
            float Expected = -9.0f;
            if (Invocations[Q].SideEffectMask & (1u << Lane))
              Expected = Limits[Lane] > 0 ? Limits[Lane] + 9.0f : 0.0f;
            EXPECT_EQ(Outputs[1 + Q * 4 + Lane], Expected);
            EXPECT_EQ(Inputs[1 + Q * 4 + Lane], Limits[Lane]);
          }
        }
      }
    }
  }
}

TEST(CompiledStageTest,
     FragmentExplicitGradientsSelectMipOffsetsAndComponents) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %u = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %v = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %ux = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
      %vx = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 0)
      %uy = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 0)
      %vy = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 3, i32 0)
      %clamp = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 0)
      %c0 = insertelement <2 x float> poison, float %u, i32 0
      %coord = insertelement <2 x float> %c0, float %v, i32 1
      %x0 = insertelement <2 x float> poison, float %ux, i32 0
      %dx = insertelement <2 x float> %x0, float %vx, i32 1
      %y0 = insertelement <2 x float> poison, float %uy, i32 0
      %dy = insertelement <2 x float> %y0, float %vy, i32 1
      %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_2t(i32 0)
      %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
      %r = call float @llvm.dx.resource.samplegrad.f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2f32.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2) %t, target("dx.Sampler", 0) %s, <2 x float> %coord, <2 x float> %dx, <2 x float> %dy, <2 x i32> <i32 1, i32 -1>)
      %rg = call <2 x float> @llvm.dx.resource.samplegrad.clamp.v2f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2f32.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2) %t, target("dx.Sampler", 0) %s, <2 x float> %coord, <2 x float> %dx, <2 x float> %dy, <2 x i32> <i32 -1, i32 1>, float %clamp)
      %rgb = call <3 x float> @llvm.dx.resource.samplegrad.v3f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2f32.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2) %t, target("dx.Sampler", 0) %s, <2 x float> %coord, <2 x float> %dx, <2 x float> %dy, <2 x i32> <i32 1, i32 -1>)
      %rgba = call <4 x float> @llvm.dx.resource.samplegrad.v4f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2f32.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2) %t, target("dx.Sampler", 0) %s, <2 x float> %coord, <2 x float> %dx, <2 x float> %dy, <2 x i32> <i32 1, i32 -1>)
      %g = extractelement <2 x float> %rg, i32 1
      %b = extractelement <3 x float> %rgb, i32 2
      %a = extractelement <4 x float> %rgba, i32 3
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %r, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %g, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float %b, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 3, float %a, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_2t(i32)
    declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
    declare float @llvm.dx.resource.samplegrad.f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2f32.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2), target("dx.Sampler", 0), <2 x float>, <2 x float>, <2 x float>, <2 x i32>)
    declare <2 x float> @llvm.dx.resource.samplegrad.clamp.v2f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2f32.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2), target("dx.Sampler", 0), <2 x float>, <2 x float>, <2 x float>, <2 x i32>, float)
    declare <3 x float> @llvm.dx.resource.samplegrad.v3f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2f32.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2), target("dx.Sampler", 0), <2 x float>, <2 x float>, <2 x float>, <2 x i32>)
    declare <4 x float> @llvm.dx.resource.samplegrad.v4f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2f32.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2), target("dx.Sampler", 0), <2 x float>, <2 x float>, <2 x float>, <2 x i32>)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  auto Color = [](unsigned Mip, unsigned X, unsigned Y, unsigned C) {
    return float(1000 * C + 100 * Mip + 10 * Y + X + 1);
  };
  std::vector<float> Texels(84);
  unsigned Offset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned Size = 4u >> Mip;
    for (unsigned Y = 0; Y < Size; ++Y)
      for (unsigned X = 0; X < Size; ++X)
        for (unsigned C = 0; C < 4; ++C)
          Texels[Offset + (Y * Size + X) * 4 + C] = Color(Mip, X, Y, C);
    Offset += Size * Size * 4;
  }
  FemeImageSubresourceLayout Mips[] = {
      {0, 64, 256, 0}, {256, 32, 64, 0}, {320, 16, 16, 0}};
  FemeImageDescriptor Image{};
  Image.Data = Texels.data();
  Image.SizeInBytes = Texels.size() * sizeof(float);
  Image.Dimension = static_cast<uint32_t>(ImageDimension::Texture2D);
  Image.Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Image.Width = Image.Height = 4;
  Image.Depth = Image.ArrayLayers = Image.PlaneCount = Image.SampleCount = 1;
  Image.MipLevels = Image.MipLayoutCount = 3;
  Image.MipLayouts = Mips;
  Image.Flags = FEME_IMAGE_SAMPLED;
  FemeSamplerDescriptor Sampler{};
  Sampler.MaxLod = 2.0f;
  Sampler.AddressU = Sampler.AddressV =
      static_cast<uint32_t>(SamplerAddressMode::ClampToEdge);

  EntrySignature Sig;
  FemeStageElement InputElements[3]{}, OutputElements[4]{};
  for (unsigned ID = 0; ID < 4; ++ID) {
    auto Element = ID < 3 ? makeFloatInput(ID) : makeFloatOutput(ID);
    Element.ComponentCount = ID == 0 ? 2 : ID == 2 ? 1 : 4;
    Sig.Elements.push_back(Element);
    auto &Layout = ID < 3 ? InputElements[ID] : OutputElements[ID];
    Layout.ElementID = ID;
    Layout.ComponentCount = Element.ComponentCount;
    Layout.RowCount = 1;
    Layout.ComponentStride = 4;
    Layout.InvocationStride = ID < 3 ? 28 : 16;
    Layout.DataOffset = ID == 1 ? 8 : ID == 2 ? 24 : 0;
  }
  FemeStageLayout InputLayout{}, OutputLayout{};
  InputLayout.Elements = InputElements;
  InputLayout.ElementCount = 3;
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 4;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_TRUE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (unsigned QuadCount : {1u, 3u})
      for (unsigned Axis = 0; Axis < 4; ++Axis) {
        SCOPED_TRACE(testing::Message()
                     << "wave=" << WaveSize << " quads=" << QuadCount
                     << " gradient component=" << Axis);
        std::vector<float> Inputs(28 * QuadCount);
        std::vector<float> Outputs(16 * QuadCount + 2, -42.0f);
        std::vector<FemeFragmentInvocation> Invocations(QuadCount);
        std::vector<FemeFragmentResult> Results(QuadCount);
        for (auto &Invocation : Invocations) {
          Invocation.LiveMask = 0xf;
          Invocation.SideEffectMask = 0x5;
        }
        FragmentResources Resources;
        Resources.ImageHeap = ArrayRef<FemeImageDescriptor>(&Image, 1);
        Resources.SamplerHeap = ArrayRef<FemeSamplerDescriptor>(&Sampler, 1);
        Resources.InputLayout = &InputLayout;
        Resources.Inputs = Inputs.data();
        Resources.OutputLayout = &OutputLayout;
        Resources.Outputs = Outputs.data() + 1;
        Resources.Invocations = Invocations;
        Resources.Results = Results;
        auto Prepared = PreparedFragmentBatch::create(
            (*Stage)->getResourceInfo(), Resources);
        for (unsigned Repeat = 0; Repeat < 3; ++Repeat) {
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
            Inputs[Lane * 7] = Repeat & 1 ? 0.75f : 0.25f;
            Inputs[Lane * 7 + 1] = 0.5f;
            unsigned Mip = (Lane / 2 + Repeat) % 3;
            Inputs[Lane * 7 + 2 + Axis] = 0.25f * float(1u << Mip);
            Inputs[Lane * 7 + 6] = ((Lane / 2 + Repeat) & 1) ? 2.0f : 0.0f;
          }
          std::fill(Outputs.begin(), Outputs.end(), -42.0f);
          ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
          EXPECT_EQ(Outputs.front(), -42.0f);
          EXPECT_EQ(Outputs.back(), -42.0f);
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane)
            for (unsigned C = 0; C < 4; ++C) {
              unsigned Mip = (Lane / 2 + Repeat) % 3;
              if (C == 1)
                Mip = std::max(Mip, unsigned(Inputs[Lane * 7 + 6]));
              int Size = 4 >> Mip;
              int Sign = C == 1 ? -1 : 1;
              unsigned X =
                  std::clamp(int(Inputs[Lane * 7] * Size) + Sign, 0, Size - 1);
              unsigned Y = std::clamp(int(Inputs[Lane * 7 + 1] * Size) - Sign,
                                      0, Size - 1);
              EXPECT_EQ(Outputs[1 + Lane * 4 + C],
                        (Lane & 1) ? -42.0f : Color(Mip, X, Y, C));
            }
          for (const auto &Result : Results) {
            EXPECT_EQ(Result.LiveMask, 0xfu);
            EXPECT_EQ(Result.SideEffectMask, 0x5u);
          }
        }
      }
  }
}

TEST(CompiledStageTest, ComputeExplicitGradientsSelectDivergentMipsAndClamp) {
  constexpr char IR[] = R"(
    define void @main() #0 {
      %t = call target("dx.Texture", float, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_2t(i32 0)
      %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
      %out = call target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32 0)
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %bit = and i32 %tid, 1
      %odd = icmp ne i32 %bit, 0
      %g = select i1 %odd, float 1.0, float 0.25
      %clamp = select i1 %odd, float 0.0, float 2.0
      %dx = insertelement <2 x float> zeroinitializer, float %g, i32 0
      %v = call float @llvm.dx.resource.samplegrad.f32.tdx.Texture_f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2f32.v2f32.v2i32(target("dx.Texture", float, 0, 0, 0, 2) %t, target("dx.Sampler", 0) %s, <2 x float> <float 0.5, float 0.5>, <2 x float> %dx, <2 x float> zeroinitializer, <2 x i32> <i32 1, i32 -1>)
      %c = call float @llvm.dx.resource.samplegrad.clamp.f32.tdx.Texture_f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2f32.v2f32.v2i32(target("dx.Texture", float, 0, 0, 0, 2) %t, target("dx.Sampler", 0) %s, <2 x float> <float 0.5, float 0.5>, <2 x float> %dx, <2 x float> zeroinitializer, <2 x i32> <i32 -1, i32 1>, float %clamp)
      %vi = fptoui float %v to i32
      %ci = fptoui float %c to i32
      %base0 = mul i32 %tid, 8
      %base = add i32 %base0, 4
      %next = add i32 %base, 4
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %base, i32 poison, i32 %vi)
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %next, i32 poison, i32 %ci)
      ret void
    }
    declare target("dx.Texture", float, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_2t(i32)
    declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
    declare target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32)
    declare float @llvm.dx.resource.samplegrad.f32.tdx.Texture_f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2f32.v2f32.v2i32(target("dx.Texture", float, 0, 0, 0, 2), target("dx.Sampler", 0), <2 x float>, <2 x float>, <2 x float>, <2 x i32>)
    declare float @llvm.dx.resource.samplegrad.clamp.f32.tdx.Texture_f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2f32.v2f32.v2i32(target("dx.Texture", float, 0, 0, 0, 2), target("dx.Sampler", 0), <2 x float>, <2 x float>, <2 x float>, <2 x i32>, float)
    declare void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="5,1,1" }
  )";
  float Texels[21];
  std::fill_n(Texels, 16, 1.0f);
  std::fill_n(Texels + 16, 4, 11.0f);
  Texels[20] = 21.0f;
  FemeImageSubresourceLayout Mips[] = {
      {0, 16, 64, 0}, {64, 8, 16, 0}, {80, 4, 4, 0}};
  FemeImageDescriptor Image{};
  Image.Data = Texels;
  Image.SizeInBytes = sizeof(Texels);
  Image.Dimension = static_cast<uint32_t>(ImageDimension::Texture2D);
  Image.Format = static_cast<uint32_t>(ResourceFormat::R32_FLOAT);
  Image.Width = Image.Height = 4;
  Image.Depth = Image.ArrayLayers = Image.PlaneCount = Image.SampleCount = 1;
  Image.MipLevels = Image.MipLayoutCount = 3;
  Image.MipLayouts = Mips;
  Image.Flags = FEME_IMAGE_SAMPLED;
  FemeSamplerDescriptor Sampler{};
  Sampler.MaxLod = 2.0f;
  Sampler.AddressU = Sampler.AddressV =
      static_cast<uint32_t>(SamplerAddressMode::ClampToEdge);
  for (bool Reference : {false, true})
    for (unsigned WaveSize : {4u, 8u}) {
      SCOPED_TRACE(testing::Message()
                   << "reference=" << Reference << " wave=" << WaveSize);
      Context Ctx;
      SMDiagnostic Err;
      auto M = parseAssemblyString(IR, Err, Ctx.getLLVMContext());
      ASSERT_TRUE(M) << Err.getMessage().str();
      JITOptions Opts;
      Opts.WaveSize = WaveSize;
      Opts.Reference = Reference;
      auto Stage = CompiledStage::create(
          Ctx, feme::Module::fromLLVMIR(std::move(M)), Opts);
      ASSERT_THAT_EXPECTED(Stage, Succeeded());
      EXPECT_TRUE((*Stage)->getResourceInfo().UsesSamplerHeap);
      std::vector<uint32_t> Buffer(12, 42);
      FemeDescriptor Desc{};
      Desc.Data = Buffer.data();
      Desc.SizeInBytes = Buffer.size() * sizeof(uint32_t);
      Desc.Kind = static_cast<uint32_t>(ResourceKind::Raw);
      Desc.Flags = FEME_DESCRIPTOR_UAV;
      DispatchResources Resources;
      Resources.ResourceHeap = ArrayRef<FemeDescriptor>(&Desc, 1);
      Resources.ImageHeap = ArrayRef<FemeImageDescriptor>(&Image, 1);
      Resources.SamplerHeap = ArrayRef<FemeSamplerDescriptor>(&Sampler, 1);
      auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                               Resources, {1, 1, 1});
      for (unsigned Repeat = 0; Repeat < 3; ++Repeat) {
        std::fill(Buffer.begin(), Buffer.end(), 42);
        ASSERT_THAT_ERROR((*Stage)->invokeGroup(Prepared, {0, 0, 0}, {}),
                          Succeeded());
        EXPECT_EQ(Buffer.front(), 42u);
        EXPECT_EQ(Buffer.back(), 42u);
        for (unsigned Lane = 0; Lane < 5; ++Lane) {
          EXPECT_EQ(Buffer[1 + Lane * 2], Lane & 1 ? 21u : 1u);
          EXPECT_EQ(Buffer[2 + Lane * 2], 21u);
        }
      }
    }
}

TEST(CompiledStageTest,
     FragmentArrayExplicitGradientsSelectLayerMipAndOffsets) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %u = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %v = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %layer = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %ux = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
      %vx = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 0)
      %uy = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 0)
      %vy = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 3, i32 0)
      %clamp = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 0)
      %c0 = insertelement <3 x float> poison, float %u, i32 0
      %c1 = insertelement <3 x float> %c0, float %v, i32 1
      %coord = insertelement <3 x float> %c1, float %layer, i32 2
      %x0 = insertelement <2 x float> poison, float %ux, i32 0
      %dx = insertelement <2 x float> %x0, float %vx, i32 1
      %y0 = insertelement <2 x float> poison, float %uy, i32 0
      %dy = insertelement <2 x float> %y0, float %vy, i32 1
      %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 7) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_7t(i32 0)
      %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
      %rgba = call <4 x float> @llvm.dx.resource.samplegrad.v4f32.tdx.Texture_v4f32_0_0_0_7t.tdx.Sampler_0t.v3f32.v2f32.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 7) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, <2 x float> %dx, <2 x float> %dy, <2 x i32> <i32 1, i32 -1>)
      %rg = call <2 x float> @llvm.dx.resource.samplegrad.clamp.v2f32.tdx.Texture_v4f32_0_0_0_7t.tdx.Sampler_0t.v3f32.v2f32.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 7) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, <2 x float> %dx, <2 x float> %dy, <2 x i32> <i32 -1, i32 1>, float %clamp)
      %r = extractelement <4 x float> %rgba, i32 0
      %g = extractelement <2 x float> %rg, i32 1
      %b = extractelement <4 x float> %rgba, i32 2
      %a = extractelement <4 x float> %rgba, i32 3
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %r, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %g, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float %b, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 3, float %a, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 7) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_7t(i32)
    declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
    declare <4 x float> @llvm.dx.resource.samplegrad.v4f32.tdx.Texture_v4f32_0_0_0_7t.tdx.Sampler_0t.v3f32.v2f32.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 7), target("dx.Sampler", 0), <3 x float>, <2 x float>, <2 x float>, <2 x i32>)
    declare <2 x float> @llvm.dx.resource.samplegrad.clamp.v2f32.tdx.Texture_v4f32_0_0_0_7t.tdx.Sampler_0t.v3f32.v2f32.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 7), target("dx.Sampler", 0), <3 x float>, <2 x float>, <2 x float>, <2 x i32>, float)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  auto Color = [](unsigned Layer, unsigned Mip, unsigned X, unsigned Y,
                  unsigned C) {
    return float(10000 * Layer + 1000 * C + 100 * Mip + 10 * Y + X + 1);
  };
  std::vector<float> Texels(168);
  unsigned Offset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned Size = 4u >> Mip;
    for (unsigned Layer = 0; Layer < 2; ++Layer)
      for (unsigned Y = 0; Y < Size; ++Y)
        for (unsigned X = 0; X < Size; ++X)
          for (unsigned C = 0; C < 4; ++C)
            Texels[Offset + ((Layer * Size + Y) * Size + X) * 4 + C] =
                Color(Layer, Mip, X, Y, C);
    Offset += 2 * Size * Size * 4;
  }
  FemeImageSubresourceLayout Mips[] = {
      {0, 64, 256, 0}, {512, 32, 64, 0}, {640, 16, 16, 0}};
  FemeImageDescriptor Image{};
  Image.Data = Texels.data();
  Image.SizeInBytes = Texels.size() * sizeof(float);
  Image.Dimension = static_cast<uint32_t>(ImageDimension::Texture2DArray);
  Image.Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Image.Width = Image.Height = 4;
  Image.Depth = Image.PlaneCount = Image.SampleCount = 1;
  Image.ArrayLayers = 2;
  Image.MipLevels = Image.MipLayoutCount = 3;
  Image.MipLayouts = Mips;
  Image.Flags = FEME_IMAGE_SAMPLED;
  FemeSamplerDescriptor Sampler{};
  Sampler.MaxLod = 2.0f;
  Sampler.AddressU = Sampler.AddressV =
      static_cast<uint32_t>(SamplerAddressMode::ClampToEdge);

  EntrySignature Sig;
  FemeStageElement InputElements[3]{}, OutputElements[4]{};
  for (unsigned ID = 0; ID < 4; ++ID) {
    auto Element = ID < 3 ? makeFloatInput(ID) : makeFloatOutput(ID);
    Element.ComponentCount = ID == 0 ? 3 : ID == 2 ? 1 : 4;
    Sig.Elements.push_back(Element);
    auto &Layout = ID < 3 ? InputElements[ID] : OutputElements[ID];
    Layout.ElementID = ID;
    Layout.ComponentCount = Element.ComponentCount;
    Layout.RowCount = 1;
    Layout.ComponentStride = 4;
    Layout.InvocationStride = ID < 3 ? 32 : 16;
    Layout.DataOffset = ID == 1 ? 12 : ID == 2 ? 28 : 0;
  }
  FemeStageLayout InputLayout{}, OutputLayout{};
  InputLayout.Elements = InputElements;
  InputLayout.ElementCount = 3;
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 4;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_TRUE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (unsigned QuadCount : {1u, 3u})
      for (unsigned Axis = 0; Axis < 4; ++Axis) {
        SCOPED_TRACE(testing::Message()
                     << "wave=" << WaveSize << " quads=" << QuadCount
                     << " gradient component=" << Axis);
        std::vector<float> Inputs(32 * QuadCount);
        std::vector<float> Outputs(16 * QuadCount + 2, -42.0f);
        std::vector<FemeFragmentInvocation> Invocations(QuadCount);
        std::vector<FemeFragmentResult> Results(QuadCount);
        for (auto &Invocation : Invocations) {
          Invocation.LiveMask = 0xf;
          Invocation.SideEffectMask = 0x5;
        }
        FragmentResources Resources;
        Resources.ImageHeap = ArrayRef<FemeImageDescriptor>(&Image, 1);
        Resources.SamplerHeap = ArrayRef<FemeSamplerDescriptor>(&Sampler, 1);
        Resources.InputLayout = &InputLayout;
        Resources.Inputs = Inputs.data();
        Resources.OutputLayout = &OutputLayout;
        Resources.Outputs = Outputs.data() + 1;
        Resources.Invocations = Invocations;
        Resources.Results = Results;
        auto Prepared = PreparedFragmentBatch::create(
            (*Stage)->getResourceInfo(), Resources);
        for (unsigned Repeat = 0; Repeat < 3; ++Repeat) {
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
            Inputs[Lane * 8] = Repeat & 1 ? 0.75f : 0.25f;
            Inputs[Lane * 8 + 1] = 0.5f;
            Inputs[Lane * 8 + 2] = float((Lane ^ (Lane >> 1) ^ Repeat) & 1);
            unsigned Mip = (Lane / 2 + Repeat) % 3;
            Inputs[Lane * 8 + 3 + Axis] =
                (Axis & 1 ? -0.25f : 0.25f) * float(1u << Mip);
            Inputs[Lane * 8 + 7] = ((Lane / 2 + Repeat) & 1) ? 2.0f : 0.0f;
          }
          std::fill(Outputs.begin(), Outputs.end(), -42.0f);
          ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
          EXPECT_EQ(Outputs.front(), -42.0f);
          EXPECT_EQ(Outputs.back(), -42.0f);
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane)
            for (unsigned C = 0; C < 4; ++C) {
              unsigned Mip = (Lane / 2 + Repeat) % 3;
              if (C == 1)
                Mip = std::max(Mip, unsigned(Inputs[Lane * 8 + 7]));
              int Size = 4 >> Mip;
              int Sign = C == 1 ? -1 : 1;
              unsigned X =
                  std::clamp(int(Inputs[Lane * 8] * Size) + Sign, 0, Size - 1);
              unsigned Y = std::clamp(int(Inputs[Lane * 8 + 1] * Size) - Sign,
                                      0, Size - 1);
              EXPECT_EQ(Outputs[1 + Lane * 4 + C],
                        (Lane & 1) ? -42.0f
                                   : Color(unsigned(Inputs[Lane * 8 + 2]), Mip,
                                           X, Y, C));
            }
          for (const auto &Result : Results) {
            EXPECT_EQ(Result.LiveMask, 0xfu);
            EXPECT_EQ(Result.SideEffectMask, 0x5u);
          }
        }
      }
  }
}

TEST(CompiledStageTest,
     ComputeArrayExplicitGradientsSelectDivergentLayerAndMip) {
  constexpr char IR[] = R"(
    define void @main() #0 {
      %t = call target("dx.Texture", float, 0, 0, 0, 7) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_7t(i32 0)
      %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
      %out = call target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32 0)
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %bit = and i32 %tid, 1
      %odd = icmp ne i32 %bit, 0
      %shift = lshr i32 %tid, 1
      %layerbit = and i32 %shift, 1
      %layer = uitofp i32 %layerbit to float
      %coord = insertelement <3 x float> <float 0.5, float 0.5, float poison>, float %layer, i32 2
      %g = select i1 %odd, float 1.0, float 0.25
      %clamp = select i1 %odd, float 0.0, float 2.0
      %dx = insertelement <2 x float> zeroinitializer, float %g, i32 0
      %v = call float @llvm.dx.resource.samplegrad.f32.tdx.Texture_f32_0_0_0_7t.tdx.Sampler_0t.v3f32.v2f32.v2f32.v2i32(target("dx.Texture", float, 0, 0, 0, 7) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, <2 x float> %dx, <2 x float> zeroinitializer, <2 x i32> <i32 1, i32 -1>)
      %c = call float @llvm.dx.resource.samplegrad.clamp.f32.tdx.Texture_f32_0_0_0_7t.tdx.Sampler_0t.v3f32.v2f32.v2f32.v2i32(target("dx.Texture", float, 0, 0, 0, 7) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, <2 x float> %dx, <2 x float> zeroinitializer, <2 x i32> <i32 -1, i32 1>, float %clamp)
      %vi = fptoui float %v to i32
      %ci = fptoui float %c to i32
      %base0 = mul i32 %tid, 8
      %base = add i32 %base0, 4
      %next = add i32 %base, 4
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %base, i32 poison, i32 %vi)
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %next, i32 poison, i32 %ci)
      ret void
    }
    declare target("dx.Texture", float, 0, 0, 0, 7) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_7t(i32)
    declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
    declare target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32)
    declare float @llvm.dx.resource.samplegrad.f32.tdx.Texture_f32_0_0_0_7t.tdx.Sampler_0t.v3f32.v2f32.v2f32.v2i32(target("dx.Texture", float, 0, 0, 0, 7), target("dx.Sampler", 0), <3 x float>, <2 x float>, <2 x float>, <2 x i32>)
    declare float @llvm.dx.resource.samplegrad.clamp.f32.tdx.Texture_f32_0_0_0_7t.tdx.Sampler_0t.v3f32.v2f32.v2f32.v2i32(target("dx.Texture", float, 0, 0, 0, 7), target("dx.Sampler", 0), <3 x float>, <2 x float>, <2 x float>, <2 x i32>, float)
    declare void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="5,1,1" }
  )";
  float Texels[42];
  unsigned Offset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned Count = (4u >> Mip) * (4u >> Mip);
    for (unsigned Layer = 0; Layer < 2; ++Layer)
      std::fill_n(Texels + Offset + Layer * Count, Count,
                  float(100 * Layer + 10 * Mip + 1));
    Offset += 2 * Count;
  }
  FemeImageSubresourceLayout Mips[] = {
      {0, 16, 64, 0}, {128, 8, 16, 0}, {160, 4, 4, 0}};
  FemeImageDescriptor Image{};
  Image.Data = Texels;
  Image.SizeInBytes = sizeof(Texels);
  Image.Dimension = static_cast<uint32_t>(ImageDimension::Texture2DArray);
  Image.Format = static_cast<uint32_t>(ResourceFormat::R32_FLOAT);
  Image.Width = Image.Height = 4;
  Image.Depth = Image.PlaneCount = Image.SampleCount = 1;
  Image.ArrayLayers = 2;
  Image.MipLevels = Image.MipLayoutCount = 3;
  Image.MipLayouts = Mips;
  Image.Flags = FEME_IMAGE_SAMPLED;
  FemeSamplerDescriptor Sampler{};
  Sampler.MaxLod = 2.0f;
  Sampler.AddressU = Sampler.AddressV =
      static_cast<uint32_t>(SamplerAddressMode::ClampToEdge);
  for (bool Reference : {false, true})
    for (unsigned WaveSize : {4u, 8u}) {
      SCOPED_TRACE(testing::Message()
                   << "reference=" << Reference << " wave=" << WaveSize);
      Context Ctx;
      SMDiagnostic Err;
      auto M = parseAssemblyString(IR, Err, Ctx.getLLVMContext());
      ASSERT_TRUE(M) << Err.getMessage().str();
      JITOptions Opts;
      Opts.WaveSize = WaveSize;
      Opts.Reference = Reference;
      auto Stage = CompiledStage::create(
          Ctx, feme::Module::fromLLVMIR(std::move(M)), Opts);
      ASSERT_THAT_EXPECTED(Stage, Succeeded());
      EXPECT_TRUE((*Stage)->getResourceInfo().UsesSamplerHeap);
      std::vector<uint32_t> Buffer(12, 42);
      FemeDescriptor Desc{};
      Desc.Data = Buffer.data();
      Desc.SizeInBytes = Buffer.size() * sizeof(uint32_t);
      Desc.Kind = static_cast<uint32_t>(ResourceKind::Raw);
      Desc.Flags = FEME_DESCRIPTOR_UAV;
      DispatchResources Resources;
      Resources.ResourceHeap = ArrayRef<FemeDescriptor>(&Desc, 1);
      Resources.ImageHeap = ArrayRef<FemeImageDescriptor>(&Image, 1);
      Resources.SamplerHeap = ArrayRef<FemeSamplerDescriptor>(&Sampler, 1);
      auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                               Resources, {1, 1, 1});
      for (unsigned Repeat = 0; Repeat < 3; ++Repeat) {
        std::fill(Buffer.begin(), Buffer.end(), 42);
        ASSERT_THAT_ERROR((*Stage)->invokeGroup(Prepared, {0, 0, 0}, {}),
                          Succeeded());
        EXPECT_EQ(Buffer.front(), 42u);
        EXPECT_EQ(Buffer.back(), 42u);
        for (unsigned Lane = 0; Lane < 5; ++Lane) {
          unsigned Layer = (Lane >> 1) & 1;
          EXPECT_EQ(Buffer[1 + Lane * 2], 100 * Layer + (Lane & 1 ? 21u : 1u));
          EXPECT_EQ(Buffer[2 + Lane * 2], 100 * Layer + 21u);
        }
      }
    }
}

TEST(CompiledStageTest, FragmentBiasedSamplingSelectsMipOffsetsAndComponents) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %u = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %v = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %bias = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
      %clamp = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 0)
      %c0 = insertelement <2 x float> poison, float %u, i32 0
      %coord = insertelement <2 x float> %c0, float %v, i32 1
      %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_2t(i32 0)
      %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
      %r = call float @llvm.dx.resource.samplebias.f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2) %t, target("dx.Sampler", 0) %s, <2 x float> %coord, float %bias, <2 x i32> <i32 1, i32 -1>)
      %rg = call <2 x float> @llvm.dx.resource.samplebias.v2f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2) %t, target("dx.Sampler", 0) %s, <2 x float> %coord, float %bias, <2 x i32> <i32 1, i32 -1>)
      %rgb = call <3 x float> @llvm.dx.resource.samplebias.v3f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2) %t, target("dx.Sampler", 0) %s, <2 x float> %coord, float %bias, <2 x i32> <i32 1, i32 -1>)
      %rgba = call <4 x float> @llvm.dx.resource.samplebias.v4f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2) %t, target("dx.Sampler", 0) %s, <2 x float> %coord, float %bias, <2 x i32> <i32 1, i32 -1>)
      %base = call <4 x float> @llvm.dx.resource.samplebias.v4f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2) %t, target("dx.Sampler", 0) %s, <2 x float> %coord, float 0.0, <2 x i32> <i32 1, i32 -1>)
      %clamped = call <4 x float> @llvm.dx.resource.samplebias.clamp.v4f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2) %t, target("dx.Sampler", 0) %s, <2 x float> %coord, float %bias, <2 x i32> <i32 1, i32 -1>, float %clamp)
      %g = extractelement <2 x float> %rg, i32 1
      %b = extractelement <3 x float> %rgb, i32 2
      %a = extractelement <4 x float> %rgba, i32 3
      %baseline = extractelement <4 x float> %base, i32 0
      %floor = extractelement <4 x float> %clamped, i32 0
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %r, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %g, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float %b, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float %a, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %baseline, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %floor, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_2t(i32)
    declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
    declare float @llvm.dx.resource.samplebias.f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2), target("dx.Sampler", 0), <2 x float>, float, <2 x i32>)
    declare <2 x float> @llvm.dx.resource.samplebias.v2f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2), target("dx.Sampler", 0), <2 x float>, float, <2 x i32>)
    declare <3 x float> @llvm.dx.resource.samplebias.v3f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2), target("dx.Sampler", 0), <2 x float>, float, <2 x i32>)
    declare <4 x float> @llvm.dx.resource.samplebias.v4f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2), target("dx.Sampler", 0), <2 x float>, float, <2 x i32>)
    declare <4 x float> @llvm.dx.resource.samplebias.clamp.v4f32.tdx.Texture_v4f32_0_0_0_2t.tdx.Sampler_0t.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2), target("dx.Sampler", 0), <2 x float>, float, <2 x i32>, float)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  std::vector<float> Texels(84);
  unsigned Offset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned Size = 4u >> Mip;
    for (unsigned Y = 0; Y < Size; ++Y)
      for (unsigned X = 0; X < Size; ++X)
        for (unsigned Component = 0; Component < 4; ++Component)
          Texels[Offset + (Y * Size + X) * 4 + Component] =
              float(1000 * Component + 100 * Mip + 10 * Y + X + 1);
    Offset += Size * Size * 4;
  }
  FemeImageSubresourceLayout Mips[] = {
      {0, 64, 256, 0}, {256, 32, 64, 0}, {320, 16, 16, 0}};
  FemeImageDescriptor Image{};
  Image.Data = Texels.data();
  Image.SizeInBytes = Texels.size() * sizeof(float);
  Image.Dimension = static_cast<uint32_t>(ImageDimension::Texture2D);
  Image.Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Image.Width = Image.Height = 4;
  Image.Depth = Image.ArrayLayers = Image.PlaneCount = Image.SampleCount = 1;
  Image.MipLevels = Image.MipLayoutCount = 3;
  Image.MipLayouts = Mips;
  Image.Flags = FEME_IMAGE_SAMPLED;
  FemeSamplerDescriptor Sampler{};
  Sampler.MaxLod = 2.0f;
  Sampler.AddressU = Sampler.AddressV =
      static_cast<uint32_t>(SamplerAddressMode::ClampToEdge);

  EntrySignature Sig;
  FemeStageElement InputElements[2]{};
  FemeStageElement OutputElements[4]{};
  for (unsigned ID = 0; ID < 4; ++ID) {
    auto Element = ID < 2 ? makeFloatInput(ID) : makeFloatOutput(ID);
    Element.ComponentCount = ID == 2 ? 4 : 2;
    Sig.Elements.push_back(Element);
    FemeStageElement &LayoutElement =
        ID < 2 ? InputElements[ID] : OutputElements[ID];
    LayoutElement.ElementID = ID;
    LayoutElement.ComponentCount = Element.ComponentCount;
    LayoutElement.RowCount = 1;
    LayoutElement.ComponentStride = 4;
    LayoutElement.InvocationStride = ID < 2 ? 16 : 24;
    LayoutElement.DataOffset = ID < 2 ? ID * 8 : (ID - 2) * 16;
  }
  FemeStageLayout InputLayout{};
  InputLayout.Elements = InputElements;
  InputLayout.ElementCount = 2;
  FemeStageLayout OutputLayout{};
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 4;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_TRUE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (unsigned QuadCount : {1u, 3u})
      for (bool Vertical : {false, true}) {
        SCOPED_TRACE(testing::Message()
                     << "wave=" << WaveSize << " quads=" << QuadCount
                     << " vertical=" << Vertical);
        std::vector<float> Inputs(16 * QuadCount);
        for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
          Inputs[Lane * 4] = Vertical ? 0.5f : (Lane & 1) ? 0.5f : 0.0f;
          Inputs[Lane * 4 + 1] = Vertical ? (Lane & 2) ? 0.5f : 0.0f : 0.5f;
        }
        std::vector<float> Outputs(24 * QuadCount + 2, -42.0f);
        std::vector<FemeFragmentInvocation> Invocations(QuadCount);
        std::vector<FemeFragmentResult> Results(QuadCount);
        for (auto &Invocation : Invocations) {
          Invocation.LiveMask = 0xf;
          Invocation.SideEffectMask = 0x5;
        }
        FragmentResources Resources;
        Resources.ImageHeap = ArrayRef<FemeImageDescriptor>(&Image, 1);
        Resources.SamplerHeap = ArrayRef<FemeSamplerDescriptor>(&Sampler, 1);
        Resources.InputLayout = &InputLayout;
        Resources.Inputs = Inputs.data();
        Resources.OutputLayout = &OutputLayout;
        Resources.Outputs = Outputs.data() + 1;
        Resources.Invocations = Invocations;
        Resources.Results = Results;
        auto Prepared = PreparedFragmentBatch::create(
            (*Stage)->getResourceInfo(), Resources);
        for (unsigned Repeat = 0; Repeat < 3; ++Repeat) {
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
            Inputs[Lane * 4 + 2] = float((Lane / 2 + Repeat) % 3) - 1.0f;
            Inputs[Lane * 4 + 3] = ((Lane / 2 + Repeat) & 1) ? 2.0f : 0.0f;
          }
          std::fill(Outputs.begin(), Outputs.end(), -42.0f);
          ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
          EXPECT_EQ(Outputs.front(), -42.0f);
          EXPECT_EQ(Outputs.back(), -42.0f);
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
            unsigned BiasedMip = unsigned(1.0f + Inputs[Lane * 4 + 2]);
            unsigned ClampedMip =
                std::max(BiasedMip, unsigned(Inputs[Lane * 4 + 3]));
            auto Expected = [&](unsigned Mip, unsigned Component) {
              int Size = 4 >> Mip;
              int X = std::clamp(int(Inputs[Lane * 4] * Size) + 1, 0, Size - 1);
              int Y =
                  std::clamp(int(Inputs[Lane * 4 + 1] * Size) - 1, 0, Size - 1);
              return float(1000 * Component + 100 * Mip + 10 * Y + X + 1);
            };
            for (unsigned Component = 0; Component < 6; ++Component) {
              unsigned Mip = Component < 4    ? BiasedMip
                             : Component == 4 ? 1
                                              : ClampedMip;
              EXPECT_EQ(Outputs[1 + Lane * 6 + Component],
                        (Lane & 1)
                            ? -42.0f
                            : Expected(Mip, Component < 4 ? Component : 0));
            }
          }
          for (const auto &Result : Results) {
            EXPECT_EQ(Result.LiveMask, 0xfu);
            EXPECT_EQ(Result.SideEffectMask, 0x5u);
          }
        }
      }
  }
}

TEST(CompiledStageTest, FragmentArrayBiasedSamplingSelectsLayerMipAndOffsets) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %u = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %v = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %layer = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %bias = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
      %clamp = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 0)
      %c0 = insertelement <3 x float> poison, float %u, i32 0
      %c1 = insertelement <3 x float> %c0, float %v, i32 1
      %coord = insertelement <3 x float> %c1, float %layer, i32 2
      %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 7) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_7t(i32 0)
      %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
      %biased = call <4 x float> @llvm.dx.resource.samplebias.v4f32.tdx.Texture_v4f32_0_0_0_7t.tdx.Sampler_0t.v3f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 7) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, float %bias, <2 x i32> <i32 1, i32 -1>)
      %base = call float @llvm.dx.resource.samplebias.f32.tdx.Texture_v4f32_0_0_0_7t.tdx.Sampler_0t.v3f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 7) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, float 0.0, <2 x i32> <i32 1, i32 -1>)
      %clamped = call <2 x float> @llvm.dx.resource.samplebias.clamp.v2f32.tdx.Texture_v4f32_0_0_0_7t.tdx.Sampler_0t.v3f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 7) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, float %bias, <2 x i32> <i32 1, i32 -1>, float %clamp)
      %a = extractelement <4 x float> %biased, i32 3
      %g = extractelement <2 x float> %clamped, i32 1
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %a, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %base, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float %g, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 7) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_7t(i32)
    declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
    declare <4 x float> @llvm.dx.resource.samplebias.v4f32.tdx.Texture_v4f32_0_0_0_7t.tdx.Sampler_0t.v3f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 7), target("dx.Sampler", 0), <3 x float>, float, <2 x i32>)
    declare float @llvm.dx.resource.samplebias.f32.tdx.Texture_v4f32_0_0_0_7t.tdx.Sampler_0t.v3f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 7), target("dx.Sampler", 0), <3 x float>, float, <2 x i32>)
    declare <2 x float> @llvm.dx.resource.samplebias.clamp.v2f32.tdx.Texture_v4f32_0_0_0_7t.tdx.Sampler_0t.v3f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 7), target("dx.Sampler", 0), <3 x float>, float, <2 x i32>, float)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  auto Color = [](unsigned Layer, unsigned Mip, unsigned X, unsigned Y,
                  unsigned Component) {
    return float(10000 * Layer + 1000 * Component +
                 100 * (Layer ? 2 - Mip : Mip) + 10 * Y + X + 1);
  };
  std::vector<float> Texels(168);
  unsigned Offset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned Size = 4u >> Mip;
    for (unsigned Layer = 0; Layer < 2; ++Layer)
      for (unsigned Y = 0; Y < Size; ++Y)
        for (unsigned X = 0; X < Size; ++X)
          for (unsigned C = 0; C < 4; ++C)
            Texels[Offset + ((Layer * Size + Y) * Size + X) * 4 + C] =
                Color(Layer, Mip, X, Y, C);
    Offset += 2 * Size * Size * 4;
  }
  FemeImageSubresourceLayout Mips[] = {
      {0, 64, 256, 0}, {512, 32, 64, 0}, {640, 16, 16, 0}};
  FemeImageDescriptor Image{};
  Image.Data = Texels.data();
  Image.SizeInBytes = Texels.size() * sizeof(float);
  Image.Dimension = static_cast<uint32_t>(ImageDimension::Texture2DArray);
  Image.Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Image.Width = Image.Height = 4;
  Image.Depth = Image.PlaneCount = Image.SampleCount = 1;
  Image.ArrayLayers = 2;
  Image.MipLevels = Image.MipLayoutCount = 3;
  Image.MipLayouts = Mips;
  Image.Flags = FEME_IMAGE_SAMPLED;
  FemeSamplerDescriptor Sampler{};
  Sampler.MaxLod = 2.0f;
  Sampler.AddressU = Sampler.AddressV =
      static_cast<uint32_t>(SamplerAddressMode::ClampToEdge);

  EntrySignature Sig;
  FemeStageElement InputElements[2]{};
  FemeStageElement OutputElements[3]{};
  for (unsigned ID = 0; ID < 3; ++ID) {
    auto Element = ID < 2 ? makeFloatInput(ID) : makeFloatOutput(ID);
    Element.ComponentCount = ID == 1 ? 2 : 3;
    Sig.Elements.push_back(Element);
    FemeStageElement &LayoutElement =
        ID < 2 ? InputElements[ID] : OutputElements[ID];
    LayoutElement.ElementID = ID;
    LayoutElement.ComponentCount = Element.ComponentCount;
    LayoutElement.RowCount = 1;
    LayoutElement.ComponentStride = 4;
    LayoutElement.InvocationStride = ID < 2 ? 20 : 12;
    LayoutElement.DataOffset = ID == 1 ? 12 : 0;
  }
  FemeStageLayout InputLayout{};
  InputLayout.Elements = InputElements;
  InputLayout.ElementCount = 2;
  FemeStageLayout OutputLayout{};
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 3;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_TRUE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (unsigned QuadCount : {1u, 3u})
      for (bool Vertical : {false, true}) {
        SCOPED_TRACE(testing::Message()
                     << "wave=" << WaveSize << " quads=" << QuadCount
                     << " vertical=" << Vertical);
        std::vector<float> Inputs(20 * QuadCount);
        for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
          Inputs[Lane * 5] = Vertical ? 0.5f : (Lane & 1) ? 0.5f : 0.0f;
          Inputs[Lane * 5 + 1] = Vertical ? (Lane & 2) ? 0.5f : 0.0f : 0.5f;
        }
        std::vector<float> Outputs(12 * QuadCount + 2, -42.0f);
        std::vector<FemeFragmentInvocation> Invocations(QuadCount);
        std::vector<FemeFragmentResult> Results(QuadCount);
        for (auto &Invocation : Invocations) {
          Invocation.LiveMask = 0xf;
          Invocation.SideEffectMask = 0x5;
        }
        FragmentResources Resources;
        Resources.ImageHeap = ArrayRef<FemeImageDescriptor>(&Image, 1);
        Resources.SamplerHeap = ArrayRef<FemeSamplerDescriptor>(&Sampler, 1);
        Resources.InputLayout = &InputLayout;
        Resources.Inputs = Inputs.data();
        Resources.OutputLayout = &OutputLayout;
        Resources.Outputs = Outputs.data() + 1;
        Resources.Invocations = Invocations;
        Resources.Results = Results;
        auto Prepared = PreparedFragmentBatch::create(
            (*Stage)->getResourceInfo(), Resources);
        for (unsigned Repeat = 0; Repeat < 3; ++Repeat) {
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
            Inputs[Lane * 5 + 2] = float((Lane ^ (Lane >> 1) ^ Repeat) & 1);
            Inputs[Lane * 5 + 3] = float((Lane / 2 + Repeat) % 3) - 1.0f;
            Inputs[Lane * 5 + 4] = ((Lane / 2 + Repeat) & 1) ? 2.0f : 0.0f;
          }
          std::fill(Outputs.begin(), Outputs.end(), -42.0f);
          ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
          EXPECT_EQ(Outputs.front(), -42.0f);
          EXPECT_EQ(Outputs.back(), -42.0f);
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
            unsigned BiasedMip = unsigned(1.0f + Inputs[Lane * 5 + 3]);
            unsigned ClampedMip =
                std::max(BiasedMip, unsigned(Inputs[Lane * 5 + 4]));
            for (unsigned Output = 0; Output < 3; ++Output) {
              unsigned Mip = Output == 0   ? BiasedMip
                             : Output == 1 ? 1
                                           : ClampedMip;
              int Size = 4 >> Mip;
              unsigned X =
                  std::clamp(int(Inputs[Lane * 5] * Size) + 1, 0, Size - 1);
              unsigned Y =
                  std::clamp(int(Inputs[Lane * 5 + 1] * Size) - 1, 0, Size - 1);
              unsigned Component = Output == 0 ? 3 : Output == 1 ? 0 : 1;
              EXPECT_EQ(Outputs[1 + Lane * 3 + Output],
                        (Lane & 1) ? -42.0f
                                   : Color(unsigned(Inputs[Lane * 5 + 2]), Mip,
                                           X, Y, Component));
            }
          }
          for (const auto &Result : Results) {
            EXPECT_EQ(Result.LiveMask, 0xfu);
            EXPECT_EQ(Result.SideEffectMask, 0x5u);
          }
        }
      }
  }
}

TEST(CompiledStageTest,
     Fragment3DImplicitSamplingSelectsMipOffsetsAndComponents) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %u = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %v = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %w = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %c0 = insertelement <3 x float> poison, float %u, i32 0
      %c1 = insertelement <3 x float> %c0, float %v, i32 1
      %coord = insertelement <3 x float> %c1, float %w, i32 2
      %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 4) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_4t(i32 0)
      %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
      %r = call float @llvm.dx.resource.sample.f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, <3 x i32> <i32 1, i32 -1, i32 1>)
      %rg = call <2 x float> @llvm.dx.resource.sample.v2f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, <3 x i32> <i32 -1, i32 1, i32 -1>)
      %rgb = call <3 x float> @llvm.dx.resource.sample.v3f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, <3 x i32> <i32 1, i32 -1, i32 1>)
      %rgba = call <4 x float> @llvm.dx.resource.sample.v4f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, <3 x i32> <i32 1, i32 -1, i32 1>)
      %g = extractelement <2 x float> %rg, i32 1
      %b = extractelement <3 x float> %rgb, i32 2
      %a = extractelement <4 x float> %rgba, i32 3
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %r, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %g, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %b, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float %a, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 4) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_4t(i32)
    declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
    declare float @llvm.dx.resource.sample.f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4), target("dx.Sampler", 0), <3 x float>, <3 x i32>)
    declare <2 x float> @llvm.dx.resource.sample.v2f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4), target("dx.Sampler", 0), <3 x float>, <3 x i32>)
    declare <3 x float> @llvm.dx.resource.sample.v3f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4), target("dx.Sampler", 0), <3 x float>, <3 x i32>)
    declare <4 x float> @llvm.dx.resource.sample.v4f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4), target("dx.Sampler", 0), <3 x float>, <3 x i32>)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  auto Color = [](unsigned Mip, unsigned X, unsigned Y, unsigned Z,
                  unsigned C) {
    return float(10000 * C + 1000 * Mip + 100 * Z + 10 * Y + X + 1);
  };
  std::vector<float> Texels(292);
  unsigned Offset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned Size = 4u >> Mip;
    for (unsigned Z = 0; Z < Size; ++Z)
      for (unsigned Y = 0; Y < Size; ++Y)
        for (unsigned X = 0; X < Size; ++X)
          for (unsigned C = 0; C < 4; ++C)
            Texels[Offset + ((Z * Size + Y) * Size + X) * 4 + C] =
                Color(Mip, X, Y, Z, C);
    Offset += Size * Size * Size * 4;
  }
  FemeImageSubresourceLayout Mips[] = {
      {0, 64, 256, 0}, {1024, 32, 64, 0}, {1152, 16, 16, 0}};
  FemeImageDescriptor Image{};
  Image.Data = Texels.data();
  Image.SizeInBytes = Texels.size() * sizeof(float);
  Image.Dimension = static_cast<uint32_t>(ImageDimension::Texture3D);
  Image.Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Image.Width = Image.Height = Image.Depth = 4;
  Image.ArrayLayers = Image.PlaneCount = Image.SampleCount = 1;
  Image.MipLevels = Image.MipLayoutCount = 3;
  Image.MipLayouts = Mips;
  Image.Flags = FEME_IMAGE_SAMPLED;
  FemeSamplerDescriptor Sampler{};
  Sampler.MaxLod = 2.0f;
  Sampler.AddressU = Sampler.AddressV = Sampler.AddressW =
      static_cast<uint32_t>(SamplerAddressMode::ClampToEdge);
  EntrySignature Sig;
  auto Input = makeFloatInput(0);
  auto Output = makeFloatOutput(1);
  Input.ComponentCount = 3;
  Output.ComponentCount = 4;
  Sig.Elements.push_back(Input);
  Sig.Elements.push_back(Output);
  FemeStageElement InputElement{}, OutputElements[2]{};
  InputElement.ElementID = 0;
  InputElement.ComponentCount = 3;
  InputElement.RowCount = 1;
  InputElement.ComponentStride = 4;
  InputElement.InvocationStride = 12;
  OutputElements[1] = InputElement;
  OutputElements[1].ElementID = 1;
  OutputElements[1].ComponentCount = 4;
  OutputElements[1].InvocationStride = 16;
  FemeStageLayout InputLayout{}, OutputLayout{};
  InputLayout.Elements = &InputElement;
  InputLayout.ElementCount = 1;
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 2;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_TRUE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (unsigned QuadCount : {1u, 3u})
      for (unsigned Axis : {0u, 1u, 2u})
        for (bool Vertical : {false, true})
          for (bool Negative : {false, true})
            for (unsigned Mip : {0u, 1u, 2u}) {
              SCOPED_TRACE(testing::Message()
                           << "wave=" << WaveSize << " quads=" << QuadCount
                           << " axis=" << Axis << " vertical=" << Vertical
                           << " negative=" << Negative << " mip=" << Mip);
              std::vector<float> Inputs(12 * QuadCount);
              std::vector<float> Outputs(16 * QuadCount + 2, -42.0f);
              std::vector<FemeFragmentInvocation> Invocations(QuadCount);
              std::vector<FemeFragmentResult> Results(QuadCount);
              for (auto &Invocation : Invocations) {
                Invocation.LiveMask = 0xf;
                Invocation.SideEffectMask = 0x5;
              }
              FragmentResources Resources;
              Resources.ImageHeap = ArrayRef<FemeImageDescriptor>(&Image, 1);
              Resources.SamplerHeap =
                  ArrayRef<FemeSamplerDescriptor>(&Sampler, 1);
              Resources.InputLayout = &InputLayout;
              Resources.Inputs = Inputs.data();
              Resources.OutputLayout = &OutputLayout;
              Resources.Outputs = Outputs.data() + 1;
              Resources.Invocations = Invocations;
              Resources.Results = Results;
              auto Prepared = PreparedFragmentBatch::create(
                  (*Stage)->getResourceInfo(), Resources);
              for (unsigned Repeat = 0; Repeat < 3; ++Repeat) {
                float Gradient = (Negative ? -0.25f : 0.25f) * float(1u << Mip);
                for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane)
                  for (unsigned C = 0; C < 3; ++C)
                    Inputs[Lane * 3 + C] =
                        (Repeat & 1 ? 0.625f : 0.125f) +
                        (C == Axis && (Lane & (Vertical ? 2 : 1)) ? Gradient
                                                                  : 0.0f);
                std::fill(Outputs.begin(), Outputs.end(), -42.0f);
                ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared),
                                  Succeeded());
                EXPECT_EQ(Outputs.front(), -42.0f);
                EXPECT_EQ(Outputs.back(), -42.0f);
                for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane)
                  for (unsigned C = 0; C < 4; ++C) {
                    int Size = 4 >> Mip;
                    int Sign = C == 1 ? -1 : 1;
                    unsigned X = std::clamp(
                        int(std::floor(Inputs[Lane * 3] * Size)) + Sign, 0,
                        Size - 1);
                    unsigned Y = std::clamp(
                        int(std::floor(Inputs[Lane * 3 + 1] * Size)) - Sign, 0,
                        Size - 1);
                    unsigned Z = std::clamp(
                        int(std::floor(Inputs[Lane * 3 + 2] * Size)) + Sign, 0,
                        Size - 1);
                    EXPECT_EQ(Outputs[1 + Lane * 4 + C],
                              Lane & 1 ? -42.0f : Color(Mip, X, Y, Z, C));
                  }
                for (const auto &Result : Results) {
                  EXPECT_EQ(Result.LiveMask, 0xfu);
                  EXPECT_EQ(Result.SideEffectMask, 0x5u);
                }
              }
            }
  }
}

TEST(CompiledStageTest,
     Fragment2DLoadsPreserveExtentsLayersMipsAndHelperMasks) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %xf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %yf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %lf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %mf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 3, i32 0)
      %x = fptosi float %xf to i32
      %y = fptosi float %yf to i32
      %layer = fptosi float %lf to i32
      %mip = fptosi float %mf to i32
      %c0 = insertelement <2 x i32> poison, i32 %x, i32 0
      %coord = insertelement <2 x i32> %c0, i32 %y, i32 1
      %a0 = insertelement <3 x i32> poison, i32 %x, i32 0
      %a1 = insertelement <3 x i32> %a0, i32 %y, i32 1
      %ac = insertelement <3 x i32> %a1, i32 %layer, i32 2
      %t = call target("dx.Texture", float, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_2t(i32 0)
      %a = call target("dx.Texture", float, 0, 0, 0, 7) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_7t(i32 1)
      %p = call float @llvm.dx.resource.load.level.f32.tdx.Texture_f32_0_0_0_2t.v2i32.i32.v2i32(target("dx.Texture", float, 0, 0, 0, 2) %t, <2 x i32> %coord, i32 %mip, <2 x i32> <i32 1, i32 -1>)
      %v = call float @llvm.dx.resource.load.level.f32.tdx.Texture_f32_0_0_0_7t.v3i32.i32.v2i32(target("dx.Texture", float, 0, 0, 0, 7) %a, <3 x i32> %ac, i32 %mip, <2 x i32> <i32 1, i32 -1>)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %p, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %v, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    declare target("dx.Texture", float, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_2t(i32)
    declare target("dx.Texture", float, 0, 0, 0, 7) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_7t(i32)
    declare float @llvm.dx.resource.load.level.f32.tdx.Texture_f32_0_0_0_2t.v2i32.i32.v2i32(target("dx.Texture", float, 0, 0, 0, 2), <2 x i32>, i32, <2 x i32>)
    declare float @llvm.dx.resource.load.level.f32.tdx.Texture_f32_0_0_0_7t.v3i32.i32.v2i32(target("dx.Texture", float, 0, 0, 0, 7), <3 x i32>, i32, <2 x i32>)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  auto Color = [](unsigned Layer, unsigned Mip, unsigned X, unsigned Y) {
    return float(1000 * Layer + 100 * Mip + 10 * Y + X + 1);
  };
  float PlainTexels[11], ArrayTexels[22];
  unsigned PlainOffset = 0, ArrayOffset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned Width = 4 >> Mip, Height = Mip == 0 ? 2 : 1;
    for (unsigned Layer = 0; Layer < 2; ++Layer)
      for (unsigned Y = 0; Y < Height; ++Y)
        for (unsigned X = 0; X < Width; ++X) {
          ArrayTexels[ArrayOffset + (Layer * Height + Y) * Width + X] =
              Color(Layer, Mip, X, Y);
          if (Layer == 0)
            PlainTexels[PlainOffset + Y * Width + X] = Color(0, Mip, X, Y);
        }
    PlainOffset += Width * Height;
    ArrayOffset += Width * Height * 2;
  }
  FemeImageSubresourceLayout PlainMips[] = {
      {0, 16, 32, 0}, {32, 8, 8, 0}, {40, 4, 4, 0}};
  FemeImageSubresourceLayout ArrayMips[] = {
      {0, 16, 32, 0}, {64, 8, 8, 0}, {80, 4, 4, 0}};
  FemeImageDescriptor Images[2]{};
  Images[0].Data = PlainTexels;
  Images[0].SizeInBytes = sizeof(PlainTexels);
  Images[0].Dimension = static_cast<uint32_t>(ImageDimension::Texture2D);
  Images[0].Format = static_cast<uint32_t>(ResourceFormat::R32_FLOAT);
  Images[0].Width = 4;
  Images[0].Height = 2;
  Images[0].Depth = Images[0].ArrayLayers = Images[0].PlaneCount =
      Images[0].SampleCount = 1;
  Images[0].MipLevels = Images[0].MipLayoutCount = 3;
  Images[0].MipLayouts = PlainMips;
  Images[0].Flags = FEME_IMAGE_SAMPLED;
  Images[1] = Images[0];
  Images[1].Data = ArrayTexels;
  Images[1].SizeInBytes = sizeof(ArrayTexels);
  Images[1].Dimension = static_cast<uint32_t>(ImageDimension::Texture2DArray);
  Images[1].ArrayLayers = 2;
  Images[1].MipLayouts = ArrayMips;
  EntrySignature Sig;
  auto Input = makeFloatInput(0);
  auto Output = makeFloatOutput(1);
  Input.ComponentCount = 4;
  Output.ComponentCount = 2;
  Sig.Elements = {Input, Output};
  FemeStageElement InputElement{}, OutputElements[2]{};
  InputElement.ComponentCount = 4;
  InputElement.RowCount = 1;
  InputElement.ComponentStride = 4;
  InputElement.InvocationStride = 16;
  OutputElements[1] = InputElement;
  OutputElements[1].ElementID = 1;
  OutputElements[1].ComponentCount = 2;
  OutputElements[1].InvocationStride = 8;
  FemeStageLayout InputLayout{}, OutputLayout{};
  InputLayout.Elements = &InputElement;
  InputLayout.ElementCount = 1;
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 2;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_FALSE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (unsigned QuadCount : {1u, 3u}) {
      std::vector<float> Inputs(16 * QuadCount);
      std::vector<float> Outputs(8 * QuadCount + 2, -42.0f);
      std::vector<FemeFragmentInvocation> Invocations(QuadCount);
      std::vector<FemeFragmentResult> Results(QuadCount);
      for (auto &Invocation : Invocations) {
        Invocation.LiveMask = 0xf;
        Invocation.SideEffectMask = 0x5;
      }
      FragmentResources Resources;
      Resources.ImageHeap = Images;
      Resources.InputLayout = &InputLayout;
      Resources.Inputs = Inputs.data();
      Resources.OutputLayout = &OutputLayout;
      Resources.Outputs = Outputs.data() + 1;
      Resources.Invocations = Invocations;
      Resources.Results = Results;
      auto Prepared =
          PreparedFragmentBatch::create((*Stage)->getResourceInfo(), Resources);
      for (unsigned Repeat = 0; Repeat < 7; ++Repeat) {
        SCOPED_TRACE(testing::Message() << "wave=" << WaveSize << " quads="
                                        << QuadCount << " repeat=" << Repeat);
        for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
          int Mip = int((Lane / 2 + Repeat) % 3);
          int Width = 4 >> Mip, Height = Mip == 0 ? 2 : 1;
          int X = -1, Y = 1, Layer = int((Lane / 2 + Repeat) % 2);
          if (Repeat == 1) {
            X = Width - 2;
            Y = Height;
          } else if (Repeat == 2)
            X = Width - 1;
          else if (Repeat == 3)
            Y = Height + 1;
          else if (Repeat == 4)
            Layer = Lane & 2 ? 2 : -1;
          else if (Repeat == 5)
            Mip = Lane & 2 ? 3 : -1;
          else if (Repeat == 6) {
            X = Lane & 2 ? -2 : -1;
            Y = Lane & 2 ? 1 : 0;
          }
          Inputs[Lane * 4] = float(X);
          Inputs[Lane * 4 + 1] = float(Y);
          Inputs[Lane * 4 + 2] = float(Layer);
          Inputs[Lane * 4 + 3] = float(Mip);
        }
        std::fill(Outputs.begin(), Outputs.end(), -42.0f);
        ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
        EXPECT_EQ(Outputs.front(), -42.0f);
        EXPECT_EQ(Outputs.back(), -42.0f);
        for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane)
          for (unsigned C = 0; C < 2; ++C) {
            int X = int(Inputs[Lane * 4]) + 1;
            int Y = int(Inputs[Lane * 4 + 1]) - 1;
            int Layer = C ? int(Inputs[Lane * 4 + 2]) : 0;
            int Mip = int(Inputs[Lane * 4 + 3]);
            float Expected = 0.0f;
            if (Mip >= 0 && Mip < 3 && Layer >= 0 && Layer < 2 && X >= 0 &&
                X < (4 >> Mip) && Y >= 0 && Y < (Mip == 0 ? 2 : 1))
              Expected = Color(Layer, Mip, X, Y);
            EXPECT_EQ(Outputs[1 + Lane * 2 + C], Lane & 1 ? -42.0f : Expected);
          }
        for (const auto &Result : Results) {
          EXPECT_EQ(Result.LiveMask, 0xfu);
          EXPECT_EQ(Result.SideEffectMask, 0x5u);
        }
      }
    }
  }
}

TEST(CompiledStageTest, Fragment1DLoadsPreserveLayersMipsBoundsAndHelperMasks) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %xf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %lf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %mf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %x = fptosi float %xf to i32
      %layer = fptosi float %lf to i32
      %mip = fptosi float %mf to i32
      %c0 = insertelement <2 x i32> poison, i32 %x, i32 0
      %coord = insertelement <2 x i32> %c0, i32 %layer, i32 1
      %t = call target("dx.Texture", float, 0, 0, 0, 1) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_1t(i32 0)
      %a = call target("dx.Texture", float, 0, 0, 0, 6) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_6t(i32 1)
      %p = call float @llvm.dx.resource.load.level.f32.tdx.Texture_f32_0_0_0_1t.i32.i32.i32(target("dx.Texture", float, 0, 0, 0, 1) %t, i32 %x, i32 %mip, i32 1)
      %v = call float @llvm.dx.resource.load.level.f32.tdx.Texture_f32_0_0_0_6t.v2i32.i32.i32(target("dx.Texture", float, 0, 0, 0, 6) %a, <2 x i32> %coord, i32 %mip, i32 -1)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %p, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %v, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    declare target("dx.Texture", float, 0, 0, 0, 1) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_1t(i32)
    declare target("dx.Texture", float, 0, 0, 0, 6) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_6t(i32)
    declare float @llvm.dx.resource.load.level.f32.tdx.Texture_f32_0_0_0_1t.i32.i32.i32(target("dx.Texture", float, 0, 0, 0, 1), i32, i32, i32)
    declare float @llvm.dx.resource.load.level.f32.tdx.Texture_f32_0_0_0_6t.v2i32.i32.i32(target("dx.Texture", float, 0, 0, 0, 6), <2 x i32>, i32, i32)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  float PlainTexels[] = {1, 2, 3, 4, 101, 102, 201};
  float ArrayTexels[] = {1,    2,   3,   4,    1001, 1002, 1003,
                         1004, 101, 102, 1101, 1102, 201,  1201};
  FemeImageSubresourceLayout PlainMips[] = {
      {0, 16, 16, 0}, {16, 8, 8, 0}, {24, 4, 4, 0}};
  FemeImageSubresourceLayout ArrayMips[] = {
      {0, 16, 16, 0}, {32, 8, 8, 0}, {48, 4, 4, 0}};
  FemeImageDescriptor Images[2]{};
  Images[0].Data = PlainTexels;
  Images[0].SizeInBytes = sizeof(PlainTexels);
  Images[0].Dimension = static_cast<uint32_t>(ImageDimension::Texture1D);
  Images[0].Format = static_cast<uint32_t>(ResourceFormat::R32_FLOAT);
  Images[0].Width = 4;
  Images[0].Height = Images[0].Depth = Images[0].ArrayLayers =
      Images[0].PlaneCount = Images[0].SampleCount = 1;
  Images[0].MipLevels = Images[0].MipLayoutCount = 3;
  Images[0].MipLayouts = PlainMips;
  Images[0].Flags = FEME_IMAGE_SAMPLED;
  Images[1] = Images[0];
  Images[1].Data = ArrayTexels;
  Images[1].SizeInBytes = sizeof(ArrayTexels);
  Images[1].Dimension = static_cast<uint32_t>(ImageDimension::Texture1DArray);
  Images[1].ArrayLayers = 2;
  Images[1].MipLayouts = ArrayMips;
  EntrySignature Sig;
  auto Input = makeFloatInput(0);
  auto Output = makeFloatOutput(1);
  Input.ComponentCount = 3;
  Output.ComponentCount = 2;
  Sig.Elements = {Input, Output};
  FemeStageElement InputElement{}, OutputElements[2]{};
  InputElement.ComponentCount = 3;
  InputElement.RowCount = 1;
  InputElement.ComponentStride = 4;
  InputElement.InvocationStride = 12;
  OutputElements[1] = InputElement;
  OutputElements[1].ElementID = 1;
  OutputElements[1].ComponentCount = 2;
  OutputElements[1].InvocationStride = 8;
  FemeStageLayout InputLayout{}, OutputLayout{};
  InputLayout.Elements = &InputElement;
  InputLayout.ElementCount = 1;
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 2;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_FALSE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (unsigned QuadCount : {1u, 3u}) {
      std::vector<float> Inputs(12 * QuadCount);
      std::vector<float> Outputs(8 * QuadCount + 2, -42.0f);
      std::vector<FemeFragmentInvocation> Invocations(QuadCount);
      std::vector<FemeFragmentResult> Results(QuadCount);
      for (auto &Invocation : Invocations) {
        Invocation.LiveMask = 0xf;
        Invocation.SideEffectMask = 0x5;
      }
      FragmentResources Resources;
      Resources.ImageHeap = Images;
      Resources.InputLayout = &InputLayout;
      Resources.Inputs = Inputs.data();
      Resources.OutputLayout = &OutputLayout;
      Resources.Outputs = Outputs.data() + 1;
      Resources.Invocations = Invocations;
      Resources.Results = Results;
      auto Prepared =
          PreparedFragmentBatch::create((*Stage)->getResourceInfo(), Resources);
      for (unsigned Repeat = 0; Repeat < 5; ++Repeat) {
        SCOPED_TRACE(testing::Message() << "wave=" << WaveSize << " quads="
                                        << QuadCount << " repeat=" << Repeat);
        for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
          int Mip = int((Lane / 2 + Repeat) % 3);
          int X = Repeat == 2 ? (Lane & 2 ? (4 >> Mip) + 1 : -2) : 1;
          int Layer = int((Lane / 2 + Repeat) % 2);
          if (Repeat == 3)
            Layer = Lane & 2 ? 2 : -1;
          if (Repeat == 4)
            Mip = Lane & 2 ? 3 : -1;
          Inputs[Lane * 3] = float(X);
          Inputs[Lane * 3 + 1] = float(Layer);
          Inputs[Lane * 3 + 2] = float(Mip);
        }
        std::fill(Outputs.begin(), Outputs.end(), -42.0f);
        ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
        EXPECT_EQ(Outputs.front(), -42.0f);
        EXPECT_EQ(Outputs.back(), -42.0f);
        for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane)
          for (unsigned C = 0; C < 2; ++C) {
            int X = int(Inputs[Lane * 3]) + (C ? -1 : 1);
            int Layer = C ? int(Inputs[Lane * 3 + 1]) : 0;
            int Mip = int(Inputs[Lane * 3 + 2]);
            float Expected = 0.0f;
            if (Mip >= 0 && Mip < 3 && Layer >= 0 && Layer < 2 && X >= 0 &&
                X < (4 >> Mip))
              Expected = float(1000 * Layer + 100 * Mip + X + 1);
            EXPECT_EQ(Outputs[1 + Lane * 2 + C], Lane & 1 ? -42.0f : Expected);
          }
        for (const auto &Result : Results) {
          EXPECT_EQ(Result.LiveMask, 0xfu);
          EXPECT_EQ(Result.SideEffectMask, 0x5u);
        }
      }
    }
  }
}

TEST(CompiledStageTest, Fragment3DLoadsPreserveMipsBoundsAndHelperMasks) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %xf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %yf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %zf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %mf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 3, i32 0)
      %x = fptosi float %xf to i32
      %y = fptosi float %yf to i32
      %z = fptosi float %zf to i32
      %mip = fptosi float %mf to i32
      %c0 = insertelement <3 x i32> poison, i32 %x, i32 0
      %c1 = insertelement <3 x i32> %c0, i32 %y, i32 1
      %coord = insertelement <3 x i32> %c1, i32 %z, i32 2
      %t = call target("dx.Texture", float, 0, 0, 0, 4) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_4t(i32 0)
      %r = call float @llvm.dx.resource.load.level.f32.tdx.Texture_f32_0_0_0_4t.v3i32.i32.v3i32(target("dx.Texture", float, 0, 0, 0, 4) %t, <3 x i32> %coord, i32 %mip, <3 x i32> <i32 1, i32 -1, i32 1>)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %r, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    declare target("dx.Texture", float, 0, 0, 0, 4) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_4t(i32)
    declare float @llvm.dx.resource.load.level.f32.tdx.Texture_f32_0_0_0_4t.v3i32.i32.v3i32(target("dx.Texture", float, 0, 0, 0, 4), <3 x i32>, i32, <3 x i32>)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  float Texels[73];
  std::fill_n(Texels, 64, 1.0f);
  std::fill_n(Texels + 64, 8, 11.0f);
  Texels[72] = 21.0f;
  FemeImageSubresourceLayout Mips[] = {
      {0, 16, 64, 0}, {256, 8, 16, 0}, {288, 4, 4, 0}};
  FemeImageDescriptor Image{};
  Image.Data = Texels;
  Image.SizeInBytes = sizeof(Texels);
  Image.Dimension = static_cast<uint32_t>(ImageDimension::Texture3D);
  Image.Format = static_cast<uint32_t>(ResourceFormat::R32_FLOAT);
  Image.Width = Image.Height = Image.Depth = 4;
  Image.ArrayLayers = Image.PlaneCount = Image.SampleCount = 1;
  Image.MipLevels = Image.MipLayoutCount = 3;
  Image.MipLayouts = Mips;
  Image.Flags = FEME_IMAGE_SAMPLED;
  EntrySignature Sig;
  auto Input = makeFloatInput(0);
  Input.ComponentCount = 4;
  Sig.Elements.push_back(Input);
  Sig.Elements.push_back(makeFloatOutput(1));
  FemeStageElement InputElement{}, OutputElements[2]{};
  InputElement.ElementID = 0;
  InputElement.ComponentCount = 4;
  InputElement.RowCount = 1;
  InputElement.ComponentStride = 4;
  InputElement.InvocationStride = 16;
  OutputElements[1] = InputElement;
  OutputElements[1].ElementID = 1;
  OutputElements[1].ComponentCount = 1;
  OutputElements[1].InvocationStride = 4;
  FemeStageLayout InputLayout{}, OutputLayout{};
  InputLayout.Elements = &InputElement;
  InputLayout.ElementCount = 1;
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 2;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_FALSE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (unsigned QuadCount : {1u, 3u})
      for (unsigned Axis = 0; Axis < 3; ++Axis) {
        std::vector<float> Inputs(16 * QuadCount);
        std::vector<float> Outputs(4 * QuadCount + 2, -42.0f);
        std::vector<FemeFragmentInvocation> Invocations(QuadCount);
        std::vector<FemeFragmentResult> Results(QuadCount);
        for (auto &Invocation : Invocations) {
          Invocation.LiveMask = 0xf;
          Invocation.SideEffectMask = 0x5;
        }
        FragmentResources Resources;
        Resources.ImageHeap = ArrayRef<FemeImageDescriptor>(&Image, 1);
        Resources.InputLayout = &InputLayout;
        Resources.Inputs = Inputs.data();
        Resources.OutputLayout = &OutputLayout;
        Resources.Outputs = Outputs.data() + 1;
        Resources.Invocations = Invocations;
        Resources.Results = Results;
        auto Prepared = PreparedFragmentBatch::create(
            (*Stage)->getResourceInfo(), Resources);
        for (unsigned Repeat = 0; Repeat < 3; ++Repeat) {
          SCOPED_TRACE(testing::Message()
                       << "wave=" << WaveSize << " quads=" << QuadCount
                       << " axis=" << Axis << " repeat=" << Repeat);
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
            unsigned Mip = (Lane / 2 + Repeat) % 3;
            int Size = 4 >> Mip;
            for (unsigned C = 0; C < 3; ++C) {
              int Coord = Repeat == 2 ? Size - 1 : 0;
              if (Repeat == 1 && C == Axis)
                Coord = Lane & 2 ? Size : -1;
              Inputs[Lane * 4 + C] = float(Coord - (C == 1 ? -1 : 1));
            }
            Inputs[Lane * 4 + 3] = float(Mip);
          }
          std::fill(Outputs.begin(), Outputs.end(), -42.0f);
          ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
          EXPECT_EQ(Outputs.front(), -42.0f);
          EXPECT_EQ(Outputs.back(), -42.0f);
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane)
            EXPECT_EQ(Outputs[1 + Lane],
                      Lane & 1      ? -42.0f
                      : Repeat == 1 ? 0.0f
                                    : 10.0f * Inputs[Lane * 4 + 3] + 1.0f);
          for (const auto &Result : Results) {
            EXPECT_EQ(Result.LiveMask, 0xfu);
            EXPECT_EQ(Result.SideEffectMask, 0x5u);
          }
        }
      }
  }
}

TEST(CompiledStageTest,
     FragmentInteger1DLoadsPreserveLayersMipsAndHelperMasks) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %xf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %lf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %mf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %x = fptosi float %xf to i32
      %layer = fptosi float %lf to i32
      %mip = fptosi float %mf to i32
      %c0 = insertelement <2 x i32> poison, i32 %x, i32 0
      %coord = insertelement <2 x i32> %c0, i32 %layer, i32 1
      %t = call target("dx.Texture", i32, 0, 0, 0, 1) @llvm.dx.resource.handlefromheap.tdx.Texture_i32_0_0_0_1t(i32 0)
      %a = call target("dx.Texture", i32, 0, 0, 0, 6) @llvm.dx.resource.handlefromheap.tdx.Texture_i32_0_0_0_6t(i32 1)
      %p = call i32 @llvm.dx.resource.load.level.i32.tdx.Texture_i32_0_0_0_1t.i32.i32.i32(target("dx.Texture", i32, 0, 0, 0, 1) %t, i32 %x, i32 %mip, i32 1)
      %v = call i32 @llvm.dx.resource.load.level.i32.tdx.Texture_i32_0_0_0_6t.v2i32.i32.i32(target("dx.Texture", i32, 0, 0, 0, 6) %a, <2 x i32> %coord, i32 %mip, i32 -1)
      call void @feme.stage.output.store.i32(i32 1, i32 0, i32 0, i32 %p, i32 0)
      call void @feme.stage.output.store.i32(i32 1, i32 0, i32 1, i32 %v, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.i32(i32, i32, i32, i32, i32)
    declare target("dx.Texture", i32, 0, 0, 0, 1) @llvm.dx.resource.handlefromheap.tdx.Texture_i32_0_0_0_1t(i32)
    declare target("dx.Texture", i32, 0, 0, 0, 6) @llvm.dx.resource.handlefromheap.tdx.Texture_i32_0_0_0_6t(i32)
    declare i32 @llvm.dx.resource.load.level.i32.tdx.Texture_i32_0_0_0_1t.i32.i32.i32(target("dx.Texture", i32, 0, 0, 0, 1), i32, i32, i32)
    declare i32 @llvm.dx.resource.load.level.i32.tdx.Texture_i32_0_0_0_6t.v2i32.i32.i32(target("dx.Texture", i32, 0, 0, 0, 6), <2 x i32>, i32, i32)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  auto Color = [](unsigned Layer, unsigned Mip, unsigned X) {
    return 0x80000001u + 1000 * Layer + 100 * Mip + X;
  };
  uint32_t PlainTexels[7], ArrayTexels[14];
  unsigned PlainOffset = 0, ArrayOffset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned Size = 4 >> Mip;
    for (unsigned Layer = 0; Layer < 2; ++Layer)
      for (unsigned X = 0; X < Size; ++X) {
        ArrayTexels[ArrayOffset + Layer * Size + X] = Color(Layer, Mip, X);
        if (Layer == 0)
          PlainTexels[PlainOffset + X] = Color(0, Mip, X);
      }
    PlainOffset += Size;
    ArrayOffset += Size * 2;
  }
  FemeImageSubresourceLayout PlainMips[] = {
      {0, 16, 16, 0}, {16, 8, 8, 0}, {24, 4, 4, 0}};
  FemeImageSubresourceLayout ArrayMips[] = {
      {0, 16, 16, 0}, {32, 8, 8, 0}, {48, 4, 4, 0}};
  FemeImageDescriptor Images[2]{};
  Images[0].Data = PlainTexels;
  Images[0].SizeInBytes = sizeof(PlainTexels);
  Images[0].Dimension = static_cast<uint32_t>(ImageDimension::Texture1D);
  Images[0].Width = 4;
  Images[0].Height = Images[0].Depth = Images[0].ArrayLayers =
      Images[0].PlaneCount = Images[0].SampleCount = 1;
  Images[0].MipLevels = Images[0].MipLayoutCount = 3;
  Images[0].MipLayouts = PlainMips;
  Images[0].Flags = FEME_IMAGE_SAMPLED;
  Images[1] = Images[0];
  Images[1].Data = ArrayTexels;
  Images[1].SizeInBytes = sizeof(ArrayTexels);
  Images[1].Dimension = static_cast<uint32_t>(ImageDimension::Texture1DArray);
  Images[1].ArrayLayers = 2;
  Images[1].MipLayouts = ArrayMips;
  EntrySignature Sig;
  auto Input = makeFloatInput(0);
  auto Output = makeFloatOutput(1);
  Input.ComponentCount = 3;
  Output.ComponentCount = 2;
  Output.ComponentType = SignatureComponentType::UInt;
  Sig.Elements = {Input, Output};
  FemeStageElement InputElement{}, OutputElements[2]{};
  InputElement.ComponentCount = 3;
  InputElement.RowCount = 1;
  InputElement.ComponentStride = 4;
  InputElement.InvocationStride = 12;
  OutputElements[1] = InputElement;
  OutputElements[1].ElementID = 1;
  OutputElements[1].ComponentCount = 2;
  OutputElements[1].InvocationStride = 8;
  FemeStageLayout InputLayout{}, OutputLayout{};
  InputLayout.Elements = &InputElement;
  InputLayout.ElementCount = 1;
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 2;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_FALSE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (auto Format : {ResourceFormat::R32_SINT, ResourceFormat::R32_UINT})
      for (unsigned QuadCount : {1u, 3u}) {
        Images[0].Format = Images[1].Format = static_cast<uint32_t>(Format);
        std::vector<float> Inputs(12 * QuadCount);
        std::vector<uint32_t> Outputs(8 * QuadCount + 2, 42);
        std::vector<FemeFragmentInvocation> Invocations(QuadCount);
        std::vector<FemeFragmentResult> Results(QuadCount);
        for (auto &Invocation : Invocations) {
          Invocation.LiveMask = 0xf;
          Invocation.SideEffectMask = 0x5;
        }
        FragmentResources Resources;
        Resources.ImageHeap = Images;
        Resources.InputLayout = &InputLayout;
        Resources.Inputs = Inputs.data();
        Resources.OutputLayout = &OutputLayout;
        Resources.Outputs = Outputs.data() + 1;
        Resources.Invocations = Invocations;
        Resources.Results = Results;
        auto Prepared = PreparedFragmentBatch::create(
            (*Stage)->getResourceInfo(), Resources);
        for (unsigned Repeat = 0; Repeat < 5; ++Repeat) {
          SCOPED_TRACE(testing::Message()
                       << "format=" << Images[0].Format << " wave=" << WaveSize
                       << " quads=" << QuadCount << " repeat=" << Repeat);
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
            int Mip = int((Lane / 2 + Repeat) % 3);
            int X = Repeat == 2 ? (Lane & 2 ? (4 >> Mip) + 1 : -2) : 1;
            int Layer = int((Lane / 2 + Repeat) % 2);
            if (Repeat == 3)
              Layer = Lane & 2 ? 2 : -1;
            if (Repeat == 4)
              Mip = Lane & 2 ? 3 : -1;
            Inputs[Lane * 3] = float(X);
            Inputs[Lane * 3 + 1] = float(Layer);
            Inputs[Lane * 3 + 2] = float(Mip);
          }
          std::fill(Outputs.begin(), Outputs.end(), 42);
          ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
          EXPECT_EQ(Outputs.front(), 42u);
          EXPECT_EQ(Outputs.back(), 42u);
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane)
            for (unsigned C = 0; C < 2; ++C) {
              int X = int(Inputs[Lane * 3]) + (C ? -1 : 1);
              int Layer = C ? int(Inputs[Lane * 3 + 1]) : 0;
              int Mip = int(Inputs[Lane * 3 + 2]);
              uint32_t Expected = 0;
              if (Mip >= 0 && Mip < 3 && Layer >= 0 && Layer < 2 && X >= 0 &&
                  X < (4 >> Mip))
                Expected = Color(Layer, Mip, X);
              EXPECT_EQ(Outputs[1 + Lane * 2 + C], Lane & 1 ? 42u : Expected);
            }
          for (const auto &Result : Results) {
            EXPECT_EQ(Result.LiveMask, 0xfu);
            EXPECT_EQ(Result.SideEffectMask, 0x5u);
          }
        }
      }
  }
}

TEST(CompiledStageTest,
     FragmentInteger2DLoadsPreserveBitsBoundsAndHelperMasks) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %xf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %yf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %lf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %mf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 3, i32 0)
      %x = fptosi float %xf to i32
      %y = fptosi float %yf to i32
      %layer = fptosi float %lf to i32
      %mip = fptosi float %mf to i32
      %a0 = insertelement <3 x i32> poison, i32 %x, i32 0
      %a1 = insertelement <3 x i32> %a0, i32 %y, i32 1
      %coord = insertelement <3 x i32> %a1, i32 %layer, i32 2
      %t = call target("dx.Texture", i32, 0, 0, 0, 7) @llvm.dx.resource.handlefromheap.tdx.Texture_i32_0_0_0_7t(i32 0)
      %v = call i32 @llvm.dx.resource.load.level.i32.tdx.Texture_i32_0_0_0_7t.v3i32.i32.v2i32(target("dx.Texture", i32, 0, 0, 0, 7) %t, <3 x i32> %coord, i32 %mip, <2 x i32> <i32 1, i32 -1>)
      call void @feme.stage.output.store.i32(i32 1, i32 0, i32 0, i32 %v, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.i32(i32, i32, i32, i32, i32)
    declare target("dx.Texture", i32, 0, 0, 0, 7) @llvm.dx.resource.handlefromheap.tdx.Texture_i32_0_0_0_7t(i32)
    declare i32 @llvm.dx.resource.load.level.i32.tdx.Texture_i32_0_0_0_7t.v3i32.i32.v2i32(target("dx.Texture", i32, 0, 0, 0, 7), <3 x i32>, i32, <2 x i32>)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  constexpr uint32_t Bits[] = {0x80000001u, 0xf0000001u, 0x01000001u};
  uint32_t Texels[22];
  unsigned Offset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned Size = (4 >> Mip) * (Mip == 0 ? 2 : 1);
    for (unsigned Layer = 0; Layer < 2; ++Layer)
      std::fill_n(Texels + Offset + Layer * Size, Size,
                  Bits[Mip] + Layer * 256);
    Offset += Size * 2;
  }
  FemeImageSubresourceLayout Mips[] = {
      {0, 16, 32, 0}, {64, 8, 8, 0}, {80, 4, 4, 0}};
  FemeImageDescriptor Image{};
  Image.Data = Texels;
  Image.SizeInBytes = sizeof(Texels);
  Image.Dimension = static_cast<uint32_t>(ImageDimension::Texture2DArray);
  Image.Width = 4;
  Image.Height = Image.ArrayLayers = 2;
  Image.Depth = Image.PlaneCount = Image.SampleCount = 1;
  Image.MipLevels = Image.MipLayoutCount = 3;
  Image.MipLayouts = Mips;
  Image.Flags = FEME_IMAGE_SAMPLED;
  EntrySignature Sig;
  auto Input = makeFloatInput(0);
  auto Output = makeFloatOutput(1);
  Input.ComponentCount = 4;
  Output.ComponentType = SignatureComponentType::UInt;
  Sig.Elements = {Input, Output};
  FemeStageElement InputElement{}, OutputElements[2]{};
  InputElement.ComponentCount = 4;
  InputElement.RowCount = 1;
  InputElement.ComponentStride = 4;
  InputElement.InvocationStride = 16;
  OutputElements[1] = InputElement;
  OutputElements[1].ElementID = 1;
  OutputElements[1].ComponentCount = 1;
  OutputElements[1].InvocationStride = 4;
  FemeStageLayout InputLayout{}, OutputLayout{};
  InputLayout.Elements = &InputElement;
  InputLayout.ElementCount = 1;
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 2;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_FALSE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (auto Format : {ResourceFormat::R32_SINT, ResourceFormat::R32_UINT})
      for (unsigned QuadCount : {1u, 3u}) {
        Image.Format = static_cast<uint32_t>(Format);
        std::vector<float> Inputs(16 * QuadCount);
        std::vector<uint32_t> Outputs(4 * QuadCount + 2, 42);
        std::vector<FemeFragmentInvocation> Invocations(QuadCount);
        std::vector<FemeFragmentResult> Results(QuadCount);
        for (auto &Invocation : Invocations) {
          Invocation.LiveMask = 0xf;
          Invocation.SideEffectMask = 0x5;
        }
        FragmentResources Resources;
        Resources.ImageHeap = ArrayRef<FemeImageDescriptor>(&Image, 1);
        Resources.InputLayout = &InputLayout;
        Resources.Inputs = Inputs.data();
        Resources.OutputLayout = &OutputLayout;
        Resources.Outputs = Outputs.data() + 1;
        Resources.Invocations = Invocations;
        Resources.Results = Results;
        auto Prepared = PreparedFragmentBatch::create(
            (*Stage)->getResourceInfo(), Resources);
        for (unsigned Axis = 0; Axis < 4; ++Axis)
          for (unsigned Repeat = 0; Repeat < 4; ++Repeat) {
            SCOPED_TRACE(testing::Message()
                         << "format=" << Image.Format << " wave=" << WaveSize
                         << " quads=" << QuadCount << " axis=" << Axis
                         << " repeat=" << Repeat);
            for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
              int Mip = int((Lane / 2 + Repeat) % 3);
              int Width = 4 >> Mip, Height = Mip == 0 ? 2 : 1;
              int X = Repeat == 2 ? Width - 2 : -1;
              int Y = Repeat == 2 ? Height : 1;
              int Layer = int((Lane / 2 + Repeat) % 2);
              if (Repeat == 1 || Repeat == 3) {
                bool Upper = Repeat == 1;
                if (Axis == 0)
                  X = Upper ? Width - 1 : -2;
                else if (Axis == 1)
                  Y = Upper ? Height + 1 : 0;
                else if (Axis == 2)
                  Layer = Upper ? 2 : -1;
                else
                  Mip = Upper ? 3 : -1;
              }
              Inputs[Lane * 4] = float(X);
              Inputs[Lane * 4 + 1] = float(Y);
              Inputs[Lane * 4 + 2] = float(Layer);
              Inputs[Lane * 4 + 3] = float(Mip);
            }
            std::fill(Outputs.begin(), Outputs.end(), 42);
            ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
            EXPECT_EQ(Outputs.front(), 42u);
            EXPECT_EQ(Outputs.back(), 42u);
            for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
              int X = int(Inputs[Lane * 4]) + 1;
              int Y = int(Inputs[Lane * 4 + 1]) - 1;
              int Layer = int(Inputs[Lane * 4 + 2]);
              int Mip = int(Inputs[Lane * 4 + 3]);
              uint32_t Expected = 0;
              if (Mip >= 0 && Mip < 3 && Layer >= 0 && Layer < 2 && X >= 0 &&
                  X < (4 >> Mip) && Y >= 0 && Y < (Mip == 0 ? 2 : 1))
                Expected = Bits[Mip] + Layer * 256;
              EXPECT_EQ(Outputs[1 + Lane], Lane & 1 ? 42u : Expected);
            }
            for (const auto &Result : Results) {
              EXPECT_EQ(Result.LiveMask, 0xfu);
              EXPECT_EQ(Result.SideEffectMask, 0x5u);
            }
          }
      }
  }
}

TEST(CompiledStageTest, FragmentMSLoadsPreserveSamplesBoundsAndHelperMasks) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %xf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %yf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %lf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %sf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 3, i32 0)
      %x = fptosi float %xf to i32
      %y = fptosi float %yf to i32
      %layer = fptosi float %lf to i32
      %sample = fptosi float %sf to i32
      %a0 = insertelement <3 x i32> poison, i32 %x, i32 0
      %a1 = insertelement <3 x i32> %a0, i32 %y, i32 1
      %coord = insertelement <3 x i32> %a1, i32 %layer, i32 2
      %t = call target("dx.MSTexture", float, 0, 0, 0, 8) @llvm.dx.resource.handlefromheap.tdx.MSTexture_f32_0_0_0_8t(i32 0)
      %v = call float @llvm.dx.resource.load.ms.f32.tdx.MSTexture_f32_0_0_0_8t.v3i32.v2i32(target("dx.MSTexture", float, 0, 0, 0, 8) %t, <3 x i32> %coord, i32 %sample, <2 x i32> <i32 1, i32 -1>)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %v, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    declare target("dx.MSTexture", float, 0, 0, 0, 8) @llvm.dx.resource.handlefromheap.tdx.MSTexture_f32_0_0_0_8t(i32)
    declare float @llvm.dx.resource.load.ms.f32.tdx.MSTexture_f32_0_0_0_8t.v3i32.v2i32(target("dx.MSTexture", float, 0, 0, 0, 8), <3 x i32>, i32, <2 x i32>)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  float Texels[2][2][3][4];
  for (unsigned Layer = 0; Layer < 2; ++Layer)
    for (unsigned Y = 0; Y < 2; ++Y)
      for (unsigned X = 0; X < 3; ++X)
        for (unsigned Sample = 0; Sample < 4; ++Sample)
          Texels[Layer][Y][X][Sample] =
              float(1 + 1000 * Layer + 100 * Y + 10 * X + Sample);
  FemeImageSubresourceLayout Layout{0, 48, 96, 4};
  FemeImageDescriptor Image{};
  Image.Data = Texels;
  Image.SizeInBytes = sizeof(Texels);
  Image.Dimension = static_cast<uint32_t>(ImageDimension::Texture2DMSArray);
  Image.Format = static_cast<uint32_t>(ResourceFormat::R32_FLOAT);
  Image.Width = 3;
  Image.Height = Image.ArrayLayers = 2;
  Image.SampleCount = 4;
  Image.Depth = Image.PlaneCount = Image.MipLevels = Image.MipLayoutCount = 1;
  Image.MipLayouts = &Layout;
  Image.Flags = FEME_IMAGE_SAMPLED;
  EntrySignature Sig;
  auto Input = makeFloatInput(0);
  auto Output = makeFloatOutput(1);
  Input.ComponentCount = 4;
  Sig.Elements = {Input, Output};
  FemeStageElement InputElement{}, OutputElements[2]{};
  InputElement.ComponentCount = 4;
  InputElement.RowCount = 1;
  InputElement.ComponentStride = 4;
  InputElement.InvocationStride = 16;
  OutputElements[1] = InputElement;
  OutputElements[1].ElementID = 1;
  OutputElements[1].ComponentCount = 1;
  OutputElements[1].InvocationStride = 4;
  FemeStageLayout InputLayout{}, OutputLayout{};
  InputLayout.Elements = &InputElement;
  InputLayout.ElementCount = 1;
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 2;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_FALSE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (unsigned QuadCount : {1u, 3u}) {
      std::vector<float> Inputs(16 * QuadCount);
      std::vector<float> Outputs(4 * QuadCount + 2, 42);
      std::vector<FemeFragmentInvocation> Invocations(QuadCount);
      std::vector<FemeFragmentResult> Results(QuadCount);
      for (auto &Invocation : Invocations) {
        Invocation.LiveMask = 0xf;
        Invocation.SideEffectMask = 0x5;
      }
      FragmentResources Resources;
      Resources.ImageHeap = ArrayRef<FemeImageDescriptor>(&Image, 1);
      Resources.InputLayout = &InputLayout;
      Resources.Inputs = Inputs.data();
      Resources.OutputLayout = &OutputLayout;
      Resources.Outputs = Outputs.data() + 1;
      Resources.Invocations = Invocations;
      Resources.Results = Results;
      auto Prepared =
          PreparedFragmentBatch::create((*Stage)->getResourceInfo(), Resources);
      for (unsigned Axis = 0; Axis < 4; ++Axis)
        for (unsigned Repeat = 0; Repeat < 4; ++Repeat) {
          SCOPED_TRACE(testing::Message()
                       << "wave=" << WaveSize << " quads=" << QuadCount
                       << " axis=" << Axis << " repeat=" << Repeat);
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
            int X = Repeat == 2 ? 1 : -1;
            int Y = Repeat == 2 ? 2 : 1;
            int Layer = int((Lane / 2 + Repeat) % 2);
            int Sample = int((Lane / 2 + Repeat) % 4);
            if (Repeat == 1 || Repeat == 3) {
              bool Upper = Repeat == 1;
              if (Axis == 0)
                X = Upper ? 2 : -2;
              else if (Axis == 1)
                Y = Upper ? 3 : 0;
              else if (Axis == 2)
                Layer = Upper ? 2 : -1;
              else
                Sample = Upper ? 4 : -1;
            }
            Inputs[Lane * 4] = float(X);
            Inputs[Lane * 4 + 1] = float(Y);
            Inputs[Lane * 4 + 2] = float(Layer);
            Inputs[Lane * 4 + 3] = float(Sample);
          }
          std::fill(Outputs.begin(), Outputs.end(), 42);
          ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
          EXPECT_FLOAT_EQ(Outputs.front(), 42.0f);
          EXPECT_FLOAT_EQ(Outputs.back(), 42.0f);
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
            int X = int(Inputs[Lane * 4]) + 1;
            int Y = int(Inputs[Lane * 4 + 1]) - 1;
            int Layer = int(Inputs[Lane * 4 + 2]);
            int Sample = int(Inputs[Lane * 4 + 3]);
            float Expected = 0;
            if (X >= 0 && X < 3 && Y >= 0 && Y < 2 && Layer >= 0 && Layer < 2 &&
                Sample >= 0 && Sample < 4)
              Expected = Texels[Layer][Y][X][Sample];
            EXPECT_FLOAT_EQ(Outputs[1 + Lane], Lane & 1 ? 42.0f : Expected);
          }
          for (const auto &Result : Results) {
            EXPECT_EQ(Result.LiveMask, 0xfu);
            EXPECT_EQ(Result.SideEffectMask, 0x5u);
          }
        }
    }
  }
}

TEST(CompiledStageTest,
     FragmentIntegerMSLoadsPreserveBitsBoundsAndHelperMasks) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %xf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %yf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %lf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %sf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 3, i32 0)
      %x = fptosi float %xf to i32
      %y = fptosi float %yf to i32
      %layer = fptosi float %lf to i32
      %sample = fptosi float %sf to i32
      %a0 = insertelement <3 x i32> poison, i32 %x, i32 0
      %a1 = insertelement <3 x i32> %a0, i32 %y, i32 1
      %coord = insertelement <3 x i32> %a1, i32 %layer, i32 2
      %t = call target("dx.MSTexture", i32, 0, 0, 0, 8) @llvm.dx.resource.handlefromheap.tdx.MSTexture_i32_0_0_0_8t(i32 0)
      %v = call i32 @llvm.dx.resource.load.ms.i32.tdx.MSTexture_i32_0_0_0_8t.v3i32.v2i32(target("dx.MSTexture", i32, 0, 0, 0, 8) %t, <3 x i32> %coord, i32 %sample, <2 x i32> <i32 1, i32 -1>)
      call void @feme.stage.output.store.i32(i32 1, i32 0, i32 0, i32 %v, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.i32(i32, i32, i32, i32, i32)
    declare target("dx.MSTexture", i32, 0, 0, 0, 8) @llvm.dx.resource.handlefromheap.tdx.MSTexture_i32_0_0_0_8t(i32)
    declare i32 @llvm.dx.resource.load.ms.i32.tdx.MSTexture_i32_0_0_0_8t.v3i32.v2i32(target("dx.MSTexture", i32, 0, 0, 0, 8), <3 x i32>, i32, <2 x i32>)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  uint32_t Texels[2][2][3][4];
  for (unsigned Layer = 0; Layer < 2; ++Layer)
    for (unsigned Y = 0; Y < 2; ++Y)
      for (unsigned X = 0; X < 3; ++X)
        for (unsigned Sample = 0; Sample < 4; ++Sample)
          Texels[Layer][Y][X][Sample] =
              0x80000001u + 1000 * Layer + 100 * Y + 10 * X + Sample;
  FemeImageSubresourceLayout Layout{0, 48, 96, 4};
  FemeImageDescriptor Image{};
  Image.Data = Texels;
  Image.SizeInBytes = sizeof(Texels);
  Image.Dimension = static_cast<uint32_t>(ImageDimension::Texture2DMSArray);
  Image.Width = 3;
  Image.Height = Image.ArrayLayers = 2;
  Image.SampleCount = 4;
  Image.Depth = Image.PlaneCount = Image.MipLevels = Image.MipLayoutCount = 1;
  Image.MipLayouts = &Layout;
  Image.Flags = FEME_IMAGE_SAMPLED;
  EntrySignature Sig;
  auto Input = makeFloatInput(0);
  auto Output = makeFloatOutput(1);
  Input.ComponentCount = 4;
  Output.ComponentType = SignatureComponentType::UInt;
  Sig.Elements = {Input, Output};
  FemeStageElement InputElement{}, OutputElements[2]{};
  InputElement.ComponentCount = 4;
  InputElement.RowCount = 1;
  InputElement.ComponentStride = 4;
  InputElement.InvocationStride = 16;
  OutputElements[1] = InputElement;
  OutputElements[1].ElementID = 1;
  OutputElements[1].ComponentCount = 1;
  OutputElements[1].InvocationStride = 4;
  FemeStageLayout InputLayout{}, OutputLayout{};
  InputLayout.Elements = &InputElement;
  InputLayout.ElementCount = 1;
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 2;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_FALSE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (auto Format : {ResourceFormat::R32_SINT, ResourceFormat::R32_UINT})
      for (unsigned QuadCount : {1u, 3u}) {
        Image.Format = static_cast<uint32_t>(Format);
        std::vector<float> Inputs(16 * QuadCount);
        std::vector<uint32_t> Outputs(4 * QuadCount + 2, 42);
        std::vector<FemeFragmentInvocation> Invocations(QuadCount);
        std::vector<FemeFragmentResult> Results(QuadCount);
        for (auto &Invocation : Invocations) {
          Invocation.LiveMask = 0xf;
          Invocation.SideEffectMask = 0x5;
        }
        FragmentResources Resources;
        Resources.ImageHeap = ArrayRef<FemeImageDescriptor>(&Image, 1);
        Resources.InputLayout = &InputLayout;
        Resources.Inputs = Inputs.data();
        Resources.OutputLayout = &OutputLayout;
        Resources.Outputs = Outputs.data() + 1;
        Resources.Invocations = Invocations;
        Resources.Results = Results;
        auto Prepared = PreparedFragmentBatch::create(
            (*Stage)->getResourceInfo(), Resources);
        for (unsigned Axis = 0; Axis < 4; ++Axis)
          for (unsigned Repeat = 0; Repeat < 4; ++Repeat) {
            SCOPED_TRACE(testing::Message()
                         << "format=" << Image.Format << " wave=" << WaveSize
                         << " quads=" << QuadCount << " axis=" << Axis
                         << " repeat=" << Repeat);
            for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
              int X = Repeat == 2 ? 1 : -1;
              int Y = Repeat == 2 ? 2 : 1;
              int Layer = int((Lane / 2 + Repeat) % 2);
              int Sample = int((Lane / 2 + Repeat) % 4);
              if (Repeat == 1 || Repeat == 3) {
                bool Upper = Repeat == 1;
                if (Axis == 0)
                  X = Upper ? 2 : -2;
                else if (Axis == 1)
                  Y = Upper ? 3 : 0;
                else if (Axis == 2)
                  Layer = Upper ? 2 : -1;
                else
                  Sample = Upper ? 4 : -1;
              }
              Inputs[Lane * 4] = float(X);
              Inputs[Lane * 4 + 1] = float(Y);
              Inputs[Lane * 4 + 2] = float(Layer);
              Inputs[Lane * 4 + 3] = float(Sample);
            }
            std::fill(Outputs.begin(), Outputs.end(), 42);
            ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
            EXPECT_EQ(Outputs.front(), 42u);
            EXPECT_EQ(Outputs.back(), 42u);
            for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
              int X = int(Inputs[Lane * 4]) + 1;
              int Y = int(Inputs[Lane * 4 + 1]) - 1;
              int Layer = int(Inputs[Lane * 4 + 2]);
              int Sample = int(Inputs[Lane * 4 + 3]);
              uint32_t Expected = 0;
              if (X >= 0 && X < 3 && Y >= 0 && Y < 2 && Layer >= 0 &&
                  Layer < 2 && Sample >= 0 && Sample < 4)
                Expected = Texels[Layer][Y][X][Sample];
              EXPECT_EQ(Outputs[1 + Lane], Lane & 1 ? 42u : Expected);
            }
            for (const auto &Result : Results) {
              EXPECT_EQ(Result.LiveMask, 0xfu);
              EXPECT_EQ(Result.SideEffectMask, 0x5u);
            }
          }
      }
  }
}

TEST(CompiledStageTest, FragmentInteger3DLoadsPreserveBitsAndHelperMasks) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %xf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %mf = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %x = fptosi float %xf to i32
      %mip = fptosi float %mf to i32
      %coord = insertelement <3 x i32> <i32 0, i32 1, i32 -1>, i32 %x, i32 0
      %t = call target("dx.Texture", i32, 0, 0, 0, 4) @llvm.dx.resource.handlefromheap.tdx.Texture_i32_0_0_0_4t(i32 0)
      %r = call i32 @llvm.dx.resource.load.level.i32.tdx.Texture_i32_0_0_0_4t.v3i32.i32.v3i32(target("dx.Texture", i32, 0, 0, 0, 4) %t, <3 x i32> %coord, i32 %mip, <3 x i32> <i32 1, i32 -1, i32 1>)
      call void @feme.stage.output.store.i32(i32 1, i32 0, i32 0, i32 %r, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.i32(i32, i32, i32, i32, i32)
    declare target("dx.Texture", i32, 0, 0, 0, 4) @llvm.dx.resource.handlefromheap.tdx.Texture_i32_0_0_0_4t(i32)
    declare i32 @llvm.dx.resource.load.level.i32.tdx.Texture_i32_0_0_0_4t.v3i32.i32.v3i32(target("dx.Texture", i32, 0, 0, 0, 4), <3 x i32>, i32, <3 x i32>)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  uint32_t Bits[] = {0x80000001u, 0xffffffffu, 0x7fffffffu};
  uint32_t Texels[73];
  std::fill_n(Texels, 64, Bits[0]);
  std::fill_n(Texels + 64, 8, Bits[1]);
  Texels[72] = Bits[2];
  FemeImageSubresourceLayout Mips[] = {
      {0, 16, 64, 0}, {256, 8, 16, 0}, {288, 4, 4, 0}};
  FemeImageDescriptor Image{};
  Image.Data = Texels;
  Image.SizeInBytes = sizeof(Texels);
  Image.Dimension = static_cast<uint32_t>(ImageDimension::Texture3D);
  Image.Width = Image.Height = Image.Depth = 4;
  Image.ArrayLayers = Image.PlaneCount = Image.SampleCount = 1;
  Image.MipLevels = Image.MipLayoutCount = 3;
  Image.MipLayouts = Mips;
  Image.Flags = FEME_IMAGE_SAMPLED;
  EntrySignature Sig;
  auto Input = makeFloatInput(0);
  Input.ComponentCount = 2;
  auto Output = makeFloatOutput(1);
  Output.ComponentType = SignatureComponentType::UInt;
  Sig.Elements = {Input, Output};
  FemeStageElement InputElement{}, OutputElements[2]{};
  InputElement.ElementID = 0;
  InputElement.ComponentCount = 2;
  InputElement.RowCount = 1;
  InputElement.ComponentStride = 4;
  InputElement.InvocationStride = 8;
  OutputElements[1] = InputElement;
  OutputElements[1].ElementID = 1;
  OutputElements[1].ComponentCount = 1;
  OutputElements[1].InvocationStride = 4;
  FemeStageLayout InputLayout{}, OutputLayout{};
  InputLayout.Elements = &InputElement;
  InputLayout.ElementCount = 1;
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 2;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_FALSE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (auto Format : {ResourceFormat::R32_SINT, ResourceFormat::R32_UINT})
      for (unsigned QuadCount : {1u, 3u}) {
        Image.Format = static_cast<uint32_t>(Format);
        std::vector<float> Inputs(8 * QuadCount);
        std::vector<uint32_t> Outputs(4 * QuadCount + 2, 42);
        std::vector<FemeFragmentInvocation> Invocations(QuadCount);
        std::vector<FemeFragmentResult> Results(QuadCount);
        for (auto &Invocation : Invocations) {
          Invocation.LiveMask = 0xf;
          Invocation.SideEffectMask = 0x5;
        }
        FragmentResources Resources;
        Resources.ImageHeap = ArrayRef<FemeImageDescriptor>(&Image, 1);
        Resources.InputLayout = &InputLayout;
        Resources.Inputs = Inputs.data();
        Resources.OutputLayout = &OutputLayout;
        Resources.Outputs = Outputs.data() + 1;
        Resources.Invocations = Invocations;
        Resources.Results = Results;
        auto Prepared = PreparedFragmentBatch::create(
            (*Stage)->getResourceInfo(), Resources);
        for (unsigned Repeat = 0; Repeat < 3; ++Repeat) {
          SCOPED_TRACE(testing::Message()
                       << "format=" << Image.Format << " wave=" << WaveSize
                       << " quads=" << QuadCount << " repeat=" << Repeat);
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
            unsigned Mip = (Lane / 2 + Repeat) % 3;
            Inputs[Lane * 2] = float(Repeat == 1 ? (4 >> Mip) - 1 : -1);
            Inputs[Lane * 2 + 1] = float(Mip);
          }
          std::fill(Outputs.begin(), Outputs.end(), 42);
          ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
          EXPECT_EQ(Outputs.front(), 42u);
          EXPECT_EQ(Outputs.back(), 42u);
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane)
            EXPECT_EQ(Outputs[1 + Lane],
                      Lane & 1      ? 42u
                      : Repeat == 1 ? 0u
                                    : Bits[unsigned(Inputs[Lane * 2 + 1])]);
          for (const auto &Result : Results) {
            EXPECT_EQ(Result.LiveMask, 0xfu);
            EXPECT_EQ(Result.SideEffectMask, 0x5u);
          }
        }
      }
  }
}

TEST(CompiledStageTest,
     Compute2DLoadsSelectMipsOffsetsLayersComponentsAndBounds) {
  constexpr char IR[] = R"(
    define void @main() #0 {
      %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_2t(i32 0)
      %a = call target("dx.Texture", <4 x float>, 0, 0, 0, 7) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_7t(i32 1)
      %out = call target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32 0)
      %tid = call i32 @llvm.dx.thread.id.in.group(i32 0)
      %gx = call i32 @llvm.dx.group.id(i32 0)
      %gy = call i32 @llvm.dx.group.id(i32 1)
      %gz = call i32 @llvm.dx.group.id(i32 2)
      %x = sub i32 %tid, 1
      %y = sub i32 %gx, 1
      %layer = sub i32 %gy, 1
      %mip = sub i32 %gz, 1
      %c0 = insertelement <2 x i32> poison, i32 %x, i32 0
      %coord = insertelement <2 x i32> %c0, i32 %y, i32 1
      %a0 = insertelement <3 x i32> poison, i32 %x, i32 0
      %a1 = insertelement <3 x i32> %a0, i32 %y, i32 1
      %ac = insertelement <3 x i32> %a1, i32 %layer, i32 2
      %r = call float @llvm.dx.resource.load.level.f32.tdx.Texture_v4f32_0_0_0_2t.v2i32.i32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2) %t, <2 x i32> %coord, i32 %mip, <2 x i32> <i32 1, i32 -1>)
      %rg = call <2 x float> @llvm.dx.resource.load.level.v2f32.tdx.Texture_v4f32_0_0_0_2t.v2i32.i32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2) %t, <2 x i32> %coord, i32 %mip, <2 x i32> <i32 -1, i32 1>)
      %rgb = call <3 x float> @llvm.dx.resource.load.level.v3f32.tdx.Texture_v4f32_0_0_0_7t.v3i32.i32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 7) %a, <3 x i32> %ac, i32 %mip, <2 x i32> <i32 1, i32 -1>)
      %rgba = call <4 x float> @llvm.dx.resource.load.level.v4f32.tdx.Texture_v4f32_0_0_0_7t.v3i32.i32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 7) %a, <3 x i32> %ac, i32 %mip, <2 x i32> <i32 -1, i32 1>)
      %g = extractelement <2 x float> %rg, i32 1
      %b = extractelement <3 x float> %rgb, i32 2
      %v = extractelement <4 x float> %rgba, i32 3
      %ri = fptoui float %r to i32
      %gi = fptoui float %g to i32
      %bi = fptoui float %b to i32
      %vi = fptoui float %v to i32
      %base0 = mul i32 %tid, 16
      %base = add i32 %base0, 4
      %go = add i32 %base, 4
      %bo = add i32 %base, 8
      %vo = add i32 %base, 12
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %base, i32 poison, i32 %ri)
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %go, i32 poison, i32 %gi)
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %bo, i32 poison, i32 %bi)
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %vo, i32 poison, i32 %vi)
      ret void
    }
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_2t(i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 7) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_7t(i32)
    declare target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32)
    declare float @llvm.dx.resource.load.level.f32.tdx.Texture_v4f32_0_0_0_2t.v2i32.i32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2), <2 x i32>, i32, <2 x i32>)
    declare <2 x float> @llvm.dx.resource.load.level.v2f32.tdx.Texture_v4f32_0_0_0_2t.v2i32.i32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 2), <2 x i32>, i32, <2 x i32>)
    declare <3 x float> @llvm.dx.resource.load.level.v3f32.tdx.Texture_v4f32_0_0_0_7t.v3i32.i32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 7), <3 x i32>, i32, <2 x i32>)
    declare <4 x float> @llvm.dx.resource.load.level.v4f32.tdx.Texture_v4f32_0_0_0_7t.v3i32.i32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 7), <3 x i32>, i32, <2 x i32>)
    declare void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
    declare i32 @llvm.dx.thread.id.in.group(i32)
    declare i32 @llvm.dx.group.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="5,1,1" }
  )";
  auto Color = [](unsigned Layer, unsigned Mip, unsigned X, unsigned Y,
                  unsigned C) {
    return 10000 * C + 1000 * Layer + 100 * Mip + 10 * Y + X + 1;
  };
  std::vector<float> PlainTexels(44), ArrayTexels(88);
  unsigned PlainOffset = 0, ArrayOffset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned Width = 4 >> Mip, Height = Mip == 0 ? 2 : 1;
    for (unsigned Layer = 0; Layer < 2; ++Layer)
      for (unsigned Y = 0; Y < Height; ++Y)
        for (unsigned X = 0; X < Width; ++X)
          for (unsigned C = 0; C < 4; ++C) {
            ArrayTexels[ArrayOffset + ((Layer * Height + Y) * Width + X) * 4 +
                        C] = float(Color(Layer, Mip, X, Y, C));
            if (Layer == 0)
              PlainTexels[PlainOffset + (Y * Width + X) * 4 + C] =
                  float(Color(0, Mip, X, Y, C));
          }
    PlainOffset += Width * Height * 4;
    ArrayOffset += Width * Height * 8;
  }
  FemeImageSubresourceLayout PlainMips[] = {
      {0, 64, 128, 0}, {128, 32, 32, 0}, {160, 16, 16, 0}};
  FemeImageSubresourceLayout ArrayMips[] = {
      {0, 64, 128, 0}, {256, 32, 32, 0}, {320, 16, 16, 0}};
  FemeImageDescriptor Images[2]{};
  Images[0].Data = PlainTexels.data();
  Images[0].SizeInBytes = PlainTexels.size() * sizeof(float);
  Images[0].Dimension = static_cast<uint32_t>(ImageDimension::Texture2D);
  Images[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Images[0].Width = 4;
  Images[0].Height = 2;
  Images[0].Depth = Images[0].ArrayLayers = Images[0].PlaneCount =
      Images[0].SampleCount = 1;
  Images[0].MipLevels = Images[0].MipLayoutCount = 3;
  Images[0].MipLayouts = PlainMips;
  Images[0].Flags = FEME_IMAGE_SAMPLED;
  Images[1] = Images[0];
  Images[1].Data = ArrayTexels.data();
  Images[1].SizeInBytes = ArrayTexels.size() * sizeof(float);
  Images[1].Dimension = static_cast<uint32_t>(ImageDimension::Texture2DArray);
  Images[1].ArrayLayers = 2;
  Images[1].MipLayouts = ArrayMips;
  for (bool Reference : {false, true})
    for (unsigned WaveSize : {4u, 8u}) {
      Context Ctx;
      SMDiagnostic Err;
      auto M = parseAssemblyString(IR, Err, Ctx.getLLVMContext());
      ASSERT_TRUE(M) << Err.getMessage().str();
      JITOptions Opts;
      Opts.WaveSize = WaveSize;
      Opts.Reference = Reference;
      auto Stage = CompiledStage::create(
          Ctx, feme::Module::fromLLVMIR(std::move(M)), Opts);
      ASSERT_THAT_EXPECTED(Stage, Succeeded());
      EXPECT_FALSE((*Stage)->getResourceInfo().UsesSamplerHeap);
      std::vector<uint32_t> Buffer(22, 42);
      FemeDescriptor Desc{};
      Desc.Data = Buffer.data();
      Desc.SizeInBytes = Buffer.size() * sizeof(uint32_t);
      Desc.Kind = static_cast<uint32_t>(ResourceKind::Raw);
      Desc.Flags = FEME_DESCRIPTOR_UAV;
      DispatchResources Resources;
      Resources.ResourceHeap = ArrayRef<FemeDescriptor>(&Desc, 1);
      Resources.ImageHeap = Images;
      auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                               Resources, {4, 4, 5});
      for (unsigned Repeat = 0; Repeat < 3; ++Repeat)
        for (unsigned GZ = 0; GZ < 5; ++GZ)
          for (unsigned GY = 0; GY < 4; ++GY)
            for (unsigned GX = 0; GX < 4; ++GX) {
              SCOPED_TRACE(testing::Message()
                           << "reference=" << Reference << " wave=" << WaveSize
                           << " group=" << GX << "," << GY << "," << GZ
                           << " repeat=" << Repeat);
              std::fill(Buffer.begin(), Buffer.end(), 42);
              ASSERT_THAT_ERROR(
                  (*Stage)->invokeGroup(Prepared, {GX, GY, GZ}, {}),
                  Succeeded());
              EXPECT_EQ(Buffer.front(), 42u);
              EXPECT_EQ(Buffer.back(), 42u);
              int Mip = int(GZ) - 1;
              for (unsigned Lane = 0; Lane < 5; ++Lane)
                for (unsigned C = 0; C < 4; ++C) {
                  int Sign = C & 1 ? -1 : 1;
                  int X = int(Lane) - 1 + Sign;
                  int Y = int(GX) - 1 - Sign;
                  int Layer = C >= 2 ? int(GY) - 1 : 0;
                  uint32_t Expected = 0;
                  if (Mip >= 0 && Mip < 3 && Layer >= 0 && Layer < 2 &&
                      X >= 0 && X < (4 >> Mip) && Y >= 0 &&
                      Y < (Mip == 0 ? 2 : 1))
                    Expected = Color(Layer, Mip, X, Y, C);
                  EXPECT_EQ(Buffer[1 + Lane * 4 + C], Expected);
                }
            }
    }
}

TEST(CompiledStageTest,
     ComputeMSLoadsPreserveSamplesLayersComponentsAndBounds) {
  constexpr char IR[] = R"(
    define void @main() #0 {
      %t = call target("dx.MSTexture", <4 x float>, 0, 4, 0, 3) @llvm.dx.resource.handlefromheap.tdx.MSTexture_v4f32_0_4_0_3t(i32 0)
      %a = call target("dx.MSTexture", <4 x float>, 0, 4, 0, 8) @llvm.dx.resource.handlefromheap.tdx.MSTexture_v4f32_0_4_0_8t(i32 1)
      %out = call target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32 0)
      %tid = call i32 @llvm.dx.thread.id.in.group(i32 0)
      %gx = call i32 @llvm.dx.group.id(i32 0)
      %gy = call i32 @llvm.dx.group.id(i32 1)
      %gz = call i32 @llvm.dx.group.id(i32 2)
      %x = sub i32 %tid, 1
      %y = sub i32 %gx, 1
      %layer = sub i32 %gy, 1
      %sample = sub i32 %gz, 1
      %c0 = insertelement <2 x i32> poison, i32 %x, i32 0
      %coord = insertelement <2 x i32> %c0, i32 %y, i32 1
      %a0 = insertelement <3 x i32> poison, i32 %x, i32 0
      %a1 = insertelement <3 x i32> %a0, i32 %y, i32 1
      %ac = insertelement <3 x i32> %a1, i32 %layer, i32 2
      %r = call float @llvm.dx.resource.load.ms.f32.tdx.MSTexture_v4f32_0_4_0_3t.v2i32.v2i32(target("dx.MSTexture", <4 x float>, 0, 4, 0, 3) %t, <2 x i32> %coord, i32 %sample, <2 x i32> <i32 1, i32 -1>)
      %rg = call <2 x float> @llvm.dx.resource.load.ms.v2f32.tdx.MSTexture_v4f32_0_4_0_3t.v2i32.v2i32(target("dx.MSTexture", <4 x float>, 0, 4, 0, 3) %t, <2 x i32> %coord, i32 %sample, <2 x i32> <i32 -1, i32 1>)
      %rgb = call <3 x float> @llvm.dx.resource.load.ms.v3f32.tdx.MSTexture_v4f32_0_4_0_8t.v3i32.v2i32(target("dx.MSTexture", <4 x float>, 0, 4, 0, 8) %a, <3 x i32> %ac, i32 %sample, <2 x i32> <i32 1, i32 -1>)
      %rgba = call <4 x float> @llvm.dx.resource.load.ms.v4f32.tdx.MSTexture_v4f32_0_4_0_8t.v3i32.v2i32(target("dx.MSTexture", <4 x float>, 0, 4, 0, 8) %a, <3 x i32> %ac, i32 %sample, <2 x i32> <i32 -1, i32 1>)
      %g = extractelement <2 x float> %rg, i32 1
      %b = extractelement <3 x float> %rgb, i32 2
      %v = extractelement <4 x float> %rgba, i32 3
      %base0 = mul i32 %tid, 16
      %base = add i32 %base0, 4
      %go = add i32 %base, 4
      %bo = add i32 %base, 8
      %vo = add i32 %base, 12
      call void @llvm.dx.resource.store.rawbuffer.f32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %base, i32 poison, float %r)
      call void @llvm.dx.resource.store.rawbuffer.f32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %go, i32 poison, float %g)
      call void @llvm.dx.resource.store.rawbuffer.f32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %bo, i32 poison, float %b)
      call void @llvm.dx.resource.store.rawbuffer.f32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %vo, i32 poison, float %v)
      ret void
    }
    declare target("dx.MSTexture", <4 x float>, 0, 4, 0, 3) @llvm.dx.resource.handlefromheap.tdx.MSTexture_v4f32_0_4_0_3t(i32)
    declare target("dx.MSTexture", <4 x float>, 0, 4, 0, 8) @llvm.dx.resource.handlefromheap.tdx.MSTexture_v4f32_0_4_0_8t(i32)
    declare target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32)
    declare float @llvm.dx.resource.load.ms.f32.tdx.MSTexture_v4f32_0_4_0_3t.v2i32.v2i32(target("dx.MSTexture", <4 x float>, 0, 4, 0, 3), <2 x i32>, i32, <2 x i32>)
    declare <2 x float> @llvm.dx.resource.load.ms.v2f32.tdx.MSTexture_v4f32_0_4_0_3t.v2i32.v2i32(target("dx.MSTexture", <4 x float>, 0, 4, 0, 3), <2 x i32>, i32, <2 x i32>)
    declare <3 x float> @llvm.dx.resource.load.ms.v3f32.tdx.MSTexture_v4f32_0_4_0_8t.v3i32.v2i32(target("dx.MSTexture", <4 x float>, 0, 4, 0, 8), <3 x i32>, i32, <2 x i32>)
    declare <4 x float> @llvm.dx.resource.load.ms.v4f32.tdx.MSTexture_v4f32_0_4_0_8t.v3i32.v2i32(target("dx.MSTexture", <4 x float>, 0, 4, 0, 8), <3 x i32>, i32, <2 x i32>)
    declare void @llvm.dx.resource.store.rawbuffer.f32(target("dx.RawBuffer", i8, 1, 0), i32, i32, float)
    declare i32 @llvm.dx.thread.id.in.group(i32)
    declare i32 @llvm.dx.group.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="5,1,1" }
  )";
  float Texels[2][2][4][4][4];
  for (unsigned Layer = 0; Layer < 2; ++Layer)
    for (unsigned Y = 0; Y < 2; ++Y)
      for (unsigned X = 0; X < 4; ++X)
        for (unsigned Sample = 0; Sample < 4; ++Sample)
          for (unsigned C = 0; C < 4; ++C)
            Texels[Layer][Y][X][Sample][C] =
                float(1 + 1000 * Layer + 100 * Y + 20 * X + 4 * Sample + C);
  FemeImageSubresourceLayout Layout{0, 256, 512, 16};
  FemeImageDescriptor Images[2]{};
  Images[0].Data = Texels;
  Images[0].SizeInBytes = sizeof(Texels[0]);
  Images[0].Dimension = static_cast<uint32_t>(ImageDimension::Texture2DMS);
  Images[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Images[0].Width = Images[0].SampleCount = 4;
  Images[0].Height = 2;
  Images[0].Depth = Images[0].ArrayLayers = Images[0].PlaneCount =
      Images[0].MipLevels = Images[0].MipLayoutCount = 1;
  Images[0].MipLayouts = &Layout;
  Images[0].Flags = FEME_IMAGE_SAMPLED;
  Images[1] = Images[0];
  Images[1].SizeInBytes = sizeof(Texels);
  Images[1].Dimension = static_cast<uint32_t>(ImageDimension::Texture2DMSArray);
  Images[1].ArrayLayers = 2;
  for (bool Reference : {false, true})
    for (unsigned WaveSize : {4u, 8u}) {
      Context Ctx;
      SMDiagnostic Err;
      auto M = parseAssemblyString(IR, Err, Ctx.getLLVMContext());
      ASSERT_TRUE(M) << Err.getMessage().str();
      JITOptions Opts;
      Opts.WaveSize = WaveSize;
      Opts.Reference = Reference;
      auto Stage = CompiledStage::create(
          Ctx, feme::Module::fromLLVMIR(std::move(M)), Opts);
      ASSERT_THAT_EXPECTED(Stage, Succeeded());
      EXPECT_FALSE((*Stage)->getResourceInfo().UsesSamplerHeap);
      std::vector<float> Buffer(22, 42);
      FemeDescriptor Desc{};
      Desc.Data = Buffer.data();
      Desc.SizeInBytes = Buffer.size() * sizeof(float);
      Desc.Kind = static_cast<uint32_t>(ResourceKind::Raw);
      Desc.Flags = FEME_DESCRIPTOR_UAV;
      DispatchResources Resources;
      Resources.ResourceHeap = ArrayRef<FemeDescriptor>(&Desc, 1);
      Resources.ImageHeap = Images;
      auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                               Resources, {4, 4, 6});
      for (unsigned Repeat = 0; Repeat < 3; ++Repeat)
        for (unsigned GZ = 0; GZ < 6; ++GZ)
          for (unsigned GY = 0; GY < 4; ++GY)
            for (unsigned GX = 0; GX < 4; ++GX) {
              SCOPED_TRACE(testing::Message()
                           << "reference=" << Reference << " wave=" << WaveSize
                           << " group=" << GX << "," << GY << "," << GZ
                           << " repeat=" << Repeat);
              std::fill(Buffer.begin(), Buffer.end(), 42);
              ASSERT_THAT_ERROR(
                  (*Stage)->invokeGroup(Prepared, {GX, GY, GZ}, {}),
                  Succeeded());
              EXPECT_FLOAT_EQ(Buffer.front(), 42.0f);
              EXPECT_FLOAT_EQ(Buffer.back(), 42.0f);
              int Sample = int(GZ) - 1, Layer = int(GY) - 1;
              for (unsigned Lane = 0; Lane < 5; ++Lane)
                for (unsigned C = 0; C < 4; ++C) {
                  int X = int(Lane) - 1 + (C & 1 ? -1 : 1);
                  int Y = int(GX) - 1 + (C & 1 ? 1 : -1);
                  int L = C < 2 ? 0 : Layer;
                  float Expected = 0;
                  if (Sample >= 0 && Sample < 4 && X >= 0 && X < 4 && Y >= 0 &&
                      Y < 2 && L >= 0 && L < 2)
                    Expected = Texels[L][Y][X][Sample][C];
                  EXPECT_FLOAT_EQ(Buffer[1 + Lane * 4 + C], Expected);
                }
            }
    }
}

TEST(CompiledStageTest,
     ComputeIntegerMSLoadsPreserveBitsSamplesLayersComponentsAndBounds) {
  constexpr char IR[] = R"(
    define void @main() #0 {
      %t = call target("dx.MSTexture", <4 x i32>, 0, 4, 0, 3) @llvm.dx.resource.handlefromheap.tdx.MSTexture_v4i32_0_4_0_3t(i32 0)
      %a = call target("dx.MSTexture", <4 x i32>, 0, 4, 0, 8) @llvm.dx.resource.handlefromheap.tdx.MSTexture_v4i32_0_4_0_8t(i32 1)
      %out = call target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32 0)
      %tid = call i32 @llvm.dx.thread.id.in.group(i32 0)
      %gx = call i32 @llvm.dx.group.id(i32 0)
      %gy = call i32 @llvm.dx.group.id(i32 1)
      %gz = call i32 @llvm.dx.group.id(i32 2)
      %x = sub i32 %tid, 1
      %y = sub i32 %gx, 1
      %layer = sub i32 %gy, 1
      %sample = sub i32 %gz, 1
      %c0 = insertelement <2 x i32> poison, i32 %x, i32 0
      %coord = insertelement <2 x i32> %c0, i32 %y, i32 1
      %a0 = insertelement <3 x i32> poison, i32 %x, i32 0
      %a1 = insertelement <3 x i32> %a0, i32 %y, i32 1
      %ac = insertelement <3 x i32> %a1, i32 %layer, i32 2
      %r = call i32 @llvm.dx.resource.load.ms.i32.tdx.MSTexture_v4i32_0_4_0_3t.v2i32.v2i32(target("dx.MSTexture", <4 x i32>, 0, 4, 0, 3) %t, <2 x i32> %coord, i32 %sample, <2 x i32> <i32 1, i32 -1>)
      %rg = call <2 x i32> @llvm.dx.resource.load.ms.v2i32.tdx.MSTexture_v4i32_0_4_0_3t.v2i32.v2i32(target("dx.MSTexture", <4 x i32>, 0, 4, 0, 3) %t, <2 x i32> %coord, i32 %sample, <2 x i32> <i32 -1, i32 1>)
      %rgb = call <3 x i32> @llvm.dx.resource.load.ms.v3i32.tdx.MSTexture_v4i32_0_4_0_8t.v3i32.v2i32(target("dx.MSTexture", <4 x i32>, 0, 4, 0, 8) %a, <3 x i32> %ac, i32 %sample, <2 x i32> <i32 1, i32 -1>)
      %rgba = call <4 x i32> @llvm.dx.resource.load.ms.v4i32.tdx.MSTexture_v4i32_0_4_0_8t.v3i32.v2i32(target("dx.MSTexture", <4 x i32>, 0, 4, 0, 8) %a, <3 x i32> %ac, i32 %sample, <2 x i32> <i32 -1, i32 1>)
      %g = extractelement <2 x i32> %rg, i32 1
      %b = extractelement <3 x i32> %rgb, i32 2
      %v = extractelement <4 x i32> %rgba, i32 3
      %base0 = mul i32 %tid, 16
      %base = add i32 %base0, 4
      %go = add i32 %base, 4
      %bo = add i32 %base, 8
      %vo = add i32 %base, 12
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %base, i32 poison, i32 %r)
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %go, i32 poison, i32 %g)
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %bo, i32 poison, i32 %b)
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %vo, i32 poison, i32 %v)
      ret void
    }
    declare target("dx.MSTexture", <4 x i32>, 0, 4, 0, 3) @llvm.dx.resource.handlefromheap.tdx.MSTexture_v4i32_0_4_0_3t(i32)
    declare target("dx.MSTexture", <4 x i32>, 0, 4, 0, 8) @llvm.dx.resource.handlefromheap.tdx.MSTexture_v4i32_0_4_0_8t(i32)
    declare target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32)
    declare i32 @llvm.dx.resource.load.ms.i32.tdx.MSTexture_v4i32_0_4_0_3t.v2i32.v2i32(target("dx.MSTexture", <4 x i32>, 0, 4, 0, 3), <2 x i32>, i32, <2 x i32>)
    declare <2 x i32> @llvm.dx.resource.load.ms.v2i32.tdx.MSTexture_v4i32_0_4_0_3t.v2i32.v2i32(target("dx.MSTexture", <4 x i32>, 0, 4, 0, 3), <2 x i32>, i32, <2 x i32>)
    declare <3 x i32> @llvm.dx.resource.load.ms.v3i32.tdx.MSTexture_v4i32_0_4_0_8t.v3i32.v2i32(target("dx.MSTexture", <4 x i32>, 0, 4, 0, 8), <3 x i32>, i32, <2 x i32>)
    declare <4 x i32> @llvm.dx.resource.load.ms.v4i32.tdx.MSTexture_v4i32_0_4_0_8t.v3i32.v2i32(target("dx.MSTexture", <4 x i32>, 0, 4, 0, 8), <3 x i32>, i32, <2 x i32>)
    declare void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
    declare i32 @llvm.dx.thread.id.in.group(i32)
    declare i32 @llvm.dx.group.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="5,1,1" }
  )";
  auto Color = [](unsigned Layer, unsigned X, unsigned Y, unsigned Sample,
                  unsigned C) {
    constexpr uint32_t Bits[] = {0x80000001u, 0xf0000001u, 0x01000001u,
                                 0x01000002u};
    return Bits[C] + 1000 * Layer + 100 * Y + 20 * X + 4 * Sample;
  };
  uint32_t Texels[2][2][4][4][4];
  for (unsigned Layer = 0; Layer < 2; ++Layer)
    for (unsigned Y = 0; Y < 2; ++Y)
      for (unsigned X = 0; X < 4; ++X)
        for (unsigned Sample = 0; Sample < 4; ++Sample)
          for (unsigned C = 0; C < 4; ++C)
            Texels[Layer][Y][X][Sample][C] = Color(Layer, X, Y, Sample, C);
  FemeImageSubresourceLayout Layout{0, 256, 512, 16};
  FemeImageDescriptor Images[2]{};
  Images[0].Data = Texels;
  Images[0].SizeInBytes = sizeof(Texels[0]);
  Images[0].Dimension = static_cast<uint32_t>(ImageDimension::Texture2DMS);
  Images[0].Width = Images[0].SampleCount = 4;
  Images[0].Height = 2;
  Images[0].Depth = Images[0].ArrayLayers = Images[0].PlaneCount =
      Images[0].MipLevels = Images[0].MipLayoutCount = 1;
  Images[0].MipLayouts = &Layout;
  Images[0].Flags = FEME_IMAGE_SAMPLED;
  Images[1] = Images[0];
  Images[1].SizeInBytes = sizeof(Texels);
  Images[1].Dimension = static_cast<uint32_t>(ImageDimension::Texture2DMSArray);
  Images[1].ArrayLayers = 2;
  for (bool Reference : {false, true})
    for (unsigned WaveSize : {4u, 8u}) {
      Context Ctx;
      SMDiagnostic Err;
      auto M = parseAssemblyString(IR, Err, Ctx.getLLVMContext());
      ASSERT_TRUE(M) << Err.getMessage().str();
      JITOptions Opts;
      Opts.WaveSize = WaveSize;
      Opts.Reference = Reference;
      auto Stage = CompiledStage::create(
          Ctx, feme::Module::fromLLVMIR(std::move(M)), Opts);
      ASSERT_THAT_EXPECTED(Stage, Succeeded());
      EXPECT_FALSE((*Stage)->getResourceInfo().UsesSamplerHeap);
      std::vector<uint32_t> Buffer(22, 42);
      FemeDescriptor Desc{};
      Desc.Data = Buffer.data();
      Desc.SizeInBytes = Buffer.size() * sizeof(uint32_t);
      Desc.Kind = static_cast<uint32_t>(ResourceKind::Raw);
      Desc.Flags = FEME_DESCRIPTOR_UAV;
      DispatchResources Resources;
      Resources.ResourceHeap = ArrayRef<FemeDescriptor>(&Desc, 1);
      Resources.ImageHeap = Images;
      for (auto Format : {ResourceFormat::R32G32B32A32_SINT,
                          ResourceFormat::R32G32B32A32_UINT}) {
        Images[0].Format = Images[1].Format = static_cast<uint32_t>(Format);
        auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                                 Resources, {4, 4, 6});
        for (unsigned Repeat = 0; Repeat < 3; ++Repeat)
          for (unsigned GZ = 0; GZ < 6; ++GZ)
            for (unsigned GY = 0; GY < 4; ++GY)
              for (unsigned GX = 0; GX < 4; ++GX) {
                SCOPED_TRACE(testing::Message()
                             << "reference=" << Reference << " wave="
                             << WaveSize << " format=" << Images[0].Format
                             << " group=" << GX << "," << GY << "," << GZ
                             << " repeat=" << Repeat);
                std::fill(Buffer.begin(), Buffer.end(), 42);
                ASSERT_THAT_ERROR(
                    (*Stage)->invokeGroup(Prepared, {GX, GY, GZ}, {}),
                    Succeeded());
                EXPECT_EQ(Buffer.front(), 42u);
                EXPECT_EQ(Buffer.back(), 42u);
                int Sample = int(GZ) - 1, Layer = int(GY) - 1;
                for (unsigned Lane = 0; Lane < 5; ++Lane)
                  for (unsigned C = 0; C < 4; ++C) {
                    int X = int(Lane) - 1 + (C & 1 ? -1 : 1);
                    int Y = int(GX) - 1 + (C & 1 ? 1 : -1);
                    int L = C < 2 ? 0 : Layer;
                    uint32_t Expected = 0;
                    if (Sample >= 0 && Sample < 4 && X >= 0 && X < 4 &&
                        Y >= 0 && Y < 2 && L >= 0 && L < 2)
                      Expected = Color(L, X, Y, Sample, C);
                    EXPECT_EQ(Buffer[1 + Lane * 4 + C], Expected);
                  }
              }
      }
    }
}

TEST(CompiledStageTest, ComputeInteger2DLoadsPreserveBitsMipsLayersAndBounds) {
  constexpr char IR[] = R"(
    define void @main() #0 {
      %t = call target("dx.Texture", <4 x i32>, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_v4i32_0_0_0_2t(i32 0)
      %a = call target("dx.Texture", <4 x i32>, 0, 0, 0, 7) @llvm.dx.resource.handlefromheap.tdx.Texture_v4i32_0_0_0_7t(i32 1)
      %out = call target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32 0)
      %tid = call i32 @llvm.dx.thread.id.in.group(i32 0)
      %gx = call i32 @llvm.dx.group.id(i32 0)
      %gy = call i32 @llvm.dx.group.id(i32 1)
      %gz = call i32 @llvm.dx.group.id(i32 2)
      %x = sub i32 %tid, 1
      %y = sub i32 %gx, 1
      %layer = sub i32 %gy, 1
      %mip = sub i32 %gz, 1
      %c0 = insertelement <2 x i32> poison, i32 %x, i32 0
      %coord = insertelement <2 x i32> %c0, i32 %y, i32 1
      %a0 = insertelement <3 x i32> poison, i32 %x, i32 0
      %a1 = insertelement <3 x i32> %a0, i32 %y, i32 1
      %ac = insertelement <3 x i32> %a1, i32 %layer, i32 2
      %r = call i32 @llvm.dx.resource.load.level.i32.tdx.Texture_v4i32_0_0_0_2t.v2i32.i32.v2i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 2) %t, <2 x i32> %coord, i32 %mip, <2 x i32> <i32 1, i32 -1>)
      %rg = call <2 x i32> @llvm.dx.resource.load.level.v2i32.tdx.Texture_v4i32_0_0_0_2t.v2i32.i32.v2i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 2) %t, <2 x i32> %coord, i32 %mip, <2 x i32> <i32 -1, i32 1>)
      %rgb = call <3 x i32> @llvm.dx.resource.load.level.v3i32.tdx.Texture_v4i32_0_0_0_7t.v3i32.i32.v2i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 7) %a, <3 x i32> %ac, i32 %mip, <2 x i32> <i32 1, i32 -1>)
      %rgba = call <4 x i32> @llvm.dx.resource.load.level.v4i32.tdx.Texture_v4i32_0_0_0_7t.v3i32.i32.v2i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 7) %a, <3 x i32> %ac, i32 %mip, <2 x i32> <i32 -1, i32 1>)
      %g = extractelement <2 x i32> %rg, i32 1
      %b = extractelement <3 x i32> %rgb, i32 2
      %v = extractelement <4 x i32> %rgba, i32 3
      %base0 = mul i32 %tid, 16
      %base = add i32 %base0, 4
      %go = add i32 %base, 4
      %bo = add i32 %base, 8
      %vo = add i32 %base, 12
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %base, i32 poison, i32 %r)
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %go, i32 poison, i32 %g)
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %bo, i32 poison, i32 %b)
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %vo, i32 poison, i32 %v)
      ret void
    }
    declare target("dx.Texture", <4 x i32>, 0, 0, 0, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_v4i32_0_0_0_2t(i32)
    declare target("dx.Texture", <4 x i32>, 0, 0, 0, 7) @llvm.dx.resource.handlefromheap.tdx.Texture_v4i32_0_0_0_7t(i32)
    declare target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32)
    declare i32 @llvm.dx.resource.load.level.i32.tdx.Texture_v4i32_0_0_0_2t.v2i32.i32.v2i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 2), <2 x i32>, i32, <2 x i32>)
    declare <2 x i32> @llvm.dx.resource.load.level.v2i32.tdx.Texture_v4i32_0_0_0_2t.v2i32.i32.v2i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 2), <2 x i32>, i32, <2 x i32>)
    declare <3 x i32> @llvm.dx.resource.load.level.v3i32.tdx.Texture_v4i32_0_0_0_7t.v3i32.i32.v2i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 7), <3 x i32>, i32, <2 x i32>)
    declare <4 x i32> @llvm.dx.resource.load.level.v4i32.tdx.Texture_v4i32_0_0_0_7t.v3i32.i32.v2i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 7), <3 x i32>, i32, <2 x i32>)
    declare void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
    declare i32 @llvm.dx.thread.id.in.group(i32)
    declare i32 @llvm.dx.group.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="5,1,1" }
  )";
  auto Color = [](unsigned Layer, unsigned Mip, unsigned X, unsigned Y,
                  unsigned C) {
    constexpr uint32_t Bits[] = {0x80000001u, 0xf0000001u, 0x01000001u,
                                 0x01000002u};
    return Bits[C] + 1000 * Layer + 100 * Mip + 10 * Y + X * 4;
  };
  std::vector<uint32_t> PlainTexels(44), ArrayTexels(88);
  unsigned PlainOffset = 0, ArrayOffset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned Width = 4 >> Mip, Height = Mip == 0 ? 2 : 1;
    for (unsigned Layer = 0; Layer < 2; ++Layer)
      for (unsigned Y = 0; Y < Height; ++Y)
        for (unsigned X = 0; X < Width; ++X)
          for (unsigned C = 0; C < 4; ++C) {
            ArrayTexels[ArrayOffset + ((Layer * Height + Y) * Width + X) * 4 +
                        C] = Color(Layer, Mip, X, Y, C);
            if (Layer == 0)
              PlainTexels[PlainOffset + (Y * Width + X) * 4 + C] =
                  Color(0, Mip, X, Y, C);
          }
    PlainOffset += Width * Height * 4;
    ArrayOffset += Width * Height * 8;
  }
  FemeImageSubresourceLayout PlainMips[] = {
      {0, 64, 128, 0}, {128, 32, 32, 0}, {160, 16, 16, 0}};
  FemeImageSubresourceLayout ArrayMips[] = {
      {0, 64, 128, 0}, {256, 32, 32, 0}, {320, 16, 16, 0}};
  FemeImageDescriptor Images[2]{};
  Images[0].Data = PlainTexels.data();
  Images[0].SizeInBytes = PlainTexels.size() * sizeof(uint32_t);
  Images[0].Dimension = static_cast<uint32_t>(ImageDimension::Texture2D);
  Images[0].Width = 4;
  Images[0].Height = 2;
  Images[0].Depth = Images[0].ArrayLayers = Images[0].PlaneCount =
      Images[0].SampleCount = 1;
  Images[0].MipLevels = Images[0].MipLayoutCount = 3;
  Images[0].MipLayouts = PlainMips;
  Images[0].Flags = FEME_IMAGE_SAMPLED;
  Images[1] = Images[0];
  Images[1].Data = ArrayTexels.data();
  Images[1].SizeInBytes = ArrayTexels.size() * sizeof(uint32_t);
  Images[1].Dimension = static_cast<uint32_t>(ImageDimension::Texture2DArray);
  Images[1].ArrayLayers = 2;
  Images[1].MipLayouts = ArrayMips;
  for (bool Reference : {false, true})
    for (unsigned WaveSize : {4u, 8u}) {
      Context Ctx;
      SMDiagnostic Err;
      auto M = parseAssemblyString(IR, Err, Ctx.getLLVMContext());
      ASSERT_TRUE(M) << Err.getMessage().str();
      JITOptions Opts;
      Opts.WaveSize = WaveSize;
      Opts.Reference = Reference;
      auto Stage = CompiledStage::create(
          Ctx, feme::Module::fromLLVMIR(std::move(M)), Opts);
      ASSERT_THAT_EXPECTED(Stage, Succeeded());
      EXPECT_FALSE((*Stage)->getResourceInfo().UsesSamplerHeap);
      std::vector<uint32_t> Buffer(22, 42);
      FemeDescriptor Desc{};
      Desc.Data = Buffer.data();
      Desc.SizeInBytes = Buffer.size() * sizeof(uint32_t);
      Desc.Kind = static_cast<uint32_t>(ResourceKind::Raw);
      Desc.Flags = FEME_DESCRIPTOR_UAV;
      DispatchResources Resources;
      Resources.ResourceHeap = ArrayRef<FemeDescriptor>(&Desc, 1);
      Resources.ImageHeap = Images;
      for (auto Format : {ResourceFormat::R32G32B32A32_SINT,
                          ResourceFormat::R32G32B32A32_UINT}) {
        Images[0].Format = Images[1].Format = static_cast<uint32_t>(Format);
        auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                                 Resources, {4, 4, 5});
        for (unsigned Repeat = 0; Repeat < 3; ++Repeat)
          for (unsigned GZ = 0; GZ < 5; ++GZ)
            for (unsigned GY = 0; GY < 4; ++GY)
              for (unsigned GX = 0; GX < 4; ++GX) {
                SCOPED_TRACE(testing::Message()
                             << "reference=" << Reference << " wave="
                             << WaveSize << " format=" << Images[0].Format
                             << " group=" << GX << "," << GY << "," << GZ
                             << " repeat=" << Repeat);
                std::fill(Buffer.begin(), Buffer.end(), 42);
                ASSERT_THAT_ERROR(
                    (*Stage)->invokeGroup(Prepared, {GX, GY, GZ}, {}),
                    Succeeded());
                EXPECT_EQ(Buffer.front(), 42u);
                EXPECT_EQ(Buffer.back(), 42u);
                int Mip = int(GZ) - 1;
                for (unsigned Lane = 0; Lane < 5; ++Lane)
                  for (unsigned C = 0; C < 4; ++C) {
                    int Sign = C & 1 ? -1 : 1;
                    int X = int(Lane) - 1 + Sign;
                    int Y = int(GX) - 1 - Sign;
                    int Layer = C >= 2 ? int(GY) - 1 : 0;
                    uint32_t Expected = 0;
                    if (Mip >= 0 && Mip < 3 && Layer >= 0 && Layer < 2 &&
                        X >= 0 && X < (4 >> Mip) && Y >= 0 &&
                        Y < (Mip == 0 ? 2 : 1))
                      Expected = Color(Layer, Mip, X, Y, C);
                    EXPECT_EQ(Buffer[1 + Lane * 4 + C], Expected);
                  }
              }
      }
    }
}

TEST(CompiledStageTest, ComputeInteger1DLoadsPreserveBitsLayersMipsAndBounds) {
  constexpr char IR[] = R"(
    define void @main() #0 {
      %t = call target("dx.Texture", <4 x i32>, 0, 0, 0, 1) @llvm.dx.resource.handlefromheap.tdx.Texture_v4i32_0_0_0_1t(i32 0)
      %a = call target("dx.Texture", <4 x i32>, 0, 0, 0, 6) @llvm.dx.resource.handlefromheap.tdx.Texture_v4i32_0_0_0_6t(i32 1)
      %out = call target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32 0)
      %tid = call i32 @llvm.dx.thread.id.in.group(i32 0)
      %gy = call i32 @llvm.dx.group.id(i32 1)
      %gz = call i32 @llvm.dx.group.id(i32 2)
      %x = sub i32 %tid, 1
      %layer = sub i32 %gy, 1
      %mip = sub i32 %gz, 1
      %c0 = insertelement <2 x i32> poison, i32 %x, i32 0
      %coord = insertelement <2 x i32> %c0, i32 %layer, i32 1
      %r = call i32 @llvm.dx.resource.load.level.i32.tdx.Texture_v4i32_0_0_0_1t.i32.i32.i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 1) %t, i32 %x, i32 %mip, i32 1)
      %rg = call <2 x i32> @llvm.dx.resource.load.level.v2i32.tdx.Texture_v4i32_0_0_0_1t.i32.i32.i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 1) %t, i32 %x, i32 %mip, i32 -1)
      %rgb = call <3 x i32> @llvm.dx.resource.load.level.v3i32.tdx.Texture_v4i32_0_0_0_6t.v2i32.i32.i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 6) %a, <2 x i32> %coord, i32 %mip, i32 1)
      %rgba = call <4 x i32> @llvm.dx.resource.load.level.v4i32.tdx.Texture_v4i32_0_0_0_6t.v2i32.i32.i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 6) %a, <2 x i32> %coord, i32 %mip, i32 -1)
      %g = extractelement <2 x i32> %rg, i32 1
      %b = extractelement <3 x i32> %rgb, i32 2
      %v = extractelement <4 x i32> %rgba, i32 3
      %base0 = mul i32 %tid, 16
      %base = add i32 %base0, 4
      %go = add i32 %base, 4
      %bo = add i32 %base, 8
      %vo = add i32 %base, 12
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %base, i32 poison, i32 %r)
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %go, i32 poison, i32 %g)
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %bo, i32 poison, i32 %b)
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %vo, i32 poison, i32 %v)
      ret void
    }
    declare target("dx.Texture", <4 x i32>, 0, 0, 0, 1) @llvm.dx.resource.handlefromheap.tdx.Texture_v4i32_0_0_0_1t(i32)
    declare target("dx.Texture", <4 x i32>, 0, 0, 0, 6) @llvm.dx.resource.handlefromheap.tdx.Texture_v4i32_0_0_0_6t(i32)
    declare target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32)
    declare i32 @llvm.dx.resource.load.level.i32.tdx.Texture_v4i32_0_0_0_1t.i32.i32.i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 1), i32, i32, i32)
    declare <2 x i32> @llvm.dx.resource.load.level.v2i32.tdx.Texture_v4i32_0_0_0_1t.i32.i32.i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 1), i32, i32, i32)
    declare <3 x i32> @llvm.dx.resource.load.level.v3i32.tdx.Texture_v4i32_0_0_0_6t.v2i32.i32.i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 6), <2 x i32>, i32, i32)
    declare <4 x i32> @llvm.dx.resource.load.level.v4i32.tdx.Texture_v4i32_0_0_0_6t.v2i32.i32.i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 6), <2 x i32>, i32, i32)
    declare void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
    declare i32 @llvm.dx.thread.id.in.group(i32)
    declare i32 @llvm.dx.group.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="5,1,1" }
  )";
  auto Color = [](unsigned Layer, unsigned Mip, unsigned X, unsigned C) {
    constexpr uint32_t Bits[] = {0x80000001u, 0xf0000001u, 0x01000001u,
                                 0x01000002u};
    return Bits[C] + 1000 * Layer + 100 * Mip + X * 4;
  };
  std::vector<uint32_t> PlainTexels(28), ArrayTexels(56);
  unsigned PlainOffset = 0, ArrayOffset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned Size = 4 >> Mip;
    for (unsigned Layer = 0; Layer < 2; ++Layer)
      for (unsigned X = 0; X < Size; ++X)
        for (unsigned C = 0; C < 4; ++C) {
          ArrayTexels[ArrayOffset + (Layer * Size + X) * 4 + C] =
              Color(Layer, Mip, X, C);
          if (Layer == 0)
            PlainTexels[PlainOffset + X * 4 + C] = Color(0, Mip, X, C);
        }
    PlainOffset += Size * 4;
    ArrayOffset += Size * 8;
  }
  FemeImageSubresourceLayout PlainMips[] = {
      {0, 64, 64, 0}, {64, 32, 32, 0}, {96, 16, 16, 0}};
  FemeImageSubresourceLayout ArrayMips[] = {
      {0, 64, 64, 0}, {128, 32, 32, 0}, {192, 16, 16, 0}};
  FemeImageDescriptor Images[2]{};
  Images[0].Data = PlainTexels.data();
  Images[0].SizeInBytes = PlainTexels.size() * sizeof(uint32_t);
  Images[0].Dimension = static_cast<uint32_t>(ImageDimension::Texture1D);
  Images[0].Width = 4;
  Images[0].Height = Images[0].Depth = Images[0].ArrayLayers =
      Images[0].PlaneCount = Images[0].SampleCount = 1;
  Images[0].MipLevels = Images[0].MipLayoutCount = 3;
  Images[0].MipLayouts = PlainMips;
  Images[0].Flags = FEME_IMAGE_SAMPLED;
  Images[1] = Images[0];
  Images[1].Data = ArrayTexels.data();
  Images[1].SizeInBytes = ArrayTexels.size() * sizeof(uint32_t);
  Images[1].Dimension = static_cast<uint32_t>(ImageDimension::Texture1DArray);
  Images[1].ArrayLayers = 2;
  Images[1].MipLayouts = ArrayMips;
  for (bool Reference : {false, true})
    for (unsigned WaveSize : {4u, 8u}) {
      Context Ctx;
      SMDiagnostic Err;
      auto M = parseAssemblyString(IR, Err, Ctx.getLLVMContext());
      ASSERT_TRUE(M) << Err.getMessage().str();
      JITOptions Opts;
      Opts.WaveSize = WaveSize;
      Opts.Reference = Reference;
      auto Stage = CompiledStage::create(
          Ctx, feme::Module::fromLLVMIR(std::move(M)), Opts);
      ASSERT_THAT_EXPECTED(Stage, Succeeded());
      EXPECT_FALSE((*Stage)->getResourceInfo().UsesSamplerHeap);
      std::vector<uint32_t> Buffer(22, 42);
      FemeDescriptor Desc{};
      Desc.Data = Buffer.data();
      Desc.SizeInBytes = Buffer.size() * sizeof(uint32_t);
      Desc.Kind = static_cast<uint32_t>(ResourceKind::Raw);
      Desc.Flags = FEME_DESCRIPTOR_UAV;
      DispatchResources Resources;
      Resources.ResourceHeap = ArrayRef<FemeDescriptor>(&Desc, 1);
      Resources.ImageHeap = Images;
      for (auto Format : {ResourceFormat::R32G32B32A32_SINT,
                          ResourceFormat::R32G32B32A32_UINT}) {
        Images[0].Format = Images[1].Format = static_cast<uint32_t>(Format);
        auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                                 Resources, {1, 4, 5});
        for (unsigned Repeat = 0; Repeat < 3; ++Repeat)
          for (unsigned GZ = 0; GZ < 5; ++GZ)
            for (unsigned GY = 0; GY < 4; ++GY) {
              SCOPED_TRACE(testing::Message()
                           << "reference=" << Reference << " wave=" << WaveSize
                           << " format=" << Images[0].Format << " group=" << GY
                           << "," << GZ << " repeat=" << Repeat);
              std::fill(Buffer.begin(), Buffer.end(), 42);
              ASSERT_THAT_ERROR(
                  (*Stage)->invokeGroup(Prepared, {0, GY, GZ}, {}),
                  Succeeded());
              EXPECT_EQ(Buffer.front(), 42u);
              EXPECT_EQ(Buffer.back(), 42u);
              int Mip = int(GZ) - 1;
              for (unsigned Lane = 0; Lane < 5; ++Lane)
                for (unsigned C = 0; C < 4; ++C) {
                  int X = int(Lane) - 1 + (C & 1 ? -1 : 1);
                  int Layer = C >= 2 ? int(GY) - 1 : 0;
                  uint32_t Expected = 0;
                  if (Mip >= 0 && Mip < 3 && Layer >= 0 && Layer < 2 &&
                      X >= 0 && X < (4 >> Mip))
                    Expected = Color(Layer, Mip, X, C);
                  EXPECT_EQ(Buffer[1 + Lane * 4 + C], Expected);
                }
            }
      }
    }
}

TEST(CompiledStageTest, ComputeInteger3DLoadsPreserveBitsMipsOffsetsAndBounds) {
  constexpr char IR[] = R"(
    define void @main() #0 {
      %t = call target("dx.Texture", <4 x i32>, 0, 0, 0, 4) @llvm.dx.resource.handlefromheap.tdx.Texture_v4i32_0_0_0_4t(i32 0)
      %out = call target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32 0)
      %tid = call i32 @llvm.dx.thread.id.in.group(i32 0)
      %gx = call i32 @llvm.dx.group.id(i32 0)
      %gy = call i32 @llvm.dx.group.id(i32 1)
      %gz = call i32 @llvm.dx.group.id(i32 2)
      %x = sub i32 %tid, 1
      %y = sub i32 %gx, 1
      %z = sub i32 %gy, 1
      %mip = sub i32 %gz, 1
      %c0 = insertelement <3 x i32> poison, i32 %x, i32 0
      %c1 = insertelement <3 x i32> %c0, i32 %y, i32 1
      %coord = insertelement <3 x i32> %c1, i32 %z, i32 2
      %r = call i32 @llvm.dx.resource.load.level.i32.tdx.Texture_v4i32_0_0_0_4t.v3i32.i32.v3i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 4) %t, <3 x i32> %coord, i32 %mip, <3 x i32> <i32 1, i32 -1, i32 1>)
      %rg = call <2 x i32> @llvm.dx.resource.load.level.v2i32.tdx.Texture_v4i32_0_0_0_4t.v3i32.i32.v3i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 4) %t, <3 x i32> %coord, i32 %mip, <3 x i32> <i32 -1, i32 1, i32 -1>)
      %rgb = call <3 x i32> @llvm.dx.resource.load.level.v3i32.tdx.Texture_v4i32_0_0_0_4t.v3i32.i32.v3i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 4) %t, <3 x i32> %coord, i32 %mip, <3 x i32> zeroinitializer)
      %rgba = call <4 x i32> @llvm.dx.resource.load.level.v4i32.tdx.Texture_v4i32_0_0_0_4t.v3i32.i32.v3i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 4) %t, <3 x i32> %coord, i32 %mip, <3 x i32> zeroinitializer)
      %g = extractelement <2 x i32> %rg, i32 1
      %b = extractelement <3 x i32> %rgb, i32 2
      %a = extractelement <4 x i32> %rgba, i32 3
      %base0 = mul i32 %tid, 16
      %base = add i32 %base0, 4
      %go = add i32 %base, 4
      %bo = add i32 %base, 8
      %ao = add i32 %base, 12
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %base, i32 poison, i32 %r)
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %go, i32 poison, i32 %g)
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %bo, i32 poison, i32 %b)
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %ao, i32 poison, i32 %a)
      ret void
    }
    declare target("dx.Texture", <4 x i32>, 0, 0, 0, 4) @llvm.dx.resource.handlefromheap.tdx.Texture_v4i32_0_0_0_4t(i32)
    declare target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32)
    declare i32 @llvm.dx.resource.load.level.i32.tdx.Texture_v4i32_0_0_0_4t.v3i32.i32.v3i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 4), <3 x i32>, i32, <3 x i32>)
    declare <2 x i32> @llvm.dx.resource.load.level.v2i32.tdx.Texture_v4i32_0_0_0_4t.v3i32.i32.v3i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 4), <3 x i32>, i32, <3 x i32>)
    declare <3 x i32> @llvm.dx.resource.load.level.v3i32.tdx.Texture_v4i32_0_0_0_4t.v3i32.i32.v3i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 4), <3 x i32>, i32, <3 x i32>)
    declare <4 x i32> @llvm.dx.resource.load.level.v4i32.tdx.Texture_v4i32_0_0_0_4t.v3i32.i32.v3i32(target("dx.Texture", <4 x i32>, 0, 0, 0, 4), <3 x i32>, i32, <3 x i32>)
    declare void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
    declare i32 @llvm.dx.thread.id.in.group(i32)
    declare i32 @llvm.dx.group.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="5,1,1" }
  )";
  auto Color = [](unsigned Mip, unsigned X, unsigned Y, unsigned Z,
                  unsigned C) {
    uint32_t Bits[] = {0x80000001u, 0xffffffffu, 0x7fffffffu, 0x12345679u};
    return Bits[C] ^ (10000 * Mip + 1000 * Z + 100 * Y + 10 * X);
  };
  std::vector<uint32_t> Texels(292);
  unsigned Offset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned Size = 4u >> Mip;
    for (unsigned Z = 0; Z < Size; ++Z)
      for (unsigned Y = 0; Y < Size; ++Y)
        for (unsigned X = 0; X < Size; ++X)
          for (unsigned C = 0; C < 4; ++C)
            Texels[Offset + ((Z * Size + Y) * Size + X) * 4 + C] =
                Color(Mip, X, Y, Z, C);
    Offset += Size * Size * Size * 4;
  }
  FemeImageSubresourceLayout Mips[] = {
      {0, 64, 256, 0}, {1024, 32, 64, 0}, {1152, 16, 16, 0}};
  FemeImageDescriptor Image{};
  Image.Data = Texels.data();
  Image.SizeInBytes = Texels.size() * sizeof(uint32_t);
  Image.Dimension = static_cast<uint32_t>(ImageDimension::Texture3D);
  Image.Width = Image.Height = Image.Depth = 4;
  Image.ArrayLayers = Image.PlaneCount = Image.SampleCount = 1;
  Image.MipLevels = Image.MipLayoutCount = 3;
  Image.MipLayouts = Mips;
  Image.Flags = FEME_IMAGE_SAMPLED;
  for (bool Reference : {false, true})
    for (unsigned WaveSize : {4u, 8u}) {
      Context Ctx;
      SMDiagnostic Err;
      auto M = parseAssemblyString(IR, Err, Ctx.getLLVMContext());
      ASSERT_TRUE(M) << Err.getMessage().str();
      JITOptions Opts;
      Opts.WaveSize = WaveSize;
      Opts.Reference = Reference;
      auto Stage = CompiledStage::create(
          Ctx, feme::Module::fromLLVMIR(std::move(M)), Opts);
      ASSERT_THAT_EXPECTED(Stage, Succeeded());
      EXPECT_FALSE((*Stage)->getResourceInfo().UsesSamplerHeap);
      std::vector<uint32_t> Buffer(22, 42);
      FemeDescriptor Desc{};
      Desc.Data = Buffer.data();
      Desc.SizeInBytes = Buffer.size() * sizeof(uint32_t);
      Desc.Kind = static_cast<uint32_t>(ResourceKind::Raw);
      Desc.Flags = FEME_DESCRIPTOR_UAV;
      DispatchResources Resources;
      Resources.ResourceHeap = ArrayRef<FemeDescriptor>(&Desc, 1);
      Resources.ImageHeap = ArrayRef<FemeImageDescriptor>(&Image, 1);
      for (auto Format : {ResourceFormat::R32G32B32A32_SINT,
                          ResourceFormat::R32G32B32A32_UINT}) {
        Image.Format = static_cast<uint32_t>(Format);
        auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                                 Resources, {6, 6, 5});
        for (unsigned Repeat = 0; Repeat < 2; ++Repeat)
          for (unsigned GZ = 0; GZ < 5; ++GZ)
            for (unsigned GY = 0; GY < 6; ++GY)
              for (unsigned GX = 0; GX < 6; ++GX) {
                SCOPED_TRACE(testing::Message()
                             << "format=" << Image.Format
                             << " reference=" << Reference
                             << " wave=" << WaveSize << " group=" << GX << ","
                             << GY << "," << GZ << " repeat=" << Repeat);
                std::fill(Buffer.begin(), Buffer.end(), 42);
                ASSERT_THAT_ERROR(
                    (*Stage)->invokeGroup(Prepared, {GX, GY, GZ}, {}),
                    Succeeded());
                EXPECT_EQ(Buffer.front(), 42u);
                EXPECT_EQ(Buffer.back(), 42u);
                int Mip = int(GZ) - 1;
                for (unsigned Lane = 0; Lane < 5; ++Lane)
                  for (unsigned C = 0; C < 4; ++C) {
                    int Sign = C == 0 ? 1 : C == 1 ? -1 : 0;
                    int X = int(Lane) - 1 + Sign;
                    int Y = int(GX) - 1 - Sign;
                    int Z = int(GY) - 1 + Sign;
                    uint32_t Expected = 0;
                    if (Mip >= 0 && Mip < 3) {
                      int Size = 4 >> Mip;
                      if (X >= 0 && Y >= 0 && Z >= 0 && X < Size && Y < Size &&
                          Z < Size)
                        Expected = Color(Mip, X, Y, Z, C);
                    }
                    EXPECT_EQ(Buffer[1 + Lane * 4 + C], Expected);
                  }
              }
      }
    }
}

TEST(CompiledStageTest,
     Compute1DLoadsSelectLayerMipOffsetsComponentsAndBounds) {
  constexpr char IR[] = R"(
    define void @main() #0 {
      %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 1) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_1t(i32 0)
      %a = call target("dx.Texture", <4 x float>, 0, 0, 0, 6) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_6t(i32 1)
      %out = call target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32 0)
      %tid = call i32 @llvm.dx.thread.id.in.group(i32 0)
      %gy = call i32 @llvm.dx.group.id(i32 1)
      %gz = call i32 @llvm.dx.group.id(i32 2)
      %x = sub i32 %tid, 1
      %layer = sub i32 %gy, 1
      %mip = sub i32 %gz, 1
      %c0 = insertelement <2 x i32> poison, i32 %x, i32 0
      %coord = insertelement <2 x i32> %c0, i32 %layer, i32 1
      %r = call float @llvm.dx.resource.load.level.f32.tdx.Texture_v4f32_0_0_0_1t.i32.i32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 1) %t, i32 %x, i32 %mip, i32 1)
      %rg = call <2 x float> @llvm.dx.resource.load.level.v2f32.tdx.Texture_v4f32_0_0_0_1t.i32.i32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 1) %t, i32 %x, i32 %mip, i32 -1)
      %rgb = call <3 x float> @llvm.dx.resource.load.level.v3f32.tdx.Texture_v4f32_0_0_0_6t.v2i32.i32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 6) %a, <2 x i32> %coord, i32 %mip, i32 1)
      %rgba = call <4 x float> @llvm.dx.resource.load.level.v4f32.tdx.Texture_v4f32_0_0_0_6t.v2i32.i32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 6) %a, <2 x i32> %coord, i32 %mip, i32 -1)
      %g = extractelement <2 x float> %rg, i32 1
      %b = extractelement <3 x float> %rgb, i32 2
      %v = extractelement <4 x float> %rgba, i32 3
      %ri = fptoui float %r to i32
      %gi = fptoui float %g to i32
      %bi = fptoui float %b to i32
      %vi = fptoui float %v to i32
      %base0 = mul i32 %tid, 16
      %base = add i32 %base0, 4
      %go = add i32 %base, 4
      %bo = add i32 %base, 8
      %vo = add i32 %base, 12
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %base, i32 poison, i32 %ri)
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %go, i32 poison, i32 %gi)
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %bo, i32 poison, i32 %bi)
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %vo, i32 poison, i32 %vi)
      ret void
    }
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 1) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_1t(i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 6) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_6t(i32)
    declare target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32)
    declare float @llvm.dx.resource.load.level.f32.tdx.Texture_v4f32_0_0_0_1t.i32.i32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 1), i32, i32, i32)
    declare <2 x float> @llvm.dx.resource.load.level.v2f32.tdx.Texture_v4f32_0_0_0_1t.i32.i32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 1), i32, i32, i32)
    declare <3 x float> @llvm.dx.resource.load.level.v3f32.tdx.Texture_v4f32_0_0_0_6t.v2i32.i32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 6), <2 x i32>, i32, i32)
    declare <4 x float> @llvm.dx.resource.load.level.v4f32.tdx.Texture_v4f32_0_0_0_6t.v2i32.i32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 6), <2 x i32>, i32, i32)
    declare void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
    declare i32 @llvm.dx.thread.id.in.group(i32)
    declare i32 @llvm.dx.group.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="5,1,1" }
  )";
  auto Color = [](unsigned Layer, unsigned Mip, unsigned X, unsigned C) {
    return 10000 * C + 1000 * Layer + 100 * Mip + X + 1;
  };
  std::vector<float> PlainTexels(28), ArrayTexels(56);
  unsigned PlainOffset = 0, ArrayOffset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned Size = 4 >> Mip;
    for (unsigned Layer = 0; Layer < 2; ++Layer)
      for (unsigned X = 0; X < Size; ++X)
        for (unsigned C = 0; C < 4; ++C) {
          ArrayTexels[ArrayOffset + (Layer * Size + X) * 4 + C] =
              float(Color(Layer, Mip, X, C));
          if (Layer == 0)
            PlainTexels[PlainOffset + X * 4 + C] = float(Color(0, Mip, X, C));
        }
    PlainOffset += Size * 4;
    ArrayOffset += Size * 8;
  }
  FemeImageSubresourceLayout PlainMips[] = {
      {0, 64, 64, 0}, {64, 32, 32, 0}, {96, 16, 16, 0}};
  FemeImageSubresourceLayout ArrayMips[] = {
      {0, 64, 64, 0}, {128, 32, 32, 0}, {192, 16, 16, 0}};
  FemeImageDescriptor Images[2]{};
  Images[0].Data = PlainTexels.data();
  Images[0].SizeInBytes = PlainTexels.size() * sizeof(float);
  Images[0].Dimension = static_cast<uint32_t>(ImageDimension::Texture1D);
  Images[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Images[0].Width = 4;
  Images[0].Height = Images[0].Depth = Images[0].ArrayLayers =
      Images[0].PlaneCount = Images[0].SampleCount = 1;
  Images[0].MipLevels = Images[0].MipLayoutCount = 3;
  Images[0].MipLayouts = PlainMips;
  Images[0].Flags = FEME_IMAGE_SAMPLED;
  Images[1] = Images[0];
  Images[1].Data = ArrayTexels.data();
  Images[1].SizeInBytes = ArrayTexels.size() * sizeof(float);
  Images[1].Dimension = static_cast<uint32_t>(ImageDimension::Texture1DArray);
  Images[1].ArrayLayers = 2;
  Images[1].MipLayouts = ArrayMips;
  for (bool Reference : {false, true})
    for (unsigned WaveSize : {4u, 8u}) {
      Context Ctx;
      SMDiagnostic Err;
      auto M = parseAssemblyString(IR, Err, Ctx.getLLVMContext());
      ASSERT_TRUE(M) << Err.getMessage().str();
      JITOptions Opts;
      Opts.WaveSize = WaveSize;
      Opts.Reference = Reference;
      auto Stage = CompiledStage::create(
          Ctx, feme::Module::fromLLVMIR(std::move(M)), Opts);
      ASSERT_THAT_EXPECTED(Stage, Succeeded());
      EXPECT_FALSE((*Stage)->getResourceInfo().UsesSamplerHeap);
      std::vector<uint32_t> Buffer(22, 42);
      FemeDescriptor Desc{};
      Desc.Data = Buffer.data();
      Desc.SizeInBytes = Buffer.size() * sizeof(uint32_t);
      Desc.Kind = static_cast<uint32_t>(ResourceKind::Raw);
      Desc.Flags = FEME_DESCRIPTOR_UAV;
      DispatchResources Resources;
      Resources.ResourceHeap = ArrayRef<FemeDescriptor>(&Desc, 1);
      Resources.ImageHeap = Images;
      auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                               Resources, {1, 4, 5});
      for (unsigned Repeat = 0; Repeat < 3; ++Repeat)
        for (unsigned GZ = 0; GZ < 5; ++GZ)
          for (unsigned GY = 0; GY < 4; ++GY) {
            SCOPED_TRACE(testing::Message()
                         << "reference=" << Reference << " wave=" << WaveSize
                         << " group=" << GY << "," << GZ
                         << " repeat=" << Repeat);
            std::fill(Buffer.begin(), Buffer.end(), 42);
            ASSERT_THAT_ERROR((*Stage)->invokeGroup(Prepared, {0, GY, GZ}, {}),
                              Succeeded());
            EXPECT_EQ(Buffer.front(), 42u);
            EXPECT_EQ(Buffer.back(), 42u);
            int Mip = int(GZ) - 1;
            for (unsigned Lane = 0; Lane < 5; ++Lane)
              for (unsigned C = 0; C < 4; ++C) {
                int X = int(Lane) - 1 + (C & 1 ? -1 : 1);
                int Layer = C >= 2 ? int(GY) - 1 : 0;
                uint32_t Expected = 0;
                if (Mip >= 0 && Mip < 3 && Layer >= 0 && Layer < 2 && X >= 0 &&
                    X < (4 >> Mip))
                  Expected = Color(Layer, Mip, X, C);
                EXPECT_EQ(Buffer[1 + Lane * 4 + C], Expected);
              }
          }
    }
}

TEST(CompiledStageTest, Compute3DLoadsSelectMipsOffsetsComponentsAndBounds) {
  constexpr char IR[] = R"(
    define void @main() #0 {
      %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 4) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_4t(i32 0)
      %out = call target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32 0)
      %tid = call i32 @llvm.dx.thread.id.in.group(i32 0)
      %gx = call i32 @llvm.dx.group.id(i32 0)
      %gy = call i32 @llvm.dx.group.id(i32 1)
      %gz = call i32 @llvm.dx.group.id(i32 2)
      %x = sub i32 %tid, 1
      %y = sub i32 %gx, 1
      %z = sub i32 %gy, 1
      %mip = sub i32 %gz, 1
      %c0 = insertelement <3 x i32> poison, i32 %x, i32 0
      %c1 = insertelement <3 x i32> %c0, i32 %y, i32 1
      %coord = insertelement <3 x i32> %c1, i32 %z, i32 2
      %r = call float @llvm.dx.resource.load.level.f32.tdx.Texture_v4f32_0_0_0_4t.v3i32.i32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4) %t, <3 x i32> %coord, i32 %mip, <3 x i32> <i32 1, i32 -1, i32 1>)
      %rg = call <2 x float> @llvm.dx.resource.load.level.v2f32.tdx.Texture_v4f32_0_0_0_4t.v3i32.i32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4) %t, <3 x i32> %coord, i32 %mip, <3 x i32> <i32 -1, i32 1, i32 -1>)
      %rgb = call <3 x float> @llvm.dx.resource.load.level.v3f32.tdx.Texture_v4f32_0_0_0_4t.v3i32.i32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4) %t, <3 x i32> %coord, i32 %mip, <3 x i32> zeroinitializer)
      %rgba = call <4 x float> @llvm.dx.resource.load.level.v4f32.tdx.Texture_v4f32_0_0_0_4t.v3i32.i32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4) %t, <3 x i32> %coord, i32 %mip, <3 x i32> zeroinitializer)
      %g = extractelement <2 x float> %rg, i32 1
      %b = extractelement <3 x float> %rgb, i32 2
      %a = extractelement <4 x float> %rgba, i32 3
      %ri = fptoui float %r to i32
      %gi = fptoui float %g to i32
      %bi = fptoui float %b to i32
      %ai = fptoui float %a to i32
      %base0 = mul i32 %tid, 16
      %base = add i32 %base0, 4
      %go = add i32 %base, 4
      %bo = add i32 %base, 8
      %ao = add i32 %base, 12
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %base, i32 poison, i32 %ri)
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %go, i32 poison, i32 %gi)
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %bo, i32 poison, i32 %bi)
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %ao, i32 poison, i32 %ai)
      ret void
    }
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 4) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_4t(i32)
    declare target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32)
    declare float @llvm.dx.resource.load.level.f32.tdx.Texture_v4f32_0_0_0_4t.v3i32.i32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4), <3 x i32>, i32, <3 x i32>)
    declare <2 x float> @llvm.dx.resource.load.level.v2f32.tdx.Texture_v4f32_0_0_0_4t.v3i32.i32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4), <3 x i32>, i32, <3 x i32>)
    declare <3 x float> @llvm.dx.resource.load.level.v3f32.tdx.Texture_v4f32_0_0_0_4t.v3i32.i32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4), <3 x i32>, i32, <3 x i32>)
    declare <4 x float> @llvm.dx.resource.load.level.v4f32.tdx.Texture_v4f32_0_0_0_4t.v3i32.i32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4), <3 x i32>, i32, <3 x i32>)
    declare void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
    declare i32 @llvm.dx.thread.id.in.group(i32)
    declare i32 @llvm.dx.group.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="5,1,1" }
  )";
  std::vector<float> Texels(292);
  unsigned Offset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned Size = 4u >> Mip;
    for (unsigned Z = 0; Z < Size; ++Z)
      for (unsigned Y = 0; Y < Size; ++Y)
        for (unsigned X = 0; X < Size; ++X)
          for (unsigned C = 0; C < 4; ++C)
            Texels[Offset + ((Z * Size + Y) * Size + X) * 4 + C] =
                float(10000 * C + 1000 * Mip + 100 * Z + 10 * Y + X + 1);
    Offset += Size * Size * Size * 4;
  }
  FemeImageSubresourceLayout Mips[] = {
      {0, 64, 256, 0}, {1024, 32, 64, 0}, {1152, 16, 16, 0}};
  FemeImageDescriptor Image{};
  Image.Data = Texels.data();
  Image.SizeInBytes = Texels.size() * sizeof(float);
  Image.Dimension = static_cast<uint32_t>(ImageDimension::Texture3D);
  Image.Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Image.Width = Image.Height = Image.Depth = 4;
  Image.ArrayLayers = Image.PlaneCount = Image.SampleCount = 1;
  Image.MipLevels = Image.MipLayoutCount = 3;
  Image.MipLayouts = Mips;
  Image.Flags = FEME_IMAGE_SAMPLED;
  for (bool Reference : {false, true})
    for (unsigned WaveSize : {4u, 8u}) {
      Context Ctx;
      SMDiagnostic Err;
      auto M = parseAssemblyString(IR, Err, Ctx.getLLVMContext());
      ASSERT_TRUE(M) << Err.getMessage().str();
      JITOptions Opts;
      Opts.WaveSize = WaveSize;
      Opts.Reference = Reference;
      auto Stage = CompiledStage::create(
          Ctx, feme::Module::fromLLVMIR(std::move(M)), Opts);
      ASSERT_THAT_EXPECTED(Stage, Succeeded());
      EXPECT_FALSE((*Stage)->getResourceInfo().UsesSamplerHeap);
      std::vector<uint32_t> Buffer(22, 42);
      FemeDescriptor Desc{};
      Desc.Data = Buffer.data();
      Desc.SizeInBytes = Buffer.size() * sizeof(uint32_t);
      Desc.Kind = static_cast<uint32_t>(ResourceKind::Raw);
      Desc.Flags = FEME_DESCRIPTOR_UAV;
      DispatchResources Resources;
      Resources.ResourceHeap = ArrayRef<FemeDescriptor>(&Desc, 1);
      Resources.ImageHeap = ArrayRef<FemeImageDescriptor>(&Image, 1);
      auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                               Resources, {6, 6, 5});
      for (unsigned Repeat = 0; Repeat < 3; ++Repeat)
        for (unsigned GZ = 0; GZ < 5; ++GZ)
          for (unsigned GY = 0; GY < 6; ++GY)
            for (unsigned GX = 0; GX < 6; ++GX) {
              SCOPED_TRACE(testing::Message()
                           << "reference=" << Reference << " wave=" << WaveSize
                           << " group=" << GX << "," << GY << "," << GZ
                           << " repeat=" << Repeat);
              std::fill(Buffer.begin(), Buffer.end(), 42);
              ASSERT_THAT_ERROR(
                  (*Stage)->invokeGroup(Prepared, {GX, GY, GZ}, {}),
                  Succeeded());
              EXPECT_EQ(Buffer.front(), 42u);
              EXPECT_EQ(Buffer.back(), 42u);
              int Mip = int(GZ) - 1;
              for (unsigned Lane = 0; Lane < 5; ++Lane)
                for (unsigned C = 0; C < 4; ++C) {
                  int Sign = C == 0 ? 1 : C == 1 ? -1 : 0;
                  int X = int(Lane) - 1 + Sign;
                  int Y = int(GX) - 1 - Sign;
                  int Z = int(GY) - 1 + Sign;
                  uint32_t Expected = 0;
                  if (Mip >= 0 && Mip < 3) {
                    int Size = 4 >> Mip;
                    if (X >= 0 && Y >= 0 && Z >= 0 && X < Size && Y < Size &&
                        Z < Size)
                      Expected =
                          10000 * C + 1000 * Mip + 100 * Z + 10 * Y + X + 1;
                  }
                  EXPECT_EQ(Buffer[1 + Lane * 4 + C], Expected);
                }
            }
    }
}

TEST(CompiledStageTest, Fragment3DExplicitLodSelectsMipOffsetsAndComponents) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %u = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %v = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %w = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %lod = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 3, i32 0)
      %c0 = insertelement <3 x float> poison, float %u, i32 0
      %c1 = insertelement <3 x float> %c0, float %v, i32 1
      %coord = insertelement <3 x float> %c1, float %w, i32 2
      %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 4) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_4t(i32 0)
      %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
      %r = call float @llvm.dx.resource.samplelevel.f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, float %lod, <3 x i32> <i32 1, i32 -1, i32 1>)
      %rg = call <2 x float> @llvm.dx.resource.samplelevel.v2f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, float %lod, <3 x i32> <i32 -1, i32 1, i32 -1>)
      %rgb = call <3 x float> @llvm.dx.resource.samplelevel.v3f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, float %lod, <3 x i32> <i32 1, i32 -1, i32 1>)
      %rgba = call <4 x float> @llvm.dx.resource.samplelevel.v4f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, float %lod, <3 x i32> <i32 1, i32 -1, i32 1>)
      %g = extractelement <2 x float> %rg, i32 1
      %b = extractelement <3 x float> %rgb, i32 2
      %a = extractelement <4 x float> %rgba, i32 3
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %r, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %g, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %b, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float %a, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 4) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_4t(i32)
    declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
    declare float @llvm.dx.resource.samplelevel.f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4), target("dx.Sampler", 0), <3 x float>, float, <3 x i32>)
    declare <2 x float> @llvm.dx.resource.samplelevel.v2f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4), target("dx.Sampler", 0), <3 x float>, float, <3 x i32>)
    declare <3 x float> @llvm.dx.resource.samplelevel.v3f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4), target("dx.Sampler", 0), <3 x float>, float, <3 x i32>)
    declare <4 x float> @llvm.dx.resource.samplelevel.v4f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4), target("dx.Sampler", 0), <3 x float>, float, <3 x i32>)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  auto Color = [](unsigned Mip, unsigned X, unsigned Y, unsigned Z,
                  unsigned C) {
    return float(10000 * C + 1000 * Mip + 100 * Z + 10 * Y + X + 1);
  };
  std::vector<float> Texels(292);
  unsigned Offset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned Size = 4u >> Mip;
    for (unsigned Z = 0; Z < Size; ++Z)
      for (unsigned Y = 0; Y < Size; ++Y)
        for (unsigned X = 0; X < Size; ++X)
          for (unsigned C = 0; C < 4; ++C)
            Texels[Offset + ((Z * Size + Y) * Size + X) * 4 + C] =
                Color(Mip, X, Y, Z, C);
    Offset += Size * Size * Size * 4;
  }
  FemeImageSubresourceLayout Mips[] = {
      {0, 64, 256, 0}, {1024, 32, 64, 0}, {1152, 16, 16, 0}};
  FemeImageDescriptor Image{};
  Image.Data = Texels.data();
  Image.SizeInBytes = Texels.size() * sizeof(float);
  Image.Dimension = static_cast<uint32_t>(ImageDimension::Texture3D);
  Image.Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Image.Width = Image.Height = Image.Depth = 4;
  Image.ArrayLayers = Image.PlaneCount = Image.SampleCount = 1;
  Image.MipLevels = Image.MipLayoutCount = 3;
  Image.MipLayouts = Mips;
  Image.Flags = FEME_IMAGE_SAMPLED;
  FemeSamplerDescriptor Sampler{};
  Sampler.MaxLod = 2.0f;
  Sampler.AddressU = Sampler.AddressV = Sampler.AddressW =
      static_cast<uint32_t>(SamplerAddressMode::ClampToEdge);
  EntrySignature Sig;
  auto Input = makeFloatInput(0);
  auto Output = makeFloatOutput(1);
  Input.ComponentCount = Output.ComponentCount = 4;
  Sig.Elements.push_back(Input);
  Sig.Elements.push_back(Output);
  FemeStageElement InputElement{}, OutputElements[2]{};
  InputElement.ElementID = 0;
  InputElement.ComponentCount = 4;
  InputElement.RowCount = 1;
  InputElement.ComponentStride = 4;
  InputElement.InvocationStride = 16;
  OutputElements[1] = InputElement;
  OutputElements[1].ElementID = 1;
  FemeStageLayout InputLayout{}, OutputLayout{};
  InputLayout.Elements = &InputElement;
  InputLayout.ElementCount = 1;
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 2;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_TRUE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (unsigned QuadCount : {1u, 3u}) {
      SCOPED_TRACE(testing::Message()
                   << "wave=" << WaveSize << " quads=" << QuadCount);
      std::vector<float> Inputs(16 * QuadCount);
      std::vector<float> Outputs(16 * QuadCount + 2, -42.0f);
      std::vector<FemeFragmentInvocation> Invocations(QuadCount);
      std::vector<FemeFragmentResult> Results(QuadCount);
      for (auto &Invocation : Invocations) {
        Invocation.LiveMask = 0xf;
        Invocation.SideEffectMask = 0x5;
      }
      FragmentResources Resources;
      Resources.ImageHeap = ArrayRef<FemeImageDescriptor>(&Image, 1);
      Resources.SamplerHeap = ArrayRef<FemeSamplerDescriptor>(&Sampler, 1);
      Resources.InputLayout = &InputLayout;
      Resources.Inputs = Inputs.data();
      Resources.OutputLayout = &OutputLayout;
      Resources.Outputs = Outputs.data() + 1;
      Resources.Invocations = Invocations;
      Resources.Results = Results;
      auto Prepared =
          PreparedFragmentBatch::create((*Stage)->getResourceInfo(), Resources);
      for (unsigned Repeat = 0; Repeat < 3; ++Repeat) {
        for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
          Inputs[Lane * 4] = Repeat & 1 ? 0.625f : 0.125f;
          Inputs[Lane * 4 + 1] = 0.5f;
          Inputs[Lane * 4 + 2] = 0.5f;
          Inputs[Lane * 4 + 3] = float((Lane / 2 + Repeat) % 3);
        }
        std::fill(Outputs.begin(), Outputs.end(), -42.0f);
        ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
        EXPECT_EQ(Outputs.front(), -42.0f);
        EXPECT_EQ(Outputs.back(), -42.0f);
        for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane)
          for (unsigned C = 0; C < 4; ++C) {
            unsigned Mip = unsigned(Inputs[Lane * 4 + 3]);
            int Size = 4 >> Mip;
            int Sign = C == 1 ? -1 : 1;
            unsigned X =
                std::clamp(int(Inputs[Lane * 4] * Size) + Sign, 0, Size - 1);
            unsigned Y = std::clamp(int(Inputs[Lane * 4 + 1] * Size) - Sign, 0,
                                    Size - 1);
            unsigned Z = std::clamp(int(Inputs[Lane * 4 + 2] * Size) + Sign, 0,
                                    Size - 1);
            EXPECT_EQ(Outputs[1 + Lane * 4 + C],
                      Lane & 1 ? -42.0f : Color(Mip, X, Y, Z, C));
          }
        for (const auto &Result : Results) {
          EXPECT_EQ(Result.LiveMask, 0xfu);
          EXPECT_EQ(Result.SideEffectMask, 0x5u);
        }
      }
    }
  }
}

TEST(CompiledStageTest, Fragment2DArrayExplicitLodSelectsOffsetsAndComponents) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %u = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %v = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %layer = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %lod = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 3, i32 0)
      %c0 = insertelement <3 x float> poison, float %u, i32 0
      %c1 = insertelement <3 x float> %c0, float %v, i32 1
      %coord = insertelement <3 x float> %c1, float %layer, i32 2
      %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 7) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_7t(i32 0)
      %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
      %r = call float @llvm.dx.resource.samplelevel.f32.tdx.Texture_v4f32_0_0_0_7t.tdx.Sampler_0t.v3f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 7) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, float %lod, <2 x i32> <i32 1, i32 -1>)
      %rg = call <2 x float> @llvm.dx.resource.samplelevel.v2f32.tdx.Texture_v4f32_0_0_0_7t.tdx.Sampler_0t.v3f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 7) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, float %lod, <2 x i32> <i32 -1, i32 1>)
      %rgb = call <3 x float> @llvm.dx.resource.samplelevel.v3f32.tdx.Texture_v4f32_0_0_0_7t.tdx.Sampler_0t.v3f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 7) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, float %lod, <2 x i32> <i32 1, i32 -1>)
      %rgba = call <4 x float> @llvm.dx.resource.samplelevel.v4f32.tdx.Texture_v4f32_0_0_0_7t.tdx.Sampler_0t.v3f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 7) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, float %lod, <2 x i32> <i32 1, i32 -1>)
      %g = extractelement <2 x float> %rg, i32 1
      %b = extractelement <3 x float> %rgb, i32 2
      %a = extractelement <4 x float> %rgba, i32 3
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %r, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %g, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %b, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float %a, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 7) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_7t(i32)
    declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
    declare float @llvm.dx.resource.samplelevel.f32.tdx.Texture_v4f32_0_0_0_7t.tdx.Sampler_0t.v3f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 7), target("dx.Sampler", 0), <3 x float>, float, <2 x i32>)
    declare <2 x float> @llvm.dx.resource.samplelevel.v2f32.tdx.Texture_v4f32_0_0_0_7t.tdx.Sampler_0t.v3f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 7), target("dx.Sampler", 0), <3 x float>, float, <2 x i32>)
    declare <3 x float> @llvm.dx.resource.samplelevel.v3f32.tdx.Texture_v4f32_0_0_0_7t.tdx.Sampler_0t.v3f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 7), target("dx.Sampler", 0), <3 x float>, float, <2 x i32>)
    declare <4 x float> @llvm.dx.resource.samplelevel.v4f32.tdx.Texture_v4f32_0_0_0_7t.tdx.Sampler_0t.v3f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 0, 7), target("dx.Sampler", 0), <3 x float>, float, <2 x i32>)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  auto Color = [](unsigned Mip, unsigned X, unsigned Y, unsigned Layer,
                  unsigned C) {
    return float(10000 * C + 1000 * Mip + 100 * Layer + 10 * Y + X + 1);
  };
  std::vector<float> Texels(168);
  unsigned Offset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned Size = 4u >> Mip;
    for (unsigned Layer = 0; Layer < 2; ++Layer)
      for (unsigned Y = 0; Y < Size; ++Y)
        for (unsigned X = 0; X < Size; ++X)
          for (unsigned C = 0; C < 4; ++C)
            Texels[Offset + ((Layer * Size + Y) * Size + X) * 4 + C] =
                Color(Mip, X, Y, Layer, C);
    Offset += 2 * Size * Size * 4;
  }
  FemeImageSubresourceLayout Mips[] = {
      {0, 64, 256, 0}, {512, 32, 64, 0}, {640, 16, 16, 0}};
  FemeImageDescriptor Image{};
  Image.Data = Texels.data();
  Image.SizeInBytes = Texels.size() * sizeof(float);
  Image.Dimension = static_cast<uint32_t>(ImageDimension::Texture2DArray);
  Image.Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Image.Width = Image.Height = 4;
  Image.Depth = Image.PlaneCount = Image.SampleCount = 1;
  Image.ArrayLayers = 2;
  Image.MipLevels = Image.MipLayoutCount = 3;
  Image.MipLayouts = Mips;
  Image.Flags = FEME_IMAGE_SAMPLED;
  FemeSamplerDescriptor Sampler{};
  Sampler.MaxLod = 2.0f;
  Sampler.AddressU = Sampler.AddressV =
      static_cast<uint32_t>(SamplerAddressMode::ClampToEdge);
  EntrySignature Sig;
  auto Input = makeFloatInput(0);
  auto Output = makeFloatOutput(1);
  Input.ComponentCount = Output.ComponentCount = 4;
  Sig.Elements.push_back(Input);
  Sig.Elements.push_back(Output);
  FemeStageElement InputElement{}, OutputElements[2]{};
  InputElement.ElementID = 0;
  InputElement.ComponentCount = 4;
  InputElement.RowCount = 1;
  InputElement.ComponentStride = 4;
  InputElement.InvocationStride = 16;
  OutputElements[1] = InputElement;
  OutputElements[1].ElementID = 1;
  FemeStageLayout InputLayout{}, OutputLayout{};
  InputLayout.Elements = &InputElement;
  InputLayout.ElementCount = 1;
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 2;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_TRUE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (unsigned QuadCount : {1u, 3u}) {
      SCOPED_TRACE(testing::Message()
                   << "wave=" << WaveSize << " quads=" << QuadCount);
      std::vector<float> Inputs(16 * QuadCount);
      std::vector<float> Outputs(16 * QuadCount + 2, -42.0f);
      std::vector<FemeFragmentInvocation> Invocations(QuadCount);
      std::vector<FemeFragmentResult> Results(QuadCount);
      for (auto &Invocation : Invocations) {
        Invocation.LiveMask = 0xf;
        Invocation.SideEffectMask = 0x5;
      }
      FragmentResources Resources;
      Resources.ImageHeap = ArrayRef<FemeImageDescriptor>(&Image, 1);
      Resources.SamplerHeap = ArrayRef<FemeSamplerDescriptor>(&Sampler, 1);
      Resources.InputLayout = &InputLayout;
      Resources.Inputs = Inputs.data();
      Resources.OutputLayout = &OutputLayout;
      Resources.Outputs = Outputs.data() + 1;
      Resources.Invocations = Invocations;
      Resources.Results = Results;
      auto Prepared =
          PreparedFragmentBatch::create((*Stage)->getResourceInfo(), Resources);
      for (unsigned Repeat = 0; Repeat < 3; ++Repeat) {
        for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
          Inputs[Lane * 4] = Repeat & 1 ? 0.625f : 0.125f;
          Inputs[Lane * 4 + 1] = 0.5f;
          Inputs[Lane * 4 + 2] = float((Lane / 2 + Repeat) % 2);
          Inputs[Lane * 4 + 3] = float((Lane / 2 + Repeat) % 3);
        }
        std::fill(Outputs.begin(), Outputs.end(), -42.0f);
        ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
        EXPECT_EQ(Outputs.front(), -42.0f);
        EXPECT_EQ(Outputs.back(), -42.0f);
        for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane)
          for (unsigned C = 0; C < 4; ++C) {
            unsigned Mip = unsigned(Inputs[Lane * 4 + 3]);
            unsigned Layer = unsigned(Inputs[Lane * 4 + 2]);
            int Size = 4 >> Mip;
            int Sign = C == 1 ? -1 : 1;
            unsigned X =
                std::clamp(int(Inputs[Lane * 4] * Size) + Sign, 0, Size - 1);
            unsigned Y = std::clamp(int(Inputs[Lane * 4 + 1] * Size) - Sign, 0,
                                    Size - 1);
            EXPECT_EQ(Outputs[1 + Lane * 4 + C],
                      Lane & 1 ? -42.0f : Color(Mip, X, Y, Layer, C));
          }
        for (const auto &Result : Results) {
          EXPECT_EQ(Result.LiveMask, 0xfu);
          EXPECT_EQ(Result.SideEffectMask, 0x5u);
        }
      }
    }
  }
}

TEST(CompiledStageTest, Compute3DExplicitLodSelectsMipsAndSamplerClamps) {
  constexpr char IR[] = R"(
    define void @main() #0 {
      %t = call target("dx.Texture", float, 0, 0, 0, 4) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_4t(i32 0)
      %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
      %out = call target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32 0)
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %bit = and i32 %tid, 1
      %odd = icmp ne i32 %bit, 0
      %lod = select i1 %odd, float 3.0, float -1.0
      %p = call float @llvm.dx.resource.samplelevel.f32.tdx.Texture_f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3i32(target("dx.Texture", float, 0, 0, 0, 4) %t, target("dx.Sampler", 0) %s, <3 x float> <float 0.5, float 0.5, float 0.5>, float %lod, <3 x i32> <i32 1, i32 -1, i32 1>)
      %pi = fptoui float %p to i32
      %base0 = mul i32 %tid, 4
      %base = add i32 %base0, 4
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %base, i32 poison, i32 %pi)
      ret void
    }
    declare target("dx.Texture", float, 0, 0, 0, 4) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_4t(i32)
    declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
    declare target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32)
    declare float @llvm.dx.resource.samplelevel.f32.tdx.Texture_f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3i32(target("dx.Texture", float, 0, 0, 0, 4), target("dx.Sampler", 0), <3 x float>, float, <3 x i32>)
    declare void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="5,1,1" }
  )";
  float Texels[73];
  std::fill_n(Texels, 64, 1.0f);
  std::fill_n(Texels + 64, 8, 11.0f);
  Texels[72] = 21.0f;
  FemeImageSubresourceLayout Mips[] = {
      {0, 16, 64, 0}, {256, 8, 16, 0}, {288, 4, 4, 0}};
  FemeImageDescriptor Image{};
  Image.Data = Texels;
  Image.SizeInBytes = sizeof(Texels);
  Image.Dimension = static_cast<uint32_t>(ImageDimension::Texture3D);
  Image.Format = static_cast<uint32_t>(ResourceFormat::R32_FLOAT);
  Image.Width = Image.Height = Image.Depth = 4;
  Image.ArrayLayers = Image.PlaneCount = Image.SampleCount = 1;
  Image.MipLevels = Image.MipLayoutCount = 3;
  Image.MipLayouts = Mips;
  Image.Flags = FEME_IMAGE_SAMPLED;
  FemeSamplerDescriptor Sampler{};
  Sampler.MaxLod = 2.0f;
  Sampler.AddressU = Sampler.AddressV = Sampler.AddressW =
      static_cast<uint32_t>(SamplerAddressMode::ClampToEdge);
  for (bool Reference : {false, true})
    for (unsigned WaveSize : {4u, 8u}) {
      Context Ctx;
      SMDiagnostic Err;
      auto M = parseAssemblyString(IR, Err, Ctx.getLLVMContext());
      ASSERT_TRUE(M) << Err.getMessage().str();
      JITOptions Opts;
      Opts.WaveSize = WaveSize;
      Opts.Reference = Reference;
      auto Stage = CompiledStage::create(
          Ctx, feme::Module::fromLLVMIR(std::move(M)), Opts);
      ASSERT_THAT_EXPECTED(Stage, Succeeded());
      EXPECT_TRUE((*Stage)->getResourceInfo().UsesSamplerHeap);
      std::vector<uint32_t> Buffer(7, 42);
      FemeDescriptor Desc{};
      Desc.Data = Buffer.data();
      Desc.SizeInBytes = Buffer.size() * sizeof(uint32_t);
      Desc.Kind = static_cast<uint32_t>(ResourceKind::Raw);
      Desc.Flags = FEME_DESCRIPTOR_UAV;
      DispatchResources Resources;
      Resources.ResourceHeap = ArrayRef<FemeDescriptor>(&Desc, 1);
      Resources.ImageHeap = ArrayRef<FemeImageDescriptor>(&Image, 1);
      Resources.SamplerHeap = ArrayRef<FemeSamplerDescriptor>(&Sampler, 1);
      for (unsigned MinMip : {0u, 1u}) {
        Sampler.MinLod = float(MinMip);
        auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                                 Resources, {1, 1, 1});
        for (unsigned Repeat = 0; Repeat < 3; ++Repeat) {
          SCOPED_TRACE(testing::Message()
                       << "reference=" << Reference << " wave=" << WaveSize
                       << " min mip=" << MinMip << " repeat=" << Repeat);
          std::fill(Buffer.begin(), Buffer.end(), 42);
          ASSERT_THAT_ERROR((*Stage)->invokeGroup(Prepared, {0, 0, 0}, {}),
                            Succeeded());
          EXPECT_EQ(Buffer.front(), 42u);
          EXPECT_EQ(Buffer.back(), 42u);
          for (unsigned Lane = 0; Lane < 5; ++Lane)
            EXPECT_EQ(Buffer[1 + Lane], (Lane & 1 ? 20u : 10u * MinMip) + 1);
        }
      }
    }
}

TEST(CompiledStageTest,
     Fragment3DExplicitGradientsSelectMipOffsetsAndComponents) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %u = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %v = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %w = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %ux = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
      %vx = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 0)
      %wx = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 0)
      %uy = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 0)
      %vy = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 1, i32 0)
      %wy = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 2, i32 0)
      %clamp = call float @feme.stage.input.load.f32(i32 3, i32 0, i32 0, i32 0)
      %c0 = insertelement <3 x float> poison, float %u, i32 0
      %c1 = insertelement <3 x float> %c0, float %v, i32 1
      %coord = insertelement <3 x float> %c1, float %w, i32 2
      %x0 = insertelement <3 x float> poison, float %ux, i32 0
      %x1 = insertelement <3 x float> %x0, float %vx, i32 1
      %dx = insertelement <3 x float> %x1, float %wx, i32 2
      %y0 = insertelement <3 x float> poison, float %uy, i32 0
      %y1 = insertelement <3 x float> %y0, float %vy, i32 1
      %dy = insertelement <3 x float> %y1, float %wy, i32 2
      %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 4) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_4t(i32 0)
      %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
      %r = call float @llvm.dx.resource.samplegrad.f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3f32.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, <3 x float> %dx, <3 x float> %dy, <3 x i32> <i32 1, i32 -1, i32 1>)
      %rg = call <2 x float> @llvm.dx.resource.samplegrad.clamp.v2f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3f32.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, <3 x float> %dx, <3 x float> %dy, <3 x i32> <i32 -1, i32 1, i32 -1>, float %clamp)
      %rgb = call <3 x float> @llvm.dx.resource.samplegrad.v3f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3f32.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, <3 x float> %dx, <3 x float> %dy, <3 x i32> <i32 1, i32 -1, i32 1>)
      %rgba = call <4 x float> @llvm.dx.resource.samplegrad.v4f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3f32.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, <3 x float> %dx, <3 x float> %dy, <3 x i32> <i32 1, i32 -1, i32 1>)
      %g = extractelement <2 x float> %rg, i32 1
      %b = extractelement <3 x float> %rgb, i32 2
      %a = extractelement <4 x float> %rgba, i32 3
      call void @feme.stage.output.store.f32(i32 4, i32 0, i32 0, float %r, i32 0)
      call void @feme.stage.output.store.f32(i32 4, i32 0, i32 1, float %g, i32 0)
      call void @feme.stage.output.store.f32(i32 4, i32 0, i32 2, float %b, i32 0)
      call void @feme.stage.output.store.f32(i32 4, i32 0, i32 3, float %a, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 4) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_4t(i32)
    declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
    declare float @llvm.dx.resource.samplegrad.f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3f32.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4), target("dx.Sampler", 0), <3 x float>, <3 x float>, <3 x float>, <3 x i32>)
    declare <2 x float> @llvm.dx.resource.samplegrad.clamp.v2f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3f32.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4), target("dx.Sampler", 0), <3 x float>, <3 x float>, <3 x float>, <3 x i32>, float)
    declare <3 x float> @llvm.dx.resource.samplegrad.v3f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3f32.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4), target("dx.Sampler", 0), <3 x float>, <3 x float>, <3 x float>, <3 x i32>)
    declare <4 x float> @llvm.dx.resource.samplegrad.v4f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3f32.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4), target("dx.Sampler", 0), <3 x float>, <3 x float>, <3 x float>, <3 x i32>)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  auto Color = [](unsigned Mip, unsigned X, unsigned Y, unsigned Z,
                  unsigned C) {
    return float(10000 * C + 1000 * Mip + 100 * Z + 10 * Y + X + 1);
  };
  std::vector<float> Texels(292);
  unsigned Offset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned Size = 4u >> Mip;
    for (unsigned Z = 0; Z < Size; ++Z)
      for (unsigned Y = 0; Y < Size; ++Y)
        for (unsigned X = 0; X < Size; ++X)
          for (unsigned C = 0; C < 4; ++C)
            Texels[Offset + ((Z * Size + Y) * Size + X) * 4 + C] =
                Color(Mip, X, Y, Z, C);
    Offset += Size * Size * Size * 4;
  }
  FemeImageSubresourceLayout Mips[] = {
      {0, 64, 256, 0}, {1024, 32, 64, 0}, {1152, 16, 16, 0}};
  FemeImageDescriptor Image{};
  Image.Data = Texels.data();
  Image.SizeInBytes = Texels.size() * sizeof(float);
  Image.Dimension = static_cast<uint32_t>(ImageDimension::Texture3D);
  Image.Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Image.Width = Image.Height = Image.Depth = 4;
  Image.ArrayLayers = Image.PlaneCount = Image.SampleCount = 1;
  Image.MipLevels = Image.MipLayoutCount = 3;
  Image.MipLayouts = Mips;
  Image.Flags = FEME_IMAGE_SAMPLED;
  FemeSamplerDescriptor Sampler{};
  Sampler.MaxLod = 2.0f;
  Sampler.AddressU = Sampler.AddressV = Sampler.AddressW =
      static_cast<uint32_t>(SamplerAddressMode::ClampToEdge);

  EntrySignature Sig;
  FemeStageElement InputElements[4]{}, OutputElements[5]{};
  for (unsigned ID = 0; ID < 5; ++ID) {
    auto Element = ID < 4 ? makeFloatInput(ID) : makeFloatOutput(ID);
    Element.ComponentCount = ID < 3 ? 3 : ID == 3 ? 1 : 4;
    Sig.Elements.push_back(Element);
    auto &Layout = ID < 4 ? InputElements[ID] : OutputElements[ID];
    Layout.ElementID = ID;
    Layout.ComponentCount = Element.ComponentCount;
    Layout.RowCount = 1;
    Layout.ComponentStride = 4;
    Layout.InvocationStride = ID < 4 ? 40 : 16;
    Layout.DataOffset = ID < 4 ? ID * 12 : 0;
  }
  FemeStageLayout InputLayout{}, OutputLayout{};
  InputLayout.Elements = InputElements;
  InputLayout.ElementCount = 4;
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 5;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_TRUE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (unsigned QuadCount : {1u, 3u})
      for (unsigned Axis = 0; Axis < 6; ++Axis) {
        SCOPED_TRACE(testing::Message()
                     << "wave=" << WaveSize << " quads=" << QuadCount
                     << " gradient component=" << Axis);
        std::vector<float> Inputs(40 * QuadCount);
        std::vector<float> Outputs(16 * QuadCount + 2, -42.0f);
        std::vector<FemeFragmentInvocation> Invocations(QuadCount);
        std::vector<FemeFragmentResult> Results(QuadCount);
        for (auto &Invocation : Invocations) {
          Invocation.LiveMask = 0xf;
          Invocation.SideEffectMask = 0x5;
        }
        FragmentResources Resources;
        Resources.ImageHeap = ArrayRef<FemeImageDescriptor>(&Image, 1);
        Resources.SamplerHeap = ArrayRef<FemeSamplerDescriptor>(&Sampler, 1);
        Resources.InputLayout = &InputLayout;
        Resources.Inputs = Inputs.data();
        Resources.OutputLayout = &OutputLayout;
        Resources.Outputs = Outputs.data() + 1;
        Resources.Invocations = Invocations;
        Resources.Results = Results;
        auto Prepared = PreparedFragmentBatch::create(
            (*Stage)->getResourceInfo(), Resources);
        for (unsigned Repeat = 0; Repeat < 3; ++Repeat) {
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
            unsigned Mip = (Lane / 2 + Repeat) % 3;
            Inputs[Lane * 10] = Repeat & 1 ? 0.625f : 0.125f;
            Inputs[Lane * 10 + 1] = Inputs[Lane * 10 + 2] = 0.5f;
            Inputs[Lane * 10 + 3 + Axis] =
                (Axis < 3 ? 0.25f : -0.25f) * float(1u << Mip);
            Inputs[Lane * 10 + 9] = ((Lane / 2 + Repeat) & 1) ? 2.0f : 0.0f;
          }
          std::fill(Outputs.begin(), Outputs.end(), -42.0f);
          ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
          EXPECT_EQ(Outputs.front(), -42.0f);
          EXPECT_EQ(Outputs.back(), -42.0f);
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane)
            for (unsigned C = 0; C < 4; ++C) {
              unsigned Mip = (Lane / 2 + Repeat) % 3;
              if (C == 1)
                Mip = std::max(Mip, unsigned(Inputs[Lane * 10 + 9]));
              int Size = 4 >> Mip;
              int Sign = C == 1 ? -1 : 1;
              unsigned X =
                  std::clamp(int(Inputs[Lane * 10] * Size) + Sign, 0, Size - 1);
              unsigned Y = std::clamp(int(Inputs[Lane * 10 + 1] * Size) - Sign,
                                      0, Size - 1);
              unsigned Z = std::clamp(int(Inputs[Lane * 10 + 2] * Size) + Sign,
                                      0, Size - 1);
              EXPECT_EQ(Outputs[1 + Lane * 4 + C],
                        Lane & 1 ? -42.0f : Color(Mip, X, Y, Z, C));
            }
          for (const auto &Result : Results) {
            EXPECT_EQ(Result.LiveMask, 0xfu);
            EXPECT_EQ(Result.SideEffectMask, 0x5u);
          }
        }
      }
  }
}

TEST(CompiledStageTest, Compute3DExplicitGradientsSelectDivergentMipsAndClamp) {
  constexpr char IR[] = R"(
    define void @main() #0 {
      %t = call target("dx.Texture", float, 0, 0, 0, 4) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_4t(i32 0)
      %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
      %out = call target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32 0)
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %bit = and i32 %tid, 1
      %odd = icmp ne i32 %bit, 0
      %g = select i1 %odd, float -1.0, float -0.25
      %clamp = select i1 %odd, float 0.0, float 2.0
      %dy = insertelement <3 x float> zeroinitializer, float %g, i32 2
      %p = call float @llvm.dx.resource.samplegrad.f32.tdx.Texture_f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3f32.v3f32.v3i32(target("dx.Texture", float, 0, 0, 0, 4) %t, target("dx.Sampler", 0) %s, <3 x float> <float 0.5, float 0.5, float 0.5>, <3 x float> zeroinitializer, <3 x float> %dy, <3 x i32> <i32 1, i32 -1, i32 1>)
      %c = call float @llvm.dx.resource.samplegrad.clamp.f32.tdx.Texture_f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3f32.v3f32.v3i32(target("dx.Texture", float, 0, 0, 0, 4) %t, target("dx.Sampler", 0) %s, <3 x float> <float 0.5, float 0.5, float 0.5>, <3 x float> zeroinitializer, <3 x float> %dy, <3 x i32> <i32 -1, i32 1, i32 -1>, float %clamp)
      %pi = fptoui float %p to i32
      %ci = fptoui float %c to i32
      %base0 = mul i32 %tid, 8
      %base = add i32 %base0, 4
      %last = add i32 %base, 4
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %base, i32 poison, i32 %pi)
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %last, i32 poison, i32 %ci)
      ret void
    }
    declare target("dx.Texture", float, 0, 0, 0, 4) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_4t(i32)
    declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
    declare target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32)
    declare float @llvm.dx.resource.samplegrad.f32.tdx.Texture_f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3f32.v3f32.v3i32(target("dx.Texture", float, 0, 0, 0, 4), target("dx.Sampler", 0), <3 x float>, <3 x float>, <3 x float>, <3 x i32>)
    declare float @llvm.dx.resource.samplegrad.clamp.f32.tdx.Texture_f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3f32.v3f32.v3i32(target("dx.Texture", float, 0, 0, 0, 4), target("dx.Sampler", 0), <3 x float>, <3 x float>, <3 x float>, <3 x i32>, float)
    declare void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="5,1,1" }
  )";
  float Texels[73];
  std::fill_n(Texels, 64, 1.0f);
  std::fill_n(Texels + 64, 8, 11.0f);
  Texels[72] = 21.0f;
  FemeImageSubresourceLayout Mips[] = {
      {0, 16, 64, 0}, {256, 8, 16, 0}, {288, 4, 4, 0}};
  FemeImageDescriptor Image{};
  Image.Data = Texels;
  Image.SizeInBytes = sizeof(Texels);
  Image.Dimension = static_cast<uint32_t>(ImageDimension::Texture3D);
  Image.Format = static_cast<uint32_t>(ResourceFormat::R32_FLOAT);
  Image.Width = Image.Height = Image.Depth = 4;
  Image.ArrayLayers = Image.PlaneCount = Image.SampleCount = 1;
  Image.MipLevels = Image.MipLayoutCount = 3;
  Image.MipLayouts = Mips;
  Image.Flags = FEME_IMAGE_SAMPLED;
  FemeSamplerDescriptor Sampler{};
  Sampler.MaxLod = 2.0f;
  Sampler.AddressU = Sampler.AddressV = Sampler.AddressW =
      static_cast<uint32_t>(SamplerAddressMode::ClampToEdge);
  for (bool Reference : {false, true})
    for (unsigned WaveSize : {4u, 8u}) {
      SCOPED_TRACE(testing::Message()
                   << "reference=" << Reference << " wave=" << WaveSize);
      Context Ctx;
      SMDiagnostic Err;
      auto M = parseAssemblyString(IR, Err, Ctx.getLLVMContext());
      ASSERT_TRUE(M) << Err.getMessage().str();
      JITOptions Opts;
      Opts.WaveSize = WaveSize;
      Opts.Reference = Reference;
      auto Stage = CompiledStage::create(
          Ctx, feme::Module::fromLLVMIR(std::move(M)), Opts);
      ASSERT_THAT_EXPECTED(Stage, Succeeded());
      EXPECT_TRUE((*Stage)->getResourceInfo().UsesSamplerHeap);
      std::vector<uint32_t> Buffer(12, 42);
      FemeDescriptor Desc{};
      Desc.Data = Buffer.data();
      Desc.SizeInBytes = Buffer.size() * sizeof(uint32_t);
      Desc.Kind = static_cast<uint32_t>(ResourceKind::Raw);
      Desc.Flags = FEME_DESCRIPTOR_UAV;
      DispatchResources Resources;
      Resources.ResourceHeap = ArrayRef<FemeDescriptor>(&Desc, 1);
      Resources.ImageHeap = ArrayRef<FemeImageDescriptor>(&Image, 1);
      Resources.SamplerHeap = ArrayRef<FemeSamplerDescriptor>(&Sampler, 1);
      auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                               Resources, {1, 1, 1});
      for (unsigned Repeat = 0; Repeat < 3; ++Repeat) {
        std::fill(Buffer.begin(), Buffer.end(), 42);
        ASSERT_THAT_ERROR((*Stage)->invokeGroup(Prepared, {0, 0, 0}, {}),
                          Succeeded());
        EXPECT_EQ(Buffer.front(), 42u);
        EXPECT_EQ(Buffer.back(), 42u);
        for (unsigned Lane = 0; Lane < 5; ++Lane) {
          EXPECT_EQ(Buffer[1 + Lane * 2], Lane & 1 ? 21u : 1u);
          EXPECT_EQ(Buffer[2 + Lane * 2], 21u);
        }
      }
    }
}

TEST(CompiledStageTest,
     Fragment3DBiasedSamplingSelectsMipOffsetsAndComponents) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %u = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %v = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %w = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %bias = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
      %clamp = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 0)
      %c0 = insertelement <3 x float> poison, float %u, i32 0
      %c1 = insertelement <3 x float> %c0, float %v, i32 1
      %coord = insertelement <3 x float> %c1, float %w, i32 2
      %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 4) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_4t(i32 0)
      %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
      %r = call float @llvm.dx.resource.samplebias.f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, float %bias, <3 x i32> <i32 1, i32 -1, i32 1>)
      %rg = call <2 x float> @llvm.dx.resource.samplebias.clamp.v2f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, float %bias, <3 x i32> <i32 -1, i32 1, i32 -1>, float %clamp)
      %rgb = call <3 x float> @llvm.dx.resource.samplebias.v3f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, float %bias, <3 x i32> <i32 1, i32 -1, i32 1>)
      %base = call <4 x float> @llvm.dx.resource.samplebias.v4f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4) %t, target("dx.Sampler", 0) %s, <3 x float> %coord, float 0.0, <3 x i32> <i32 1, i32 -1, i32 1>)
      %g = extractelement <2 x float> %rg, i32 1
      %b = extractelement <3 x float> %rgb, i32 2
      %a = extractelement <4 x float> %base, i32 3
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %r, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %g, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float %b, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float %a, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 4) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_4t(i32)
    declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
    declare float @llvm.dx.resource.samplebias.f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4), target("dx.Sampler", 0), <3 x float>, float, <3 x i32>)
    declare <2 x float> @llvm.dx.resource.samplebias.clamp.v2f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4), target("dx.Sampler", 0), <3 x float>, float, <3 x i32>, float)
    declare <3 x float> @llvm.dx.resource.samplebias.v3f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4), target("dx.Sampler", 0), <3 x float>, float, <3 x i32>)
    declare <4 x float> @llvm.dx.resource.samplebias.v4f32.tdx.Texture_v4f32_0_0_0_4t.tdx.Sampler_0t.v3f32.v3i32(target("dx.Texture", <4 x float>, 0, 0, 0, 4), target("dx.Sampler", 0), <3 x float>, float, <3 x i32>)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  auto Color = [](unsigned Mip, unsigned X, unsigned Y, unsigned Z,
                  unsigned Component) {
    return float(10000 * Component + 1000 * Mip + 100 * Z + 10 * Y + X + 1);
  };
  std::vector<float> Texels(292);
  unsigned Offset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned Size = 4u >> Mip;
    for (unsigned Z = 0; Z < Size; ++Z)
      for (unsigned Y = 0; Y < Size; ++Y)
        for (unsigned X = 0; X < Size; ++X)
          for (unsigned C = 0; C < 4; ++C)
            Texels[Offset + ((Z * Size + Y) * Size + X) * 4 + C] =
                Color(Mip, X, Y, Z, C);
    Offset += Size * Size * Size * 4;
  }
  FemeImageSubresourceLayout Mips[] = {
      {0, 64, 256, 0}, {1024, 32, 64, 0}, {1152, 16, 16, 0}};
  FemeImageDescriptor Image{};
  Image.Data = Texels.data();
  Image.SizeInBytes = Texels.size() * sizeof(float);
  Image.Dimension = static_cast<uint32_t>(ImageDimension::Texture3D);
  Image.Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Image.Width = Image.Height = Image.Depth = 4;
  Image.ArrayLayers = Image.PlaneCount = Image.SampleCount = 1;
  Image.MipLevels = Image.MipLayoutCount = 3;
  Image.MipLayouts = Mips;
  Image.Flags = FEME_IMAGE_SAMPLED;
  FemeSamplerDescriptor Sampler{};
  Sampler.MaxLod = 2.0f;
  Sampler.AddressU = Sampler.AddressV = Sampler.AddressW =
      static_cast<uint32_t>(SamplerAddressMode::ClampToEdge);

  EntrySignature Sig;
  FemeStageElement InputElements[2]{};
  FemeStageElement OutputElements[3]{};
  for (unsigned ID = 0; ID < 3; ++ID) {
    auto Element = ID < 2 ? makeFloatInput(ID) : makeFloatOutput(ID);
    Element.ComponentCount = ID == 0 ? 3 : ID == 1 ? 2 : 4;
    Sig.Elements.push_back(Element);
    FemeStageElement &LayoutElement =
        ID < 2 ? InputElements[ID] : OutputElements[ID];
    LayoutElement.ElementID = ID;
    LayoutElement.ComponentCount = Element.ComponentCount;
    LayoutElement.RowCount = 1;
    LayoutElement.ComponentStride = 4;
    LayoutElement.InvocationStride = ID < 2 ? 20 : 16;
    LayoutElement.DataOffset = ID == 1 ? 12 : 0;
  }
  FemeStageLayout InputLayout{};
  InputLayout.Elements = InputElements;
  InputLayout.ElementCount = 2;
  FemeStageLayout OutputLayout{};
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 3;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_TRUE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (unsigned QuadCount : {1u, 3u})
      for (bool Vertical : {false, true})
        for (unsigned Axis = 0; Axis < 3; ++Axis) {
          SCOPED_TRACE(testing::Message()
                       << "wave=" << WaveSize << " quads=" << QuadCount
                       << " vertical=" << Vertical << " axis=" << Axis);
          std::vector<float> Inputs(20 * QuadCount);
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane)
            for (unsigned C = 0; C < 3; ++C)
              Inputs[Lane * 5 + C] =
                  C != Axis || (Lane & (Vertical ? 2 : 1)) ? 0.5f : 0.0f;
          std::vector<float> Outputs(16 * QuadCount + 2, -42.0f);
          std::vector<FemeFragmentInvocation> Invocations(QuadCount);
          std::vector<FemeFragmentResult> Results(QuadCount);
          for (auto &Invocation : Invocations) {
            Invocation.LiveMask = 0xf;
            Invocation.SideEffectMask = 0x5;
          }
          FragmentResources Resources;
          Resources.ImageHeap = ArrayRef<FemeImageDescriptor>(&Image, 1);
          Resources.SamplerHeap = ArrayRef<FemeSamplerDescriptor>(&Sampler, 1);
          Resources.InputLayout = &InputLayout;
          Resources.Inputs = Inputs.data();
          Resources.OutputLayout = &OutputLayout;
          Resources.Outputs = Outputs.data() + 1;
          Resources.Invocations = Invocations;
          Resources.Results = Results;
          auto Prepared = PreparedFragmentBatch::create(
              (*Stage)->getResourceInfo(), Resources);
          for (unsigned Repeat = 0; Repeat < 3; ++Repeat) {
            for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
              Inputs[Lane * 5 + 3] = float((Lane / 2 + Repeat) % 3) - 1.0f;
              Inputs[Lane * 5 + 4] = ((Lane / 2 + Repeat) & 1) ? 2.0f : 0.0f;
            }
            std::fill(Outputs.begin(), Outputs.end(), -42.0f);
            ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
            EXPECT_EQ(Outputs.front(), -42.0f);
            EXPECT_EQ(Outputs.back(), -42.0f);
            for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
              unsigned BiasedMip = unsigned(1.0f + Inputs[Lane * 5 + 3]);
              unsigned ClampedMip =
                  std::max(BiasedMip, unsigned(Inputs[Lane * 5 + 4]));
              for (unsigned Out = 0; Out < 4; ++Out) {
                unsigned Mip = Out == 3 ? 1 : Out == 1 ? ClampedMip : BiasedMip;
                int Size = 4 >> Mip;
                int Sign = Out == 1 ? -1 : 1;
                unsigned X = std::clamp(int(Inputs[Lane * 5] * Size) + Sign, 0,
                                        Size - 1);
                unsigned Y = std::clamp(int(Inputs[Lane * 5 + 1] * Size) - Sign,
                                        0, Size - 1);
                unsigned Z = std::clamp(int(Inputs[Lane * 5 + 2] * Size) + Sign,
                                        0, Size - 1);
                EXPECT_EQ(Outputs[1 + Lane * 4 + Out],
                          (Lane & 1) ? -42.0f : Color(Mip, X, Y, Z, Out));
              }
            }
            for (const auto &Result : Results) {
              EXPECT_EQ(Result.LiveMask, 0xfu);
              EXPECT_EQ(Result.SideEffectMask, 0x5u);
            }
          }
        }
  }
}

TEST(CompiledStageTest, Fragment1DImplicitSamplingSelectsLayerMipAndOffsets) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %u = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %layer = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %c0 = insertelement <2 x float> poison, float %u, i32 0
      %coord = insertelement <2 x float> %c0, float %layer, i32 1
      %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 1) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_1t(i32 0)
      %a = call target("dx.Texture", <4 x float>, 0, 0, 0, 6) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_6t(i32 1)
      %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
      %p = call <4 x float> @llvm.dx.resource.sample.v4f32.tdx.Texture_v4f32_0_0_0_1t.tdx.Sampler_0t.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 1) %t, target("dx.Sampler", 0) %s, float %u, i32 1)
      %n = call <2 x float> @llvm.dx.resource.sample.v2f32.tdx.Texture_v4f32_0_0_0_1t.tdx.Sampler_0t.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 1) %t, target("dx.Sampler", 0) %s, float %u, i32 -1)
      %ap = call <3 x float> @llvm.dx.resource.sample.v3f32.tdx.Texture_v4f32_0_0_0_6t.tdx.Sampler_0t.v2f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 6) %a, target("dx.Sampler", 0) %s, <2 x float> %coord, i32 1)
      %an = call float @llvm.dx.resource.sample.f32.tdx.Texture_v4f32_0_0_0_6t.tdx.Sampler_0t.v2f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 6) %a, target("dx.Sampler", 0) %s, <2 x float> %coord, i32 -1)
      %alpha = extractelement <4 x float> %p, i32 3
      %green = extractelement <2 x float> %n, i32 1
      %blue = extractelement <3 x float> %ap, i32 2
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %alpha, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %green, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %blue, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float %an, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 1) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_1t(i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 6) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_6t(i32)
    declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
    declare <4 x float> @llvm.dx.resource.sample.v4f32.tdx.Texture_v4f32_0_0_0_1t.tdx.Sampler_0t.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 1), target("dx.Sampler", 0), float, i32)
    declare <2 x float> @llvm.dx.resource.sample.v2f32.tdx.Texture_v4f32_0_0_0_1t.tdx.Sampler_0t.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 1), target("dx.Sampler", 0), float, i32)
    declare <3 x float> @llvm.dx.resource.sample.v3f32.tdx.Texture_v4f32_0_0_0_6t.tdx.Sampler_0t.v2f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 6), target("dx.Sampler", 0), <2 x float>, i32)
    declare float @llvm.dx.resource.sample.f32.tdx.Texture_v4f32_0_0_0_6t.tdx.Sampler_0t.v2f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 6), target("dx.Sampler", 0), <2 x float>, i32)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  auto Color = [](unsigned Layer, unsigned Mip, unsigned X, unsigned C) {
    return float(10000 * Layer + 1000 * C + 100 * Mip + X + 1);
  };
  std::vector<float> PlainTexels(28), ArrayTexels(56);
  unsigned Offset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned Size = 4u >> Mip;
    for (unsigned Layer = 0; Layer < 2; ++Layer)
      for (unsigned X = 0; X < Size; ++X)
        for (unsigned C = 0; C < 4; ++C) {
          ArrayTexels[Offset * 2 + (Layer * Size + X) * 4 + C] =
              Color(Layer, Mip, X, C);
          if (!Layer)
            PlainTexels[Offset + X * 4 + C] = Color(0, Mip, X, C);
        }
    Offset += Size * 4;
  }
  FemeImageSubresourceLayout PlainMips[] = {
      {0, 64, 64, 0}, {64, 32, 32, 0}, {96, 16, 16, 0}};
  FemeImageSubresourceLayout ArrayMips[] = {
      {0, 64, 64, 0}, {128, 32, 32, 0}, {192, 16, 16, 0}};
  FemeImageDescriptor Images[2]{};
  Images[0].Data = PlainTexels.data();
  Images[0].SizeInBytes = PlainTexels.size() * sizeof(float);
  Images[0].Dimension = static_cast<uint32_t>(ImageDimension::Texture1D);
  Images[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Images[0].Width = 4;
  Images[0].Height = Images[0].Depth = Images[0].ArrayLayers =
      Images[0].PlaneCount = Images[0].SampleCount = 1;
  Images[0].MipLevels = Images[0].MipLayoutCount = 3;
  Images[0].MipLayouts = PlainMips;
  Images[0].Flags = FEME_IMAGE_SAMPLED;
  Images[1] = Images[0];
  Images[1].Data = ArrayTexels.data();
  Images[1].SizeInBytes = ArrayTexels.size() * sizeof(float);
  Images[1].Dimension = static_cast<uint32_t>(ImageDimension::Texture1DArray);
  Images[1].ArrayLayers = 2;
  Images[1].MipLayouts = ArrayMips;
  FemeSamplerDescriptor Sampler{};
  Sampler.MaxLod = 2.0f;
  Sampler.AddressU = static_cast<uint32_t>(SamplerAddressMode::ClampToEdge);
  EntrySignature Sig;
  auto Input = makeFloatInput(0);
  auto Output = makeFloatOutput(1);
  Input.ComponentCount = 2;
  Output.ComponentCount = 4;
  Sig.Elements.push_back(Input);
  Sig.Elements.push_back(Output);
  FemeStageElement InputElement{}, OutputElements[2]{};
  InputElement.ElementID = 0;
  InputElement.ComponentCount = 2;
  InputElement.RowCount = 1;
  InputElement.ComponentStride = 4;
  InputElement.InvocationStride = 8;
  OutputElements[1] = InputElement;
  OutputElements[1].ElementID = 1;
  OutputElements[1].ComponentCount = 4;
  OutputElements[1].InvocationStride = 16;
  FemeStageLayout InputLayout{}, OutputLayout{};
  InputLayout.Elements = &InputElement;
  InputLayout.ElementCount = 1;
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 2;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_TRUE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (unsigned QuadCount : {1u, 3u})
      for (bool Vertical : {false, true})
        for (bool Negative : {false, true})
          for (unsigned Mip : {0u, 1u, 2u}) {
            SCOPED_TRACE(testing::Message()
                         << "wave=" << WaveSize << " quads=" << QuadCount
                         << " vertical=" << Vertical << " negative=" << Negative
                         << " mip=" << Mip);
            std::vector<float> Inputs(8 * QuadCount);
            std::vector<float> Outputs(16 * QuadCount + 2, -42.0f);
            std::vector<FemeFragmentInvocation> Invocations(QuadCount);
            std::vector<FemeFragmentResult> Results(QuadCount);
            for (auto &Invocation : Invocations) {
              Invocation.LiveMask = 0xf;
              Invocation.SideEffectMask = 0x5;
            }
            FragmentResources Resources;
            Resources.ImageHeap = Images;
            Resources.SamplerHeap =
                ArrayRef<FemeSamplerDescriptor>(&Sampler, 1);
            Resources.InputLayout = &InputLayout;
            Resources.Inputs = Inputs.data();
            Resources.OutputLayout = &OutputLayout;
            Resources.Outputs = Outputs.data() + 1;
            Resources.Invocations = Invocations;
            Resources.Results = Results;
            auto Prepared = PreparedFragmentBatch::create(
                (*Stage)->getResourceInfo(), Resources);
            for (unsigned Repeat = 0; Repeat < 3; ++Repeat) {
              float Gradient = (Negative ? -0.25f : 0.25f) * float(1u << Mip);
              for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
                Inputs[Lane * 2] =
                    (Repeat & 1 ? 0.625f : 0.125f) +
                    (Lane & (Vertical ? 2 : 1) ? Gradient : 0.0f);
                Inputs[Lane * 2 + 1] = float((Lane ^ (Lane >> 1) ^ Repeat) & 1);
              }
              std::fill(Outputs.begin(), Outputs.end(), -42.0f);
              ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared),
                                Succeeded());
              EXPECT_EQ(Outputs.front(), -42.0f);
              EXPECT_EQ(Outputs.back(), -42.0f);
              for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane)
                for (unsigned Out = 0; Out < 4; ++Out) {
                  int Size = 4 >> Mip;
                  int X = std::clamp(int(std::floor(Inputs[Lane * 2] * Size)) +
                                         (Out & 1 ? -1 : 1),
                                     0, Size - 1);
                  unsigned Layer =
                      Out >= 2 ? unsigned(Inputs[Lane * 2 + 1]) : 0;
                  unsigned C = Out == 0 ? 3 : Out == 1 ? 1 : Out == 2 ? 2 : 0;
                  EXPECT_EQ(Outputs[1 + Lane * 4 + Out],
                            Lane & 1 ? -42.0f : Color(Layer, Mip, X, C));
                }
              for (const auto &Result : Results) {
                EXPECT_EQ(Result.LiveMask, 0xfu);
                EXPECT_EQ(Result.SideEffectMask, 0x5u);
              }
            }
          }
  }
}

TEST(CompiledStageTest,
     Fragment1DExplicitLodSelectsLayerMipOffsetsAndComponents) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %u = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %layer = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %lod = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %c0 = insertelement <2 x float> poison, float %u, i32 0
      %coord = insertelement <2 x float> %c0, float %layer, i32 1
      %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 1) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_1t(i32 0)
      %a = call target("dx.Texture", <4 x float>, 0, 0, 0, 6) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_6t(i32 1)
      %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
      %p = call <4 x float> @llvm.dx.resource.samplelevel.v4f32.tdx.Texture_v4f32_0_0_0_1t.tdx.Sampler_0t.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 1) %t, target("dx.Sampler", 0) %s, float %u, float %lod, i32 1)
      %n = call <2 x float> @llvm.dx.resource.samplelevel.v2f32.tdx.Texture_v4f32_0_0_0_1t.tdx.Sampler_0t.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 1) %t, target("dx.Sampler", 0) %s, float %u, float %lod, i32 -1)
      %ap = call <3 x float> @llvm.dx.resource.samplelevel.v3f32.tdx.Texture_v4f32_0_0_0_6t.tdx.Sampler_0t.v2f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 6) %a, target("dx.Sampler", 0) %s, <2 x float> %coord, float %lod, i32 1)
      %an = call float @llvm.dx.resource.samplelevel.f32.tdx.Texture_v4f32_0_0_0_6t.tdx.Sampler_0t.v2f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 6) %a, target("dx.Sampler", 0) %s, <2 x float> %coord, float %lod, i32 -1)
      %alpha = extractelement <4 x float> %p, i32 3
      %green = extractelement <2 x float> %n, i32 1
      %blue = extractelement <3 x float> %ap, i32 2
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %alpha, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %green, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %blue, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float %an, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 1) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_1t(i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 6) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_6t(i32)
    declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
    declare <4 x float> @llvm.dx.resource.samplelevel.v4f32.tdx.Texture_v4f32_0_0_0_1t.tdx.Sampler_0t.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 1), target("dx.Sampler", 0), float, float, i32)
    declare <2 x float> @llvm.dx.resource.samplelevel.v2f32.tdx.Texture_v4f32_0_0_0_1t.tdx.Sampler_0t.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 1), target("dx.Sampler", 0), float, float, i32)
    declare <3 x float> @llvm.dx.resource.samplelevel.v3f32.tdx.Texture_v4f32_0_0_0_6t.tdx.Sampler_0t.v2f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 6), target("dx.Sampler", 0), <2 x float>, float, i32)
    declare float @llvm.dx.resource.samplelevel.f32.tdx.Texture_v4f32_0_0_0_6t.tdx.Sampler_0t.v2f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 6), target("dx.Sampler", 0), <2 x float>, float, i32)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  auto Color = [](unsigned Layer, unsigned Mip, unsigned X, unsigned C) {
    return float(10000 * Layer + 1000 * C + 100 * Mip + X + 1);
  };
  std::vector<float> PlainTexels(28), ArrayTexels(56);
  unsigned Offset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned Size = 4u >> Mip;
    for (unsigned Layer = 0; Layer < 2; ++Layer)
      for (unsigned X = 0; X < Size; ++X)
        for (unsigned C = 0; C < 4; ++C) {
          ArrayTexels[Offset * 2 + (Layer * Size + X) * 4 + C] =
              Color(Layer, Mip, X, C);
          if (!Layer)
            PlainTexels[Offset + X * 4 + C] = Color(0, Mip, X, C);
        }
    Offset += Size * 4;
  }
  FemeImageSubresourceLayout PlainMips[] = {
      {0, 64, 64, 0}, {64, 32, 32, 0}, {96, 16, 16, 0}};
  FemeImageSubresourceLayout ArrayMips[] = {
      {0, 64, 64, 0}, {128, 32, 32, 0}, {192, 16, 16, 0}};
  FemeImageDescriptor Images[2]{};
  Images[0].Data = PlainTexels.data();
  Images[0].SizeInBytes = PlainTexels.size() * sizeof(float);
  Images[0].Dimension = static_cast<uint32_t>(ImageDimension::Texture1D);
  Images[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Images[0].Width = 4;
  Images[0].Height = Images[0].Depth = Images[0].ArrayLayers =
      Images[0].PlaneCount = Images[0].SampleCount = 1;
  Images[0].MipLevels = Images[0].MipLayoutCount = 3;
  Images[0].MipLayouts = PlainMips;
  Images[0].Flags = FEME_IMAGE_SAMPLED;
  Images[1] = Images[0];
  Images[1].Data = ArrayTexels.data();
  Images[1].SizeInBytes = ArrayTexels.size() * sizeof(float);
  Images[1].Dimension = static_cast<uint32_t>(ImageDimension::Texture1DArray);
  Images[1].ArrayLayers = 2;
  Images[1].MipLayouts = ArrayMips;
  FemeSamplerDescriptor Sampler{};
  Sampler.MaxLod = 2.0f;
  Sampler.AddressU = static_cast<uint32_t>(SamplerAddressMode::ClampToEdge);
  EntrySignature Sig;
  auto Input = makeFloatInput(0);
  auto Output = makeFloatOutput(1);
  Input.ComponentCount = Output.ComponentCount = 4;
  Sig.Elements.push_back(Input);
  Sig.Elements.push_back(Output);
  FemeStageElement InputElement{}, OutputElements[2]{};
  InputElement.ElementID = 0;
  InputElement.ComponentCount = 4;
  InputElement.RowCount = 1;
  InputElement.ComponentStride = 4;
  InputElement.InvocationStride = 16;
  OutputElements[1] = InputElement;
  OutputElements[1].ElementID = 1;
  FemeStageLayout InputLayout{}, OutputLayout{};
  InputLayout.Elements = &InputElement;
  InputLayout.ElementCount = 1;
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 2;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_TRUE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (unsigned QuadCount : {1u, 3u}) {
      SCOPED_TRACE(testing::Message()
                   << "wave=" << WaveSize << " quads=" << QuadCount);
      std::vector<float> Inputs(16 * QuadCount);
      std::vector<float> Outputs(16 * QuadCount + 2, -42.0f);
      std::vector<FemeFragmentInvocation> Invocations(QuadCount);
      std::vector<FemeFragmentResult> Results(QuadCount);
      for (auto &Invocation : Invocations) {
        Invocation.LiveMask = 0xf;
        Invocation.SideEffectMask = 0x5;
      }
      FragmentResources Resources;
      Resources.ImageHeap = Images;
      Resources.SamplerHeap = ArrayRef<FemeSamplerDescriptor>(&Sampler, 1);
      Resources.InputLayout = &InputLayout;
      Resources.Inputs = Inputs.data();
      Resources.OutputLayout = &OutputLayout;
      Resources.Outputs = Outputs.data() + 1;
      Resources.Invocations = Invocations;
      Resources.Results = Results;
      auto Prepared =
          PreparedFragmentBatch::create((*Stage)->getResourceInfo(), Resources);
      for (unsigned Repeat = 0; Repeat < 3; ++Repeat) {
        for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
          Inputs[Lane * 4] = Repeat & 1 ? 0.625f : 0.125f;
          Inputs[Lane * 4 + 1] = float(((Lane >> 1) ^ Repeat) & 1);
          Inputs[Lane * 4 + 2] = float((Lane / 2 + Repeat) % 3);
        }
        std::fill(Outputs.begin(), Outputs.end(), -42.0f);
        ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
        EXPECT_EQ(Outputs.front(), -42.0f);
        EXPECT_EQ(Outputs.back(), -42.0f);
        for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane)
          for (unsigned Out = 0; Out < 4; ++Out) {
            unsigned Mip = unsigned(Inputs[Lane * 4 + 2]);
            int Size = 4 >> Mip;
            unsigned X = std::clamp(
                int(Inputs[Lane * 4] * Size) + (Out & 1 ? -1 : 1), 0, Size - 1);
            unsigned Layer = Out >= 2 ? unsigned(Inputs[Lane * 4 + 1]) : 0;
            unsigned C = Out == 0 ? 3 : Out == 1 ? 1 : Out == 2 ? 2 : 0;
            EXPECT_EQ(Outputs[1 + Lane * 4 + Out],
                      Lane & 1 ? -42.0f : Color(Layer, Mip, X, C));
          }
        for (const auto &Result : Results) {
          EXPECT_EQ(Result.LiveMask, 0xfu);
          EXPECT_EQ(Result.SideEffectMask, 0x5u);
        }
      }
    }
  }
}

TEST(CompiledStageTest, Compute1DExplicitLodSelectsLayersAndSamplerClamps) {
  constexpr char IR[] = R"(
    define void @main() #0 {
      %t = call target("dx.Texture", float, 0, 0, 0, 1) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_1t(i32 0)
      %a = call target("dx.Texture", float, 0, 0, 0, 6) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_6t(i32 1)
      %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
      %out = call target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32 0)
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %bit = and i32 %tid, 1
      %odd = icmp ne i32 %bit, 0
      %lod = select i1 %odd, float 3.0, float -1.0
      %shift = lshr i32 %tid, 1
      %layeri = and i32 %shift, 1
      %layer = uitofp i32 %layeri to float
      %coord = insertelement <2 x float> <float 0.5, float poison>, float %layer, i32 1
      %p = call float @llvm.dx.resource.samplelevel.f32.tdx.Texture_f32_0_0_0_1t.tdx.Sampler_0t.f32.i32(target("dx.Texture", float, 0, 0, 0, 1) %t, target("dx.Sampler", 0) %s, float 0.5, float %lod, i32 1)
      %ap = call float @llvm.dx.resource.samplelevel.f32.tdx.Texture_f32_0_0_0_6t.tdx.Sampler_0t.v2f32.i32(target("dx.Texture", float, 0, 0, 0, 6) %a, target("dx.Sampler", 0) %s, <2 x float> %coord, float %lod, i32 -1)
      %pi = fptoui float %p to i32
      %api = fptoui float %ap to i32
      %base0 = mul i32 %tid, 8
      %base = add i32 %base0, 4
      %last = add i32 %base, 4
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %base, i32 poison, i32 %pi)
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %last, i32 poison, i32 %api)
      ret void
    }
    declare target("dx.Texture", float, 0, 0, 0, 1) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_1t(i32)
    declare target("dx.Texture", float, 0, 0, 0, 6) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_6t(i32)
    declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
    declare target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32)
    declare float @llvm.dx.resource.samplelevel.f32.tdx.Texture_f32_0_0_0_1t.tdx.Sampler_0t.f32.i32(target("dx.Texture", float, 0, 0, 0, 1), target("dx.Sampler", 0), float, float, i32)
    declare float @llvm.dx.resource.samplelevel.f32.tdx.Texture_f32_0_0_0_6t.tdx.Sampler_0t.v2f32.i32(target("dx.Texture", float, 0, 0, 0, 6), target("dx.Sampler", 0), <2 x float>, float, i32)
    declare void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="5,1,1" }
  )";
  float PlainTexels[] = {1, 1, 1, 1, 11, 11, 21};
  float ArrayTexels[] = {1,   1,  1,  1,   101, 101, 101,
                         101, 11, 11, 111, 111, 21,  121};
  FemeImageSubresourceLayout PlainMips[] = {
      {0, 16, 16, 0}, {16, 8, 8, 0}, {24, 4, 4, 0}};
  FemeImageSubresourceLayout ArrayMips[] = {
      {0, 16, 16, 0}, {32, 8, 8, 0}, {48, 4, 4, 0}};
  FemeImageDescriptor Images[2]{};
  Images[0].Data = PlainTexels;
  Images[0].SizeInBytes = sizeof(PlainTexels);
  Images[0].Dimension = static_cast<uint32_t>(ImageDimension::Texture1D);
  Images[0].Format = static_cast<uint32_t>(ResourceFormat::R32_FLOAT);
  Images[0].Width = 4;
  Images[0].Height = Images[0].Depth = Images[0].ArrayLayers =
      Images[0].PlaneCount = Images[0].SampleCount = 1;
  Images[0].MipLevels = Images[0].MipLayoutCount = 3;
  Images[0].MipLayouts = PlainMips;
  Images[0].Flags = FEME_IMAGE_SAMPLED;
  Images[1] = Images[0];
  Images[1].Data = ArrayTexels;
  Images[1].SizeInBytes = sizeof(ArrayTexels);
  Images[1].Dimension = static_cast<uint32_t>(ImageDimension::Texture1DArray);
  Images[1].ArrayLayers = 2;
  Images[1].MipLayouts = ArrayMips;
  FemeSamplerDescriptor Sampler{};
  Sampler.MaxLod = 2.0f;
  Sampler.AddressU = static_cast<uint32_t>(SamplerAddressMode::ClampToEdge);
  for (bool Reference : {false, true})
    for (unsigned WaveSize : {4u, 8u}) {
      Context Ctx;
      SMDiagnostic Err;
      auto M = parseAssemblyString(IR, Err, Ctx.getLLVMContext());
      ASSERT_TRUE(M) << Err.getMessage().str();
      JITOptions Opts;
      Opts.WaveSize = WaveSize;
      Opts.Reference = Reference;
      auto Stage = CompiledStage::create(
          Ctx, feme::Module::fromLLVMIR(std::move(M)), Opts);
      ASSERT_THAT_EXPECTED(Stage, Succeeded());
      EXPECT_TRUE((*Stage)->getResourceInfo().UsesSamplerHeap);
      std::vector<uint32_t> Buffer(12, 42);
      FemeDescriptor Desc{};
      Desc.Data = Buffer.data();
      Desc.SizeInBytes = Buffer.size() * sizeof(uint32_t);
      Desc.Kind = static_cast<uint32_t>(ResourceKind::Raw);
      Desc.Flags = FEME_DESCRIPTOR_UAV;
      DispatchResources Resources;
      Resources.ResourceHeap = ArrayRef<FemeDescriptor>(&Desc, 1);
      Resources.ImageHeap = Images;
      Resources.SamplerHeap = ArrayRef<FemeSamplerDescriptor>(&Sampler, 1);
      for (unsigned MinMip : {0u, 1u}) {
        Sampler.MinLod = float(MinMip);
        auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                                 Resources, {1, 1, 1});
        for (unsigned Repeat = 0; Repeat < 3; ++Repeat) {
          SCOPED_TRACE(testing::Message()
                       << "reference=" << Reference << " wave=" << WaveSize
                       << " min mip=" << MinMip << " repeat=" << Repeat);
          std::fill(Buffer.begin(), Buffer.end(), 42);
          ASSERT_THAT_ERROR((*Stage)->invokeGroup(Prepared, {0, 0, 0}, {}),
                            Succeeded());
          EXPECT_EQ(Buffer.front(), 42u);
          EXPECT_EQ(Buffer.back(), 42u);
          for (unsigned Lane = 0; Lane < 5; ++Lane) {
            unsigned Value = (Lane & 1 ? 20u : 10u * MinMip) + 1;
            EXPECT_EQ(Buffer[1 + Lane * 2], Value);
            EXPECT_EQ(Buffer[2 + Lane * 2], 100 * ((Lane >> 1) & 1) + Value);
          }
        }
      }
    }
}

TEST(CompiledStageTest, Fragment1DExplicitGradientsSelectLayerMipAndOffsets) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %u = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %layer = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %dx = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %dy = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 3, i32 0)
      %clamp = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
      %c0 = insertelement <2 x float> poison, float %u, i32 0
      %coord = insertelement <2 x float> %c0, float %layer, i32 1
      %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 1) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_1t(i32 0)
      %a = call target("dx.Texture", <4 x float>, 0, 0, 0, 6) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_6t(i32 1)
      %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
      %p = call <4 x float> @llvm.dx.resource.samplegrad.v4f32.tdx.Texture_v4f32_0_0_0_1t.tdx.Sampler_0t.f32.f32.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 1) %t, target("dx.Sampler", 0) %s, float %u, float %dx, float %dy, i32 1)
      %pc = call <2 x float> @llvm.dx.resource.samplegrad.clamp.v2f32.tdx.Texture_v4f32_0_0_0_1t.tdx.Sampler_0t.f32.f32.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 1) %t, target("dx.Sampler", 0) %s, float %u, float %dx, float %dy, i32 -1, float %clamp)
      %ap = call <3 x float> @llvm.dx.resource.samplegrad.v3f32.tdx.Texture_v4f32_0_0_0_6t.tdx.Sampler_0t.v2f32.f32.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 6) %a, target("dx.Sampler", 0) %s, <2 x float> %coord, float %dx, float %dy, i32 1)
      %ac = call float @llvm.dx.resource.samplegrad.clamp.f32.tdx.Texture_v4f32_0_0_0_6t.tdx.Sampler_0t.v2f32.f32.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 6) %a, target("dx.Sampler", 0) %s, <2 x float> %coord, float %dx, float %dy, i32 -1, float %clamp)
      %alpha = extractelement <4 x float> %p, i32 3
      %green = extractelement <2 x float> %pc, i32 1
      %blue = extractelement <3 x float> %ap, i32 2
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %alpha, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %green, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float %blue, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float %ac, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 1) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_1t(i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 6) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_6t(i32)
    declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
    declare <4 x float> @llvm.dx.resource.samplegrad.v4f32.tdx.Texture_v4f32_0_0_0_1t.tdx.Sampler_0t.f32.f32.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 1), target("dx.Sampler", 0), float, float, float, i32)
    declare <2 x float> @llvm.dx.resource.samplegrad.clamp.v2f32.tdx.Texture_v4f32_0_0_0_1t.tdx.Sampler_0t.f32.f32.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 1), target("dx.Sampler", 0), float, float, float, i32, float)
    declare <3 x float> @llvm.dx.resource.samplegrad.v3f32.tdx.Texture_v4f32_0_0_0_6t.tdx.Sampler_0t.v2f32.f32.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 6), target("dx.Sampler", 0), <2 x float>, float, float, i32)
    declare float @llvm.dx.resource.samplegrad.clamp.f32.tdx.Texture_v4f32_0_0_0_6t.tdx.Sampler_0t.v2f32.f32.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 6), target("dx.Sampler", 0), <2 x float>, float, float, i32, float)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  auto Color = [](unsigned Layer, unsigned Mip, unsigned X, unsigned C) {
    return float(10000 * Layer + 1000 * C + 100 * Mip + X + 1);
  };
  std::vector<float> PlainTexels(28), ArrayTexels(56);
  unsigned Offset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned Size = 4u >> Mip;
    for (unsigned Layer = 0; Layer < 2; ++Layer)
      for (unsigned X = 0; X < Size; ++X)
        for (unsigned C = 0; C < 4; ++C) {
          ArrayTexels[Offset * 2 + (Layer * Size + X) * 4 + C] =
              Color(Layer, Mip, X, C);
          if (!Layer)
            PlainTexels[Offset + X * 4 + C] = Color(0, Mip, X, C);
        }
    Offset += Size * 4;
  }
  FemeImageSubresourceLayout PlainMips[] = {
      {0, 64, 64, 0}, {64, 32, 32, 0}, {96, 16, 16, 0}};
  FemeImageSubresourceLayout ArrayMips[] = {
      {0, 64, 64, 0}, {128, 32, 32, 0}, {192, 16, 16, 0}};
  FemeImageDescriptor Images[2]{};
  Images[0].Data = PlainTexels.data();
  Images[0].SizeInBytes = PlainTexels.size() * sizeof(float);
  Images[0].Dimension = static_cast<uint32_t>(ImageDimension::Texture1D);
  Images[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Images[0].Width = 4;
  Images[0].Height = Images[0].Depth = Images[0].ArrayLayers =
      Images[0].PlaneCount = Images[0].SampleCount = 1;
  Images[0].MipLevels = Images[0].MipLayoutCount = 3;
  Images[0].MipLayouts = PlainMips;
  Images[0].Flags = FEME_IMAGE_SAMPLED;
  Images[1] = Images[0];
  Images[1].Data = ArrayTexels.data();
  Images[1].SizeInBytes = ArrayTexels.size() * sizeof(float);
  Images[1].Dimension = static_cast<uint32_t>(ImageDimension::Texture1DArray);
  Images[1].ArrayLayers = 2;
  Images[1].MipLayouts = ArrayMips;
  FemeSamplerDescriptor Sampler{};
  Sampler.MaxLod = 2.0f;
  Sampler.AddressU = static_cast<uint32_t>(SamplerAddressMode::ClampToEdge);

  EntrySignature Sig;
  FemeStageElement InputElements[2]{}, OutputElements[3]{};
  for (unsigned ID = 0; ID < 3; ++ID) {
    auto Element = ID < 2 ? makeFloatInput(ID) : makeFloatOutput(ID);
    Element.ComponentCount = ID == 1 ? 1 : 4;
    Sig.Elements.push_back(Element);
    auto &Layout = ID < 2 ? InputElements[ID] : OutputElements[ID];
    Layout.ElementID = ID;
    Layout.ComponentCount = Element.ComponentCount;
    Layout.RowCount = 1;
    Layout.ComponentStride = 4;
    Layout.InvocationStride = ID < 2 ? 20 : 16;
    Layout.DataOffset = ID == 1 ? 16 : 0;
  }
  FemeStageLayout InputLayout{}, OutputLayout{};
  InputLayout.Elements = InputElements;
  InputLayout.ElementCount = 2;
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 3;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_TRUE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (unsigned QuadCount : {1u, 3u})
      for (unsigned Axis = 0; Axis < 2; ++Axis) {
        SCOPED_TRACE(testing::Message()
                     << "wave=" << WaveSize << " quads=" << QuadCount
                     << " gradient axis=" << Axis);
        std::vector<float> Inputs(20 * QuadCount);
        std::vector<float> Outputs(16 * QuadCount + 2, -42.0f);
        std::vector<FemeFragmentInvocation> Invocations(QuadCount);
        std::vector<FemeFragmentResult> Results(QuadCount);
        for (auto &Invocation : Invocations) {
          Invocation.LiveMask = 0xf;
          Invocation.SideEffectMask = 0x5;
        }
        FragmentResources Resources;
        Resources.ImageHeap = Images;
        Resources.SamplerHeap = ArrayRef<FemeSamplerDescriptor>(&Sampler, 1);
        Resources.InputLayout = &InputLayout;
        Resources.Inputs = Inputs.data();
        Resources.OutputLayout = &OutputLayout;
        Resources.Outputs = Outputs.data() + 1;
        Resources.Invocations = Invocations;
        Resources.Results = Results;
        auto Prepared = PreparedFragmentBatch::create(
            (*Stage)->getResourceInfo(), Resources);
        for (unsigned Repeat = 0; Repeat < 3; ++Repeat) {
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
            unsigned Mip = (Lane / 2 + Repeat) % 3;
            Inputs[Lane * 5] = Repeat & 1 ? 0.625f : 0.125f;
            Inputs[Lane * 5 + 1] = float((Lane ^ (Lane >> 1) ^ Repeat) & 1);
            Inputs[Lane * 5 + 2 + Axis] =
                (Axis ? -0.25f : 0.25f) * float(1u << Mip);
            Inputs[Lane * 5 + 4] = ((Lane / 2 + Repeat) & 1) ? 2.0f : 0.0f;
          }
          std::fill(Outputs.begin(), Outputs.end(), -42.0f);
          ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
          EXPECT_EQ(Outputs.front(), -42.0f);
          EXPECT_EQ(Outputs.back(), -42.0f);
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane)
            for (unsigned Out = 0; Out < 4; ++Out) {
              unsigned Mip = (Lane / 2 + Repeat) % 3;
              if (Out & 1)
                Mip = std::max(Mip, unsigned(Inputs[Lane * 5 + 4]));
              int Size = 4 >> Mip;
              unsigned X =
                  std::clamp(int(Inputs[Lane * 5] * Size) + (Out & 1 ? -1 : 1),
                             0, Size - 1);
              unsigned Layer = Out >= 2 ? unsigned(Inputs[Lane * 5 + 1]) : 0;
              unsigned C = Out == 0 ? 3 : Out == 1 ? 1 : Out == 2 ? 2 : 0;
              EXPECT_EQ(Outputs[1 + Lane * 4 + Out],
                        Lane & 1 ? -42.0f : Color(Layer, Mip, X, C));
            }
          for (const auto &Result : Results) {
            EXPECT_EQ(Result.LiveMask, 0xfu);
            EXPECT_EQ(Result.SideEffectMask, 0x5u);
          }
        }
      }
  }
}

TEST(CompiledStageTest, Compute1DExplicitGradientsSelectLayerMipAndClamp) {
  constexpr char IR[] = R"(
    define void @main() #0 {
      %t = call target("dx.Texture", float, 0, 0, 0, 1) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_1t(i32 0)
      %a = call target("dx.Texture", float, 0, 0, 0, 6) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_6t(i32 1)
      %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
      %out = call target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32 0)
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %bit = and i32 %tid, 1
      %odd = icmp ne i32 %bit, 0
      %g = select i1 %odd, float 1.0, float 0.25
      %clamp = select i1 %odd, float 0.0, float 2.0
      %shift = lshr i32 %tid, 1
      %layeri = and i32 %shift, 1
      %layer = uitofp i32 %layeri to float
      %coord = insertelement <2 x float> <float 0.5, float poison>, float %layer, i32 1
      %p = call float @llvm.dx.resource.samplegrad.f32.tdx.Texture_f32_0_0_0_1t.tdx.Sampler_0t.f32.f32.f32.i32(target("dx.Texture", float, 0, 0, 0, 1) %t, target("dx.Sampler", 0) %s, float 0.5, float %g, float 0.0, i32 1)
      %ac = call float @llvm.dx.resource.samplegrad.clamp.f32.tdx.Texture_f32_0_0_0_6t.tdx.Sampler_0t.v2f32.f32.f32.i32(target("dx.Texture", float, 0, 0, 0, 6) %a, target("dx.Sampler", 0) %s, <2 x float> %coord, float %g, float 0.0, i32 -1, float %clamp)
      %pi = fptoui float %p to i32
      %aci = fptoui float %ac to i32
      %base0 = mul i32 %tid, 8
      %base = add i32 %base0, 4
      %last = add i32 %base, 4
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %base, i32 poison, i32 %pi)
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %last, i32 poison, i32 %aci)
      ret void
    }
    declare target("dx.Texture", float, 0, 0, 0, 1) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_1t(i32)
    declare target("dx.Texture", float, 0, 0, 0, 6) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_6t(i32)
    declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
    declare target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32)
    declare float @llvm.dx.resource.samplegrad.f32.tdx.Texture_f32_0_0_0_1t.tdx.Sampler_0t.f32.f32.f32.i32(target("dx.Texture", float, 0, 0, 0, 1), target("dx.Sampler", 0), float, float, float, i32)
    declare float @llvm.dx.resource.samplegrad.clamp.f32.tdx.Texture_f32_0_0_0_6t.tdx.Sampler_0t.v2f32.f32.f32.i32(target("dx.Texture", float, 0, 0, 0, 6), target("dx.Sampler", 0), <2 x float>, float, float, i32, float)
    declare void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="5,1,1" }
  )";
  float PlainTexels[] = {1, 1, 1, 1, 11, 11, 21};
  float ArrayTexels[] = {1,   1,  1,  1,   101, 101, 101,
                         101, 11, 11, 111, 111, 21,  121};
  FemeImageSubresourceLayout PlainMips[] = {
      {0, 16, 16, 0}, {16, 8, 8, 0}, {24, 4, 4, 0}};
  FemeImageSubresourceLayout ArrayMips[] = {
      {0, 16, 16, 0}, {32, 8, 8, 0}, {48, 4, 4, 0}};
  FemeImageDescriptor Images[2]{};
  Images[0].Data = PlainTexels;
  Images[0].SizeInBytes = sizeof(PlainTexels);
  Images[0].Dimension = static_cast<uint32_t>(ImageDimension::Texture1D);
  Images[0].Format = static_cast<uint32_t>(ResourceFormat::R32_FLOAT);
  Images[0].Width = 4;
  Images[0].Height = Images[0].Depth = Images[0].ArrayLayers =
      Images[0].PlaneCount = Images[0].SampleCount = 1;
  Images[0].MipLevels = Images[0].MipLayoutCount = 3;
  Images[0].MipLayouts = PlainMips;
  Images[0].Flags = FEME_IMAGE_SAMPLED;
  Images[1] = Images[0];
  Images[1].Data = ArrayTexels;
  Images[1].SizeInBytes = sizeof(ArrayTexels);
  Images[1].Dimension = static_cast<uint32_t>(ImageDimension::Texture1DArray);
  Images[1].ArrayLayers = 2;
  Images[1].MipLayouts = ArrayMips;
  FemeSamplerDescriptor Sampler{};
  Sampler.MaxLod = 2.0f;
  Sampler.AddressU = static_cast<uint32_t>(SamplerAddressMode::ClampToEdge);
  for (bool Reference : {false, true})
    for (unsigned WaveSize : {4u, 8u}) {
      SCOPED_TRACE(testing::Message()
                   << "reference=" << Reference << " wave=" << WaveSize);
      Context Ctx;
      SMDiagnostic Err;
      auto M = parseAssemblyString(IR, Err, Ctx.getLLVMContext());
      ASSERT_TRUE(M) << Err.getMessage().str();
      JITOptions Opts;
      Opts.WaveSize = WaveSize;
      Opts.Reference = Reference;
      auto Stage = CompiledStage::create(
          Ctx, feme::Module::fromLLVMIR(std::move(M)), Opts);
      ASSERT_THAT_EXPECTED(Stage, Succeeded());
      EXPECT_TRUE((*Stage)->getResourceInfo().UsesSamplerHeap);
      std::vector<uint32_t> Buffer(12, 42);
      FemeDescriptor Desc{};
      Desc.Data = Buffer.data();
      Desc.SizeInBytes = Buffer.size() * sizeof(uint32_t);
      Desc.Kind = static_cast<uint32_t>(ResourceKind::Raw);
      Desc.Flags = FEME_DESCRIPTOR_UAV;
      DispatchResources Resources;
      Resources.ResourceHeap = ArrayRef<FemeDescriptor>(&Desc, 1);
      Resources.ImageHeap = Images;
      Resources.SamplerHeap = ArrayRef<FemeSamplerDescriptor>(&Sampler, 1);
      auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                               Resources, {1, 1, 1});
      for (unsigned Repeat = 0; Repeat < 3; ++Repeat) {
        std::fill(Buffer.begin(), Buffer.end(), 42);
        ASSERT_THAT_ERROR((*Stage)->invokeGroup(Prepared, {0, 0, 0}, {}),
                          Succeeded());
        EXPECT_EQ(Buffer.front(), 42u);
        EXPECT_EQ(Buffer.back(), 42u);
        for (unsigned Lane = 0; Lane < 5; ++Lane) {
          EXPECT_EQ(Buffer[1 + Lane * 2], Lane & 1 ? 21u : 1u);
          EXPECT_EQ(Buffer[2 + Lane * 2], 100 * ((Lane >> 1) & 1) + 21u);
        }
      }
    }
}

TEST(CompiledStageTest, Fragment1DBiasedSamplingSelectsLayerMipAndOffsets) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %u = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %layer = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %bias = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %clamp = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 3, i32 0)
      %c0 = insertelement <2 x float> poison, float %u, i32 0
      %coord = insertelement <2 x float> %c0, float %layer, i32 1
      %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 1) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_1t(i32 0)
      %a = call target("dx.Texture", <4 x float>, 0, 0, 0, 6) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_6t(i32 1)
      %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
      %plain = call <4 x float> @llvm.dx.resource.samplebias.v4f32.tdx.Texture_v4f32_0_0_0_1t.tdx.Sampler_0t.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 1) %t, target("dx.Sampler", 0) %s, float %u, float %bias, i32 -1)
      %plainclamp = call <2 x float> @llvm.dx.resource.samplebias.clamp.v2f32.tdx.Texture_v4f32_0_0_0_1t.tdx.Sampler_0t.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 1) %t, target("dx.Sampler", 0) %s, float %u, float %bias, i32 -1, float %clamp)
      %array = call <3 x float> @llvm.dx.resource.samplebias.v3f32.tdx.Texture_v4f32_0_0_0_6t.tdx.Sampler_0t.v2f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 6) %a, target("dx.Sampler", 0) %s, <2 x float> %coord, float %bias, i32 1)
      %arrayclamp = call float @llvm.dx.resource.samplebias.clamp.f32.tdx.Texture_v4f32_0_0_0_6t.tdx.Sampler_0t.v2f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 6) %a, target("dx.Sampler", 0) %s, <2 x float> %coord, float %bias, i32 1, float %clamp)
      %plainbase = call float @llvm.dx.resource.samplebias.f32.tdx.Texture_v4f32_0_0_0_1t.tdx.Sampler_0t.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 1) %t, target("dx.Sampler", 0) %s, float %u, float 0.0, i32 -1)
      %arraybase = call float @llvm.dx.resource.samplebias.f32.tdx.Texture_v4f32_0_0_0_6t.tdx.Sampler_0t.v2f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 6) %a, target("dx.Sampler", 0) %s, <2 x float> %coord, float 0.0, i32 1)
      %alpha = extractelement <4 x float> %plain, i32 3
      %green = extractelement <2 x float> %plainclamp, i32 1
      %blue = extractelement <3 x float> %array, i32 2
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %alpha, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %green, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %blue, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 3, float %arrayclamp, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %plainbase, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %arraybase, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 1) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_1t(i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 6) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_6t(i32)
    declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
    declare <4 x float> @llvm.dx.resource.samplebias.v4f32.tdx.Texture_v4f32_0_0_0_1t.tdx.Sampler_0t.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 1), target("dx.Sampler", 0), float, float, i32)
    declare <2 x float> @llvm.dx.resource.samplebias.clamp.v2f32.tdx.Texture_v4f32_0_0_0_1t.tdx.Sampler_0t.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 1), target("dx.Sampler", 0), float, float, i32, float)
    declare <3 x float> @llvm.dx.resource.samplebias.v3f32.tdx.Texture_v4f32_0_0_0_6t.tdx.Sampler_0t.v2f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 6), target("dx.Sampler", 0), <2 x float>, float, i32)
    declare float @llvm.dx.resource.samplebias.clamp.f32.tdx.Texture_v4f32_0_0_0_6t.tdx.Sampler_0t.v2f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 6), target("dx.Sampler", 0), <2 x float>, float, i32, float)
    declare float @llvm.dx.resource.samplebias.f32.tdx.Texture_v4f32_0_0_0_1t.tdx.Sampler_0t.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 1), target("dx.Sampler", 0), float, float, i32)
    declare float @llvm.dx.resource.samplebias.f32.tdx.Texture_v4f32_0_0_0_6t.tdx.Sampler_0t.v2f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 6), target("dx.Sampler", 0), <2 x float>, float, i32)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  auto Color = [](unsigned Layer, unsigned Mip, unsigned X,
                  unsigned Component) {
    return float(10000 * Layer + 1000 * Component +
                 100 * (Layer ? 2 - Mip : Mip) + X + 1);
  };
  std::vector<float> PlainTexels(28), ArrayTexels(56);
  unsigned Offset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned Size = 4u >> Mip;
    for (unsigned Layer = 0; Layer < 2; ++Layer)
      for (unsigned X = 0; X < Size; ++X)
        for (unsigned C = 0; C < 4; ++C) {
          ArrayTexels[Offset * 2 + (Layer * Size + X) * 4 + C] =
              Color(Layer, Mip, X, C);
          if (!Layer)
            PlainTexels[Offset + X * 4 + C] = Color(0, Mip, X, C);
        }
    Offset += Size * 4;
  }
  FemeImageSubresourceLayout PlainMips[] = {
      {0, 64, 64, 0}, {64, 32, 32, 0}, {96, 16, 16, 0}};
  FemeImageSubresourceLayout ArrayMips[] = {
      {0, 64, 64, 0}, {128, 32, 32, 0}, {192, 16, 16, 0}};
  FemeImageDescriptor Images[2]{};
  Images[0].Data = PlainTexels.data();
  Images[0].SizeInBytes = PlainTexels.size() * sizeof(float);
  Images[0].Dimension = static_cast<uint32_t>(ImageDimension::Texture1D);
  Images[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Images[0].Width = 4;
  Images[0].Height = Images[0].Depth = Images[0].ArrayLayers =
      Images[0].PlaneCount = Images[0].SampleCount = 1;
  Images[0].MipLevels = Images[0].MipLayoutCount = 3;
  Images[0].MipLayouts = PlainMips;
  Images[0].Flags = FEME_IMAGE_SAMPLED;
  Images[1] = Images[0];
  Images[1].Data = ArrayTexels.data();
  Images[1].SizeInBytes = ArrayTexels.size() * sizeof(float);
  Images[1].Dimension = static_cast<uint32_t>(ImageDimension::Texture1DArray);
  Images[1].ArrayLayers = 2;
  Images[1].MipLayouts = ArrayMips;
  FemeSamplerDescriptor Sampler{};
  Sampler.MaxLod = 2.0f;
  Sampler.AddressU = static_cast<uint32_t>(SamplerAddressMode::ClampToEdge);

  EntrySignature Sig;
  auto Input = makeFloatInput(0);
  auto Output = makeFloatOutput(1);
  auto Baseline = makeFloatOutput(2);
  Input.ComponentCount = Output.ComponentCount = 4;
  Baseline.ComponentCount = 2;
  Sig.Elements = {Input, Output, Baseline};
  FemeStageElement InputElement{};
  InputElement.ComponentCount = 4;
  InputElement.RowCount = 1;
  InputElement.InvocationStride = 16;
  InputElement.ComponentStride = 4;
  FemeStageLayout InputLayout{};
  InputLayout.Elements = &InputElement;
  InputLayout.ElementCount = 1;
  FemeStageElement OutputElements[3]{};
  for (unsigned ID : {1u, 2u}) {
    OutputElements[ID].ElementID = ID;
    OutputElements[ID].ComponentCount = ID == 1 ? 4 : 2;
    OutputElements[ID].RowCount = 1;
    OutputElements[ID].InvocationStride = 24;
    OutputElements[ID].ComponentStride = 4;
    OutputElements[ID].DataOffset = ID == 1 ? 0 : 16;
  }
  FemeStageLayout OutputLayout{};
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 3;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_TRUE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (unsigned QuadCount : {1u, 3u})
      for (bool Vertical : {false, true})
        for (unsigned BaseMip : {0u, 1u}) {
          SCOPED_TRACE(testing::Message()
                       << "wave=" << WaveSize << " quads=" << QuadCount
                       << " vertical=" << Vertical << " base mip=" << BaseMip);
          std::vector<float> Inputs(16 * QuadCount);
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane)
            Inputs[Lane * 4] = (Lane & (Vertical ? 2 : 1))
                                   ? 0.25f * float(1u << BaseMip)
                                   : 0.0f;
          std::vector<float> Outputs(24 * QuadCount + 2, -42.0f);
          std::vector<FemeFragmentInvocation> Invocations(QuadCount);
          std::vector<FemeFragmentResult> Results(QuadCount);
          for (auto &Invocation : Invocations) {
            Invocation.LiveMask = 0xf;
            Invocation.SideEffectMask = 0x5;
          }
          FragmentResources Resources;
          Resources.ImageHeap = Images;
          Resources.SamplerHeap = ArrayRef<FemeSamplerDescriptor>(&Sampler, 1);
          Resources.InputLayout = &InputLayout;
          Resources.Inputs = Inputs.data();
          Resources.OutputLayout = &OutputLayout;
          Resources.Outputs = Outputs.data() + 1;
          Resources.Invocations = Invocations;
          Resources.Results = Results;
          auto Prepared = PreparedFragmentBatch::create(
              (*Stage)->getResourceInfo(), Resources);
          for (unsigned Repeat = 0; Repeat < 3; ++Repeat) {
            for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
              Inputs[Lane * 4 + 1] = float((Lane ^ (Lane >> 1) ^ Repeat) & 1);
              Inputs[Lane * 4 + 2] = float((Lane / 2 + Repeat) % 3) - 1.0f;
              Inputs[Lane * 4 + 3] = ((Lane / 2 + Repeat) & 1) ? 2.0f : 0.0f;
            }
            std::fill(Outputs.begin(), Outputs.end(), -42.0f);
            ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
            EXPECT_EQ(Outputs.front(), -42.0f);
            EXPECT_EQ(Outputs.back(), -42.0f);
            for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
              unsigned BiasedMip =
                  std::clamp(int(BaseMip) + int(Inputs[Lane * 4 + 2]), 0, 2);
              unsigned ClampedMip =
                  std::max(BiasedMip, unsigned(Inputs[Lane * 4 + 3]));
              for (unsigned Out = 0; Out < 6; ++Out) {
                bool IsArray = Out == 2 || Out == 3 || Out == 5;
                unsigned Mip = Out >= 4               ? BaseMip
                               : Out == 1 || Out == 3 ? ClampedMip
                                                      : BiasedMip;
                int Size = 4 >> Mip;
                unsigned X = std::clamp(int(Inputs[Lane * 4] * Size) +
                                            (IsArray ? 1 : -1),
                                        0, Size - 1);
                unsigned Component = Out == 0   ? 3
                                     : Out == 1 ? 1
                                     : Out == 2 ? 2
                                                : 0;
                unsigned Layer = IsArray ? unsigned(Inputs[Lane * 4 + 1]) : 0;
                EXPECT_EQ(Outputs[1 + Lane * 6 + Out],
                          (Lane & 1) ? -42.0f
                                     : Color(Layer, Mip, X, Component));
              }
            }
            for (const auto &Result : Results) {
              EXPECT_EQ(Result.LiveMask, 0xfu);
              EXPECT_EQ(Result.SideEffectMask, 0x5u);
            }
          }
        }
  }
}

TEST(CompiledStageTest, FragmentCubeExplicitLodSelectsFaceElementAndMip) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %x = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %y = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %z = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %lod = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 3, i32 0)
      %layer = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
      %d0 = insertelement <3 x float> poison, float %x, i32 0
      %d1 = insertelement <3 x float> %d0, float %y, i32 1
      %dir = insertelement <3 x float> %d1, float %z, i32 2
      %wide = shufflevector <3 x float> %dir, <3 x float> poison, <4 x i32> <i32 0, i32 1, i32 2, i32 poison>
      %coord = insertelement <4 x float> %wide, float %layer, i32 3
      %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 5) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_5t(i32 0)
      %a = call target("dx.Texture", <4 x float>, 0, 0, 0, 9) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_9t(i32 1)
      %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
      %r = call float @llvm.dx.resource.samplelevel.f32.tdx.Texture_v4f32_0_0_0_5t.tdx.Sampler_0t.v3f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 5) %t, target("dx.Sampler", 0) %s, <3 x float> %dir, float %lod, i32 0)
      %rg = call <2 x float> @llvm.dx.resource.samplelevel.v2f32.tdx.Texture_v4f32_0_0_0_5t.tdx.Sampler_0t.v3f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 5) %t, target("dx.Sampler", 0) %s, <3 x float> %dir, float %lod, i32 undef)
      %rgb = call <3 x float> @llvm.dx.resource.samplelevel.v3f32.tdx.Texture_v4f32_0_0_0_9t.tdx.Sampler_0t.v4f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 9) %a, target("dx.Sampler", 0) %s, <4 x float> %coord, float %lod, i32 poison)
      %rgba = call <4 x float> @llvm.dx.resource.samplelevel.v4f32.tdx.Texture_v4f32_0_0_0_9t.tdx.Sampler_0t.v4f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 9) %a, target("dx.Sampler", 0) %s, <4 x float> %coord, float %lod, i32 0)
      %g = extractelement <2 x float> %rg, i32 1
      %b = extractelement <3 x float> %rgb, i32 2
      %alpha = extractelement <4 x float> %rgba, i32 3
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %r, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %g, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float %b, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float %alpha, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 5) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_5t(i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 9) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_9t(i32)
    declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
    declare float @llvm.dx.resource.samplelevel.f32.tdx.Texture_v4f32_0_0_0_5t.tdx.Sampler_0t.v3f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 5), target("dx.Sampler", 0), <3 x float>, float, i32)
    declare <2 x float> @llvm.dx.resource.samplelevel.v2f32.tdx.Texture_v4f32_0_0_0_5t.tdx.Sampler_0t.v3f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 5), target("dx.Sampler", 0), <3 x float>, float, i32)
    declare <3 x float> @llvm.dx.resource.samplelevel.v3f32.tdx.Texture_v4f32_0_0_0_9t.tdx.Sampler_0t.v4f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 9), target("dx.Sampler", 0), <4 x float>, float, i32)
    declare <4 x float> @llvm.dx.resource.samplelevel.v4f32.tdx.Texture_v4f32_0_0_0_9t.tdx.Sampler_0t.v4f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 9), target("dx.Sampler", 0), <4 x float>, float, i32)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  auto Color = [](unsigned Face, unsigned Layer, unsigned Mip, unsigned X,
                  unsigned Y, unsigned C) {
    return float(10000 * Layer + 1000 * C + 100 * Face + 10 * Mip + 4 * Y + X +
                 1);
  };
  std::vector<float> CubeTexels(504), ArrayTexels(1008);
  unsigned CubeOffset = 0, ArrayOffset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned Size = 4u >> Mip;
    for (unsigned Face = 0; Face < 12; ++Face)
      for (unsigned Y = 0; Y < Size; ++Y)
        for (unsigned X = 0; X < Size; ++X)
          for (unsigned C = 0; C < 4; ++C) {
            unsigned Index = (Face * Size * Size + Y * Size + X) * 4 + C;
            float Value = Color(Face % 6, Face / 6, Mip, X, Y, C);
            ArrayTexels[ArrayOffset + Index] = Value;
            if (Face < 6)
              CubeTexels[CubeOffset + Index] = Value;
          }
    CubeOffset += 6 * Size * Size * 4;
    ArrayOffset += 12 * Size * Size * 4;
  }
  FemeImageSubresourceLayout CubeMips[] = {
      {0, 64, 256, 0}, {1536, 32, 64, 0}, {1920, 16, 16, 0}};
  FemeImageSubresourceLayout ArrayMips[] = {
      {0, 64, 256, 0}, {3072, 32, 64, 0}, {3840, 16, 16, 0}};
  FemeImageDescriptor Images[2]{};
  Images[0].Data = CubeTexels.data();
  Images[0].SizeInBytes = CubeTexels.size() * sizeof(float);
  Images[0].Dimension = static_cast<uint32_t>(ImageDimension::TextureCube);
  Images[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Images[0].Width = Images[0].Height = 4;
  Images[0].Depth = Images[0].PlaneCount = Images[0].SampleCount = 1;
  Images[0].ArrayLayers = 6;
  Images[0].MipLevels = Images[0].MipLayoutCount = 3;
  Images[0].MipLayouts = CubeMips;
  Images[0].Flags = FEME_IMAGE_SAMPLED;
  Images[1] = Images[0];
  Images[1].Data = ArrayTexels.data();
  Images[1].SizeInBytes = ArrayTexels.size() * sizeof(float);
  Images[1].Dimension = static_cast<uint32_t>(ImageDimension::TextureCubeArray);
  Images[1].ArrayLayers = 12;
  Images[1].MipLayouts = ArrayMips;
  FemeSamplerDescriptor Sampler{};
  Sampler.MaxLod = 2.0f;
  Sampler.AddressU = Sampler.AddressV =
      static_cast<uint32_t>(SamplerAddressMode::ClampToEdge);

  EntrySignature Sig;
  FemeStageElement InputElements[2]{}, OutputElements[3]{};
  for (unsigned ID = 0; ID < 3; ++ID) {
    auto Element = ID < 2 ? makeFloatInput(ID) : makeFloatOutput(ID);
    Element.ComponentCount = ID == 1 ? 1 : 4;
    Sig.Elements.push_back(Element);
    auto &Layout = ID < 2 ? InputElements[ID] : OutputElements[ID];
    Layout.ElementID = ID;
    Layout.ComponentCount = Element.ComponentCount;
    Layout.RowCount = 1;
    Layout.ComponentStride = 4;
    Layout.InvocationStride = ID < 2 ? 20 : 16;
    Layout.DataOffset = ID == 1 ? 16 : 0;
  }
  FemeStageLayout InputLayout{}, OutputLayout{};
  InputLayout.Elements = InputElements;
  InputLayout.ElementCount = 2;
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 3;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_TRUE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (unsigned QuadCount : {1u, 3u})
      for (unsigned Face = 0; Face < 6; ++Face) {
        SCOPED_TRACE(testing::Message() << "wave=" << WaveSize << " quads="
                                        << QuadCount << " face=" << Face);
        std::vector<float> Inputs(20 * QuadCount);
        for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane)
          Inputs[Lane * 5 + Face / 2] = Face & 1 ? -1.0f : 1.0f;
        std::vector<float> Outputs(16 * QuadCount + 2, -42.0f);
        std::vector<FemeFragmentInvocation> Invocations(QuadCount);
        std::vector<FemeFragmentResult> Results(QuadCount);
        for (auto &Invocation : Invocations) {
          Invocation.LiveMask = 0xf;
          Invocation.SideEffectMask = 0x5;
        }
        FragmentResources Resources;
        Resources.ImageHeap = Images;
        Resources.SamplerHeap = ArrayRef<FemeSamplerDescriptor>(&Sampler, 1);
        Resources.InputLayout = &InputLayout;
        Resources.Inputs = Inputs.data();
        Resources.OutputLayout = &OutputLayout;
        Resources.Outputs = Outputs.data() + 1;
        Resources.Invocations = Invocations;
        Resources.Results = Results;
        auto Prepared = PreparedFragmentBatch::create(
            (*Stage)->getResourceInfo(), Resources);
        for (unsigned Repeat = 0; Repeat < 3; ++Repeat) {
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
            Inputs[Lane * 5 + 3] = float((Lane / 2 + Repeat) % 3);
            Inputs[Lane * 5 + 4] = float((Lane ^ (Lane >> 1) ^ Repeat) & 1);
          }
          std::fill(Outputs.begin(), Outputs.end(), -42.0f);
          ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
          EXPECT_EQ(Outputs.front(), -42.0f);
          EXPECT_EQ(Outputs.back(), -42.0f);
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
            unsigned Mip = (Lane / 2 + Repeat) % 3;
            unsigned Layer = unsigned(Inputs[Lane * 5 + 4]);
            unsigned Center = (4u >> Mip) / 2;
            for (unsigned C = 0; C < 4; ++C)
              EXPECT_EQ(Outputs[1 + Lane * 4 + C],
                        Lane & 1 ? -42.0f
                                 : Color(Face, C < 2 ? 0 : Layer, Mip, Center,
                                         Center, C));
          }
          for (const auto &Result : Results) {
            EXPECT_EQ(Result.LiveMask, 0xfu);
            EXPECT_EQ(Result.SideEffectMask, 0x5u);
          }
        }
      }
  }
}

TEST(CompiledStageTest, FragmentCubeExplicitGradientsSelectFaceElementAndMip) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %x = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %y = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %z = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %xx = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
      %yx = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 0)
      %zx = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 0)
      %xy = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 0, i32 0)
      %yy = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 1, i32 0)
      %zy = call float @feme.stage.input.load.f32(i32 2, i32 0, i32 2, i32 0)
      %layer = call float @feme.stage.input.load.f32(i32 3, i32 0, i32 0, i32 0)
      %clamp = call float @feme.stage.input.load.f32(i32 3, i32 0, i32 1, i32 0)
      %d0 = insertelement <3 x float> poison, float %x, i32 0
      %d1 = insertelement <3 x float> %d0, float %y, i32 1
      %dir = insertelement <3 x float> %d1, float %z, i32 2
      %x0 = insertelement <3 x float> poison, float %xx, i32 0
      %x1 = insertelement <3 x float> %x0, float %yx, i32 1
      %dx = insertelement <3 x float> %x1, float %zx, i32 2
      %y0 = insertelement <3 x float> poison, float %xy, i32 0
      %y1 = insertelement <3 x float> %y0, float %yy, i32 1
      %dy = insertelement <3 x float> %y1, float %zy, i32 2
      %wide = shufflevector <3 x float> %dir, <3 x float> poison, <4 x i32> <i32 0, i32 1, i32 2, i32 poison>
      %coord = insertelement <4 x float> %wide, float %layer, i32 3
      %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 5) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_5t(i32 0)
      %a = call target("dx.Texture", <4 x float>, 0, 0, 0, 9) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_9t(i32 1)
      %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
      %cp = call <4 x float> @llvm.dx.resource.samplegrad.v4f32.tdx.Texture_v4f32_0_0_0_5t.tdx.Sampler_0t.v3f32.v3f32.v3f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 5) %t, target("dx.Sampler", 0) %s, <3 x float> %dir, <3 x float> %dx, <3 x float> %dy, i32 poison)
      %cc = call <2 x float> @llvm.dx.resource.samplegrad.clamp.v2f32.tdx.Texture_v4f32_0_0_0_5t.tdx.Sampler_0t.v3f32.v3f32.v3f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 5) %t, target("dx.Sampler", 0) %s, <3 x float> %dir, <3 x float> %dx, <3 x float> %dy, i32 0, float %clamp)
      %ap = call <3 x float> @llvm.dx.resource.samplegrad.v3f32.tdx.Texture_v4f32_0_0_0_9t.tdx.Sampler_0t.v4f32.v3f32.v3f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 9) %a, target("dx.Sampler", 0) %s, <4 x float> %coord, <3 x float> %dx, <3 x float> %dy, i32 undef)
      %ac = call float @llvm.dx.resource.samplegrad.clamp.f32.tdx.Texture_v4f32_0_0_0_9t.tdx.Sampler_0t.v4f32.v3f32.v3f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 9) %a, target("dx.Sampler", 0) %s, <4 x float> %coord, <3 x float> %dx, <3 x float> %dy, i32 poison, float %clamp)
      %cv = extractelement <4 x float> %cp, i32 3
      %ccv = extractelement <2 x float> %cc, i32 1
      %av = extractelement <3 x float> %ap, i32 2
      call void @feme.stage.output.store.f32(i32 4, i32 0, i32 0, float %cv, i32 0)
      call void @feme.stage.output.store.f32(i32 4, i32 0, i32 1, float %ccv, i32 0)
      call void @feme.stage.output.store.f32(i32 4, i32 0, i32 2, float %av, i32 0)
      call void @feme.stage.output.store.f32(i32 4, i32 0, i32 3, float %ac, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 5) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_5t(i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 9) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_9t(i32)
    declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
    declare <4 x float> @llvm.dx.resource.samplegrad.v4f32.tdx.Texture_v4f32_0_0_0_5t.tdx.Sampler_0t.v3f32.v3f32.v3f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 5), target("dx.Sampler", 0), <3 x float>, <3 x float>, <3 x float>, i32)
    declare <2 x float> @llvm.dx.resource.samplegrad.clamp.v2f32.tdx.Texture_v4f32_0_0_0_5t.tdx.Sampler_0t.v3f32.v3f32.v3f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 5), target("dx.Sampler", 0), <3 x float>, <3 x float>, <3 x float>, i32, float)
    declare <3 x float> @llvm.dx.resource.samplegrad.v3f32.tdx.Texture_v4f32_0_0_0_9t.tdx.Sampler_0t.v4f32.v3f32.v3f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 9), target("dx.Sampler", 0), <4 x float>, <3 x float>, <3 x float>, i32)
    declare float @llvm.dx.resource.samplegrad.clamp.f32.tdx.Texture_v4f32_0_0_0_9t.tdx.Sampler_0t.v4f32.v3f32.v3f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 9), target("dx.Sampler", 0), <4 x float>, <3 x float>, <3 x float>, i32, float)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  auto Color = [](unsigned Face, unsigned Layer, unsigned Mip, unsigned C) {
    return float(10000 * Layer + 1000 * C + 100 * Face + 10 * Mip + 1);
  };
  std::vector<float> CubeTexels(504), ArrayTexels(1008);
  unsigned CubeOffset = 0, ArrayOffset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned FaceTexels = (4u >> Mip) * (4u >> Mip);
    for (unsigned Face = 0; Face < 12; ++Face)
      for (unsigned Texel = 0; Texel < FaceTexels; ++Texel)
        for (unsigned C = 0; C < 4; ++C) {
          float Value = Color(Face % 6, Face / 6, Mip, C);
          ArrayTexels[ArrayOffset + (Face * FaceTexels + Texel) * 4 + C] =
              Value;
          if (Face < 6)
            CubeTexels[CubeOffset + (Face * FaceTexels + Texel) * 4 + C] =
                Value;
        }
    CubeOffset += 6 * FaceTexels * 4;
    ArrayOffset += 12 * FaceTexels * 4;
  }
  FemeImageSubresourceLayout CubeMips[] = {
      {0, 64, 256, 0}, {1536, 32, 64, 0}, {1920, 16, 16, 0}};
  FemeImageSubresourceLayout ArrayMips[] = {
      {0, 64, 256, 0}, {3072, 32, 64, 0}, {3840, 16, 16, 0}};
  FemeImageDescriptor Images[2]{};
  Images[0].Data = CubeTexels.data();
  Images[0].SizeInBytes = CubeTexels.size() * sizeof(float);
  Images[0].Dimension = static_cast<uint32_t>(ImageDimension::TextureCube);
  Images[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Images[0].Width = Images[0].Height = 4;
  Images[0].Depth = Images[0].PlaneCount = Images[0].SampleCount = 1;
  Images[0].ArrayLayers = 6;
  Images[0].MipLevels = Images[0].MipLayoutCount = 3;
  Images[0].MipLayouts = CubeMips;
  Images[0].Flags = FEME_IMAGE_SAMPLED;
  Images[1] = Images[0];
  Images[1].Data = ArrayTexels.data();
  Images[1].SizeInBytes = ArrayTexels.size() * sizeof(float);
  Images[1].Dimension = static_cast<uint32_t>(ImageDimension::TextureCubeArray);
  Images[1].ArrayLayers = 12;
  Images[1].MipLayouts = ArrayMips;
  FemeSamplerDescriptor Sampler{};
  Sampler.MaxLod = 2.0f;
  Sampler.AddressU = Sampler.AddressV =
      static_cast<uint32_t>(SamplerAddressMode::ClampToEdge);

  EntrySignature Sig;
  FemeStageElement InputElements[4]{}, OutputElements[5]{};
  for (unsigned ID = 0; ID < 5; ++ID) {
    auto Element = ID < 4 ? makeFloatInput(ID) : makeFloatOutput(ID);
    Element.ComponentCount = ID < 3 ? 3 : ID == 3 ? 2 : 4;
    Sig.Elements.push_back(Element);
    auto &Layout = ID < 4 ? InputElements[ID] : OutputElements[ID];
    Layout.ElementID = ID;
    Layout.ComponentCount = Element.ComponentCount;
    Layout.RowCount = 1;
    Layout.ComponentStride = 4;
    Layout.InvocationStride = ID < 4 ? 44 : 16;
    Layout.DataOffset = ID < 4 ? ID * 12 : 0;
  }
  FemeStageLayout InputLayout{}, OutputLayout{};
  InputLayout.Elements = InputElements;
  InputLayout.ElementCount = 4;
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 5;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_TRUE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (unsigned QuadCount : {1u, 3u})
      for (unsigned Face = 0; Face < 6; ++Face)
        for (unsigned Axis = 0; Axis < 6; ++Axis) {
          SCOPED_TRACE(testing::Message()
                       << "wave=" << WaveSize << " quads=" << QuadCount
                       << " face=" << Face << " gradient component=" << Axis);
          std::vector<float> Inputs(44 * QuadCount);
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane)
            Inputs[Lane * 11 + Face / 2] = Face & 1 ? -1.0f : 1.0f;
          std::vector<float> Outputs(16 * QuadCount + 2, -42.0f);
          std::vector<FemeFragmentInvocation> Invocations(QuadCount);
          std::vector<FemeFragmentResult> Results(QuadCount);
          for (auto &Invocation : Invocations) {
            Invocation.LiveMask = 0xf;
            Invocation.SideEffectMask = 0x5;
          }
          FragmentResources Resources;
          Resources.ImageHeap = Images;
          Resources.SamplerHeap = ArrayRef<FemeSamplerDescriptor>(&Sampler, 1);
          Resources.InputLayout = &InputLayout;
          Resources.Inputs = Inputs.data();
          Resources.OutputLayout = &OutputLayout;
          Resources.Outputs = Outputs.data() + 1;
          Resources.Invocations = Invocations;
          Resources.Results = Results;
          auto Prepared = PreparedFragmentBatch::create(
              (*Stage)->getResourceInfo(), Resources);
          for (unsigned Repeat = 0; Repeat < 3; ++Repeat) {
            for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
              unsigned Mip = (Lane / 2 + Repeat) % 3;
              Inputs[Lane * 11 + 3 + Axis] =
                  (Axis < 3 ? 0.5f : -0.5f) * float(1u << Mip);
              Inputs[Lane * 11 + 9] = float((Lane ^ (Lane >> 1) ^ Repeat) & 1);
              Inputs[Lane * 11 + 10] = ((Lane / 2 + Repeat) & 1) ? 2.0f : 0.0f;
            }
            std::fill(Outputs.begin(), Outputs.end(), -42.0f);
            ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
            EXPECT_EQ(Outputs.front(), -42.0f);
            EXPECT_EQ(Outputs.back(), -42.0f);
            for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
              unsigned Layer = unsigned(Inputs[Lane * 11 + 9]);
              // Cube LOD projects tangent components, not the major axis.
              unsigned Mip = Axis % 3 == Face / 2 ? 0 : (Lane / 2 + Repeat) % 3;
              unsigned ClampMip =
                  std::max(Mip, unsigned(Inputs[Lane * 11 + 10]));
              float Expected[] = {
                  Color(Face, 0, Mip, 3), Color(Face, 0, ClampMip, 1),
                  Color(Face, Layer, Mip, 2), Color(Face, Layer, ClampMip, 0)};
              for (unsigned C = 0; C < 4; ++C)
                EXPECT_EQ(Outputs[1 + Lane * 4 + C],
                          Lane & 1 ? -42.0f : Expected[C]);
            }
            for (const auto &Result : Results) {
              EXPECT_EQ(Result.LiveMask, 0xfu);
              EXPECT_EQ(Result.SideEffectMask, 0x5u);
            }
          }
        }
  }
}

TEST(CompiledStageTest, ComputeCubeExplicitGradientsSelectFaceElementAndMip) {
  constexpr char IR[] = R"(
    @directions = private constant [6 x <3 x float>] [<3 x float> <float 1.0, float 0.0, float 0.0>, <3 x float> <float -1.0, float 0.0, float 0.0>, <3 x float> <float 0.0, float 1.0, float 0.0>, <3 x float> <float 0.0, float -1.0, float 0.0>, <3 x float> <float 0.0, float 0.0, float 1.0>, <3 x float> <float 0.0, float 0.0, float -1.0>]
    define void @main() #0 {
      %t = call target("dx.Texture", float, 0, 0, 0, 5) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_5t(i32 0)
      %a = call target("dx.Texture", float, 0, 0, 0, 9) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_9t(i32 1)
      %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
      %out = call target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32 0)
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %face = urem i32 %tid, 6
      %ptr = getelementptr [6 x <3 x float>], ptr @directions, i32 0, i32 %face
      %dir = load <3 x float>, ptr %ptr
      %layeri = udiv i32 %tid, 6
      %layer0 = and i32 %layeri, 1
      %layer = uitofp i32 %layer0 to float
      %wide = shufflevector <3 x float> %dir, <3 x float> poison, <4 x i32> <i32 0, i32 1, i32 2, i32 poison>
      %coord = insertelement <4 x float> %wide, float %layer, i32 3
      %bit = and i32 %tid, 1
      %odd = icmp ne i32 %bit, 0
      %g = select i1 %odd, float 2.0, float 0.5
      %clamp = select i1 %odd, float 0.0, float 2.0
      %major = udiv i32 %face, 2
      %next = add i32 %major, 1
      %axis = urem i32 %next, 3
      %dx = insertelement <3 x float> zeroinitializer, float %g, i32 %axis
      %c = call float @llvm.dx.resource.samplegrad.f32.tdx.Texture_f32_0_0_0_5t.tdx.Sampler_0t.v3f32.v3f32.v3f32.i32(target("dx.Texture", float, 0, 0, 0, 5) %t, target("dx.Sampler", 0) %s, <3 x float> %dir, <3 x float> %dx, <3 x float> zeroinitializer, i32 poison)
      %v = call float @llvm.dx.resource.samplegrad.clamp.f32.tdx.Texture_f32_0_0_0_9t.tdx.Sampler_0t.v4f32.v3f32.v3f32.i32(target("dx.Texture", float, 0, 0, 0, 9) %a, target("dx.Sampler", 0) %s, <4 x float> %coord, <3 x float> %dx, <3 x float> zeroinitializer, i32 0, float %clamp)
      %ci = fptoui float %c to i32
      %vi = fptoui float %v to i32
      %base0 = mul i32 %tid, 8
      %base = add i32 %base0, 4
      %last = add i32 %base, 4
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %base, i32 poison, i32 %ci)
      call void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0) %out, i32 %last, i32 poison, i32 %vi)
      ret void
    }
    declare target("dx.Texture", float, 0, 0, 0, 5) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_5t(i32)
    declare target("dx.Texture", float, 0, 0, 0, 9) @llvm.dx.resource.handlefromheap.tdx.Texture_f32_0_0_0_9t(i32)
    declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
    declare target("dx.RawBuffer", i8, 1, 0) @llvm.dx.resource.handlefromheap.tdx.RawBuffer_i8_1_0t(i32)
    declare float @llvm.dx.resource.samplegrad.f32.tdx.Texture_f32_0_0_0_5t.tdx.Sampler_0t.v3f32.v3f32.v3f32.i32(target("dx.Texture", float, 0, 0, 0, 5), target("dx.Sampler", 0), <3 x float>, <3 x float>, <3 x float>, i32)
    declare float @llvm.dx.resource.samplegrad.clamp.f32.tdx.Texture_f32_0_0_0_9t.tdx.Sampler_0t.v4f32.v3f32.v3f32.i32(target("dx.Texture", float, 0, 0, 0, 9), target("dx.Sampler", 0), <4 x float>, <3 x float>, <3 x float>, i32, float)
    declare void @llvm.dx.resource.store.rawbuffer.i32(target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
    declare i32 @llvm.dx.thread.id(i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="13,1,1" }
  )";
  std::vector<float> CubeTexels(126), ArrayTexels(252);
  unsigned CubeOffset = 0, ArrayOffset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned Count = (4u >> Mip) * (4u >> Mip);
    for (unsigned Face = 0; Face < 12; ++Face) {
      float Value = float(1000 * (Face / 6) + 100 * (Face % 6) + 10 * Mip + 1);
      std::fill_n(ArrayTexels.data() + ArrayOffset + Face * Count, Count,
                  Value);
      if (Face < 6)
        std::fill_n(CubeTexels.data() + CubeOffset + Face * Count, Count,
                    Value);
    }
    CubeOffset += 6 * Count;
    ArrayOffset += 12 * Count;
  }
  FemeImageSubresourceLayout CubeMips[] = {
      {0, 16, 64, 0}, {384, 8, 16, 0}, {480, 4, 4, 0}};
  FemeImageSubresourceLayout ArrayMips[] = {
      {0, 16, 64, 0}, {768, 8, 16, 0}, {960, 4, 4, 0}};
  FemeImageDescriptor Images[2]{};
  Images[0].Data = CubeTexels.data();
  Images[0].SizeInBytes = CubeTexels.size() * sizeof(float);
  Images[0].Dimension = static_cast<uint32_t>(ImageDimension::TextureCube);
  Images[0].Format = static_cast<uint32_t>(ResourceFormat::R32_FLOAT);
  Images[0].Width = Images[0].Height = 4;
  Images[0].Depth = Images[0].PlaneCount = Images[0].SampleCount = 1;
  Images[0].ArrayLayers = 6;
  Images[0].MipLevels = Images[0].MipLayoutCount = 3;
  Images[0].MipLayouts = CubeMips;
  Images[0].Flags = FEME_IMAGE_SAMPLED;
  Images[1] = Images[0];
  Images[1].Data = ArrayTexels.data();
  Images[1].SizeInBytes = ArrayTexels.size() * sizeof(float);
  Images[1].Dimension = static_cast<uint32_t>(ImageDimension::TextureCubeArray);
  Images[1].ArrayLayers = 12;
  Images[1].MipLayouts = ArrayMips;
  FemeSamplerDescriptor Sampler{};
  Sampler.MaxLod = 2.0f;
  for (bool Reference : {false, true})
    for (unsigned WaveSize : {4u, 8u}) {
      SCOPED_TRACE(testing::Message()
                   << "reference=" << Reference << " wave=" << WaveSize);
      Context Ctx;
      SMDiagnostic Err;
      auto M = parseAssemblyString(IR, Err, Ctx.getLLVMContext());
      ASSERT_TRUE(M) << Err.getMessage().str();
      JITOptions Opts;
      Opts.WaveSize = WaveSize;
      Opts.Reference = Reference;
      auto Stage = CompiledStage::create(
          Ctx, feme::Module::fromLLVMIR(std::move(M)), Opts);
      ASSERT_THAT_EXPECTED(Stage, Succeeded());
      EXPECT_TRUE((*Stage)->getResourceInfo().UsesSamplerHeap);
      std::vector<uint32_t> Buffer(28, 42);
      FemeDescriptor Desc{};
      Desc.Data = Buffer.data();
      Desc.SizeInBytes = Buffer.size() * sizeof(uint32_t);
      Desc.Kind = static_cast<uint32_t>(ResourceKind::Raw);
      Desc.Flags = FEME_DESCRIPTOR_UAV;
      DispatchResources Resources;
      Resources.ResourceHeap = ArrayRef<FemeDescriptor>(&Desc, 1);
      Resources.ImageHeap = Images;
      Resources.SamplerHeap = ArrayRef<FemeSamplerDescriptor>(&Sampler, 1);
      auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                               Resources, {1, 1, 1});
      for (unsigned Repeat = 0; Repeat < 3; ++Repeat) {
        std::fill(Buffer.begin(), Buffer.end(), 42);
        ASSERT_THAT_ERROR((*Stage)->invokeGroup(Prepared, {0, 0, 0}, {}),
                          Succeeded());
        EXPECT_EQ(Buffer.front(), 42u);
        EXPECT_EQ(Buffer.back(), 42u);
        for (unsigned Lane = 0; Lane < 13; ++Lane) {
          unsigned Face = Lane % 6, Layer = (Lane / 6) & 1;
          EXPECT_EQ(Buffer[1 + Lane * 2], 100 * Face + (Lane & 1 ? 21u : 1u));
          EXPECT_EQ(Buffer[2 + Lane * 2], 1000 * Layer + 100 * Face + 21u);
        }
      }
    }
}

TEST(CompiledStageTest, FragmentCubeBiasedSamplingSelectsFaceElementAndMip) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %x = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %y = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %z = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %layer = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
      %bias = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 0)
      %clamp = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 0)
      %d0 = insertelement <3 x float> poison, float %x, i32 0
      %d1 = insertelement <3 x float> %d0, float %y, i32 1
      %dir = insertelement <3 x float> %d1, float %z, i32 2
      %a0 = insertelement <4 x float> poison, float %x, i32 0
      %a1 = insertelement <4 x float> %a0, float %y, i32 1
      %a2 = insertelement <4 x float> %a1, float %z, i32 2
      %coord = insertelement <4 x float> %a2, float %layer, i32 3
      %t = call target("dx.Texture", <4 x float>, 0, 0, 0, 5) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_5t(i32 0)
      %a = call target("dx.Texture", <4 x float>, 0, 0, 0, 9) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_9t(i32 1)
      %s = call target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32 0)
      %cb = call <4 x float> @llvm.dx.resource.samplebias.v4f32.tdx.Texture_v4f32_0_0_0_5t.tdx.Sampler_0t.v3f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 5) %t, target("dx.Sampler", 0) %s, <3 x float> %dir, float %bias, i32 poison)
      %cc = call <2 x float> @llvm.dx.resource.samplebias.clamp.v2f32.tdx.Texture_v4f32_0_0_0_5t.tdx.Sampler_0t.v3f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 5) %t, target("dx.Sampler", 0) %s, <3 x float> %dir, float %bias, i32 0, float %clamp)
      %ab = call <3 x float> @llvm.dx.resource.samplebias.v3f32.tdx.Texture_v4f32_0_0_0_9t.tdx.Sampler_0t.v4f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 9) %a, target("dx.Sampler", 0) %s, <4 x float> %coord, float %bias, i32 poison)
      %ac = call float @llvm.dx.resource.samplebias.clamp.f32.tdx.Texture_v4f32_0_0_0_9t.tdx.Sampler_0t.v4f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 9) %a, target("dx.Sampler", 0) %s, <4 x float> %coord, float %bias, i32 0, float %clamp)
      %cbase = call float @llvm.dx.resource.samplebias.f32.tdx.Texture_v4f32_0_0_0_5t.tdx.Sampler_0t.v3f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 5) %t, target("dx.Sampler", 0) %s, <3 x float> %dir, float 0.0, i32 poison)
      %abase = call float @llvm.dx.resource.samplebias.f32.tdx.Texture_v4f32_0_0_0_9t.tdx.Sampler_0t.v4f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 9) %a, target("dx.Sampler", 0) %s, <4 x float> %coord, float 0.0, i32 poison)
      %cbv = extractelement <4 x float> %cb, i32 3
      %ccv = extractelement <2 x float> %cc, i32 1
      %abv = extractelement <3 x float> %ab, i32 2
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %cbv, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %ccv, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float %abv, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 3, float %ac, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %cbase, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %abase, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 5) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_5t(i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 0, 9) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_0_9t(i32)
    declare target("dx.Sampler", 0) @llvm.dx.resource.handlefromheap.tdx.Sampler_0t(i32)
    declare <4 x float> @llvm.dx.resource.samplebias.v4f32.tdx.Texture_v4f32_0_0_0_5t.tdx.Sampler_0t.v3f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 5), target("dx.Sampler", 0), <3 x float>, float, i32)
    declare <2 x float> @llvm.dx.resource.samplebias.clamp.v2f32.tdx.Texture_v4f32_0_0_0_5t.tdx.Sampler_0t.v3f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 5), target("dx.Sampler", 0), <3 x float>, float, i32, float)
    declare <3 x float> @llvm.dx.resource.samplebias.v3f32.tdx.Texture_v4f32_0_0_0_9t.tdx.Sampler_0t.v4f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 9), target("dx.Sampler", 0), <4 x float>, float, i32)
    declare float @llvm.dx.resource.samplebias.clamp.f32.tdx.Texture_v4f32_0_0_0_9t.tdx.Sampler_0t.v4f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 9), target("dx.Sampler", 0), <4 x float>, float, i32, float)
    declare float @llvm.dx.resource.samplebias.f32.tdx.Texture_v4f32_0_0_0_5t.tdx.Sampler_0t.v3f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 5), target("dx.Sampler", 0), <3 x float>, float, i32)
    declare float @llvm.dx.resource.samplebias.f32.tdx.Texture_v4f32_0_0_0_9t.tdx.Sampler_0t.v4f32.i32(target("dx.Texture", <4 x float>, 0, 0, 0, 9), target("dx.Sampler", 0), <4 x float>, float, i32)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  auto Color = [](unsigned Face, unsigned Layer, unsigned Mip, unsigned C) {
    return float(10000 * Layer + 1000 * C + 100 * Face +
                 10 * (Layer ? 2 - Mip : Mip) + 1);
  };
  std::vector<float> CubeTexels(504);
  std::vector<float> ArrayTexels(1008);
  unsigned CubeOffset = 0, ArrayOffset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned FaceTexels = (4u >> Mip) * (4u >> Mip);
    for (unsigned Face = 0; Face < 12; ++Face)
      for (unsigned Texel = 0; Texel < FaceTexels; ++Texel)
        for (unsigned C = 0; C < 4; ++C) {
          float Value = Color(Face % 6, Face / 6, Mip, C);
          ArrayTexels[ArrayOffset + (Face * FaceTexels + Texel) * 4 + C] =
              Value;
          if (Face < 6)
            CubeTexels[CubeOffset + (Face * FaceTexels + Texel) * 4 + C] =
                Value;
        }
    CubeOffset += 6 * FaceTexels * 4;
    ArrayOffset += 12 * FaceTexels * 4;
  }
  FemeImageSubresourceLayout CubeMips[] = {
      {0, 64, 256, 0}, {1536, 32, 64, 0}, {1920, 16, 16, 0}};
  FemeImageSubresourceLayout ArrayMips[] = {
      {0, 64, 256, 0}, {3072, 32, 64, 0}, {3840, 16, 16, 0}};
  FemeImageDescriptor Images[2]{};
  Images[0].Data = CubeTexels.data();
  Images[0].SizeInBytes = CubeTexels.size() * sizeof(float);
  Images[0].Dimension = static_cast<uint32_t>(ImageDimension::TextureCube);
  Images[0].Format = static_cast<uint32_t>(ResourceFormat::R32G32B32A32_FLOAT);
  Images[0].Width = Images[0].Height = 4;
  Images[0].Depth = Images[0].PlaneCount = Images[0].SampleCount = 1;
  Images[0].ArrayLayers = 6;
  Images[0].MipLevels = Images[0].MipLayoutCount = 3;
  Images[0].MipLayouts = CubeMips;
  Images[0].Flags = FEME_IMAGE_SAMPLED;
  Images[1] = Images[0];
  Images[1].Data = ArrayTexels.data();
  Images[1].SizeInBytes = ArrayTexels.size() * sizeof(float);
  Images[1].Dimension = static_cast<uint32_t>(ImageDimension::TextureCubeArray);
  Images[1].ArrayLayers = 12;
  Images[1].MipLayouts = ArrayMips;
  FemeSamplerDescriptor Sampler{};
  Sampler.MaxLod = 2.0f;
  Sampler.AddressU = Sampler.AddressV =
      static_cast<uint32_t>(SamplerAddressMode::ClampToEdge);

  EntrySignature Sig;
  FemeStageElement InputElements[2]{};
  FemeStageElement OutputElements[4]{};
  for (unsigned ID = 0; ID < 4; ++ID) {
    auto Element = ID < 2 ? makeFloatInput(ID) : makeFloatOutput(ID);
    Element.ComponentCount = ID < 2 ? 3 : ID == 2 ? 4 : 2;
    Sig.Elements.push_back(Element);
    FemeStageElement &LayoutElement =
        ID < 2 ? InputElements[ID] : OutputElements[ID];
    LayoutElement.ElementID = ID;
    LayoutElement.ComponentCount = Element.ComponentCount;
    LayoutElement.RowCount = 1;
    LayoutElement.ComponentStride = 4;
    LayoutElement.InvocationStride = 24;
    LayoutElement.DataOffset = ID < 2 ? ID * 12 : (ID - 2) * 16;
  }
  FemeStageLayout InputLayout{};
  InputLayout.Elements = InputElements;
  InputLayout.ElementCount = 2;
  FemeStageLayout OutputLayout{};
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 4;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_TRUE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (unsigned QuadCount : {1u, 3u})
      for (unsigned Face = 0; Face < 6; ++Face)
        for (bool Vertical : {false, true}) {
          SCOPED_TRACE(testing::Message()
                       << "wave=" << WaveSize << " quads=" << QuadCount
                       << " face=" << Face << " vertical=" << Vertical);
          std::vector<float> Inputs(24 * QuadCount);
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
            Inputs[Lane * 6 + Face / 2] = (Face & 1) ? -1.0f : 1.0f;
            Inputs[Lane * 6 + (Face / 2 + 1) % 3] =
                (Lane & (Vertical ? 2 : 1)) ? 0.5f : -0.5f;
          }
          std::vector<float> Outputs(24 * QuadCount + 2, -42.0f);
          std::vector<FemeFragmentInvocation> Invocations(QuadCount);
          std::vector<FemeFragmentResult> Results(QuadCount);
          for (auto &Invocation : Invocations) {
            Invocation.LiveMask = 0xf;
            Invocation.SideEffectMask = 0x5;
          }
          FragmentResources Resources;
          Resources.ImageHeap = Images;
          Resources.SamplerHeap = ArrayRef<FemeSamplerDescriptor>(&Sampler, 1);
          Resources.InputLayout = &InputLayout;
          Resources.Inputs = Inputs.data();
          Resources.OutputLayout = &OutputLayout;
          Resources.Outputs = Outputs.data() + 1;
          Resources.Invocations = Invocations;
          Resources.Results = Results;
          auto Prepared = PreparedFragmentBatch::create(
              (*Stage)->getResourceInfo(), Resources);
          for (unsigned Repeat = 0; Repeat < 3; ++Repeat) {
            for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
              Inputs[Lane * 6 + 3] = float((Lane ^ (Lane >> 1) ^ Repeat) & 1);
              Inputs[Lane * 6 + 4] = float((Lane / 2 + Repeat) % 3) - 1.0f;
              Inputs[Lane * 6 + 5] = ((Lane / 2 + Repeat) & 1) ? 2.0f : 0.0f;
            }
            std::fill(Outputs.begin(), Outputs.end(), -42.0f);
            ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
            EXPECT_EQ(Outputs.front(), -42.0f);
            EXPECT_EQ(Outputs.back(), -42.0f);
            for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
              unsigned Layer = unsigned(Inputs[Lane * 6 + 3]);
              unsigned Mip = unsigned(1.0f + Inputs[Lane * 6 + 4]);
              unsigned ClampMip = std::max(Mip, unsigned(Inputs[Lane * 6 + 5]));
              float Expected[] = {
                  Color(Face, 0, Mip, 3),     Color(Face, 0, ClampMip, 1),
                  Color(Face, Layer, Mip, 2), Color(Face, Layer, ClampMip, 0),
                  Color(Face, 0, 1, 0),       Color(Face, Layer, 1, 0)};
              for (unsigned C = 0; C < 6; ++C)
                EXPECT_EQ(Outputs[1 + Lane * 6 + C],
                          (Lane & 1) ? -42.0f : Expected[C]);
            }
            for (const auto &Result : Results) {
              EXPECT_EQ(Result.LiveMask, 0xfu);
              EXPECT_EQ(Result.SideEffectMask, 0x5u);
            }
          }
        }
  }
}

TEST(CompiledStageTest, FragmentComparisonUsesDerivativesAndMinLodClamp) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %u = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %c0 = insertelement <2 x float> poison, float %u, i32 0
      %coord = insertelement <2 x float> %c0, float 0.5, i32 1
      %t = call target("dx.Texture", <4 x float>, 0, 0, 1, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_1_2t(i32 0)
      %s = call target("dx.Sampler", 1) @llvm.dx.resource.handlefromheap.tdx.Sampler_1t(i32 0)
      %implicit = call float @llvm.dx.resource.samplecmp.f32.tdx.Texture_v4f32_0_0_1_2t.tdx.Sampler_1t.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 1, 2) %t, target("dx.Sampler", 1) %s, <2 x float> %coord, float 0.5, <2 x i32> zeroinitializer)
      %explicit = call float @llvm.dx.resource.samplecmplevelzero.f32.tdx.Texture_v4f32_0_0_1_2t.tdx.Sampler_1t.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 1, 2) %t, target("dx.Sampler", 1) %s, <2 x float> %coord, float 0.5, <2 x i32> zeroinitializer)
      %clamped = call float @llvm.dx.resource.samplecmp.clamp.f32.tdx.Texture_v4f32_0_0_1_2t.tdx.Sampler_1t.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 1, 2) %t, target("dx.Sampler", 1) %s, <2 x float> %coord, float 0.5, <2 x i32> zeroinitializer, float 2.0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %implicit, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %explicit, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %clamped, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 1, 2) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_1_2t(i32)
    declare target("dx.Sampler", 1) @llvm.dx.resource.handlefromheap.tdx.Sampler_1t(i32)
    declare float @llvm.dx.resource.samplecmp.f32.tdx.Texture_v4f32_0_0_1_2t.tdx.Sampler_1t.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 1, 2), target("dx.Sampler", 1), <2 x float>, float, <2 x i32>)
    declare float @llvm.dx.resource.samplecmplevelzero.f32.tdx.Texture_v4f32_0_0_1_2t.tdx.Sampler_1t.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 1, 2), target("dx.Sampler", 1), <2 x float>, float, <2 x i32>)
    declare float @llvm.dx.resource.samplecmp.clamp.f32.tdx.Texture_v4f32_0_0_1_2t.tdx.Sampler_1t.v2f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 1, 2), target("dx.Sampler", 1), <2 x float>, float, <2 x i32>, float)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  // A half-texture step between horizontal quad lanes selects mip 1.
  // Distinct depths make implicit LOD, explicit zero and shader clamp differ.
  std::vector<float> Texels(21, 0.25f);
  std::fill(Texels.begin() + 16, Texels.begin() + 20, 0.75f);
  FemeImageSubresourceLayout Mips[] = {
      {0, 16, 64, 0}, {64, 8, 16, 0}, {80, 4, 4, 0}};
  FemeImageDescriptor Image{};
  Image.Data = Texels.data();
  Image.SizeInBytes = Texels.size() * sizeof(float);
  Image.Dimension = static_cast<uint32_t>(ImageDimension::Texture2D);
  Image.Format = static_cast<uint32_t>(ResourceFormat::R32_FLOAT);
  Image.Width = Image.Height = 4;
  Image.Depth = Image.ArrayLayers = Image.PlaneCount = Image.SampleCount = 1;
  Image.MipLevels = Image.MipLayoutCount = 3;
  Image.MipLayouts = Mips;
  Image.Flags = FEME_IMAGE_SAMPLED;
  FemeSamplerDescriptor Sampler{};
  Sampler.Flags = FEME_SAMPLER_COMPARE_ENABLE;
  Sampler.CompareFunc = static_cast<uint32_t>(SamplerCompareFunc::Less);
  Sampler.MaxLod = 2.0f;
  Sampler.AddressU = Sampler.AddressV =
      static_cast<uint32_t>(SamplerAddressMode::ClampToEdge);

  EntrySignature Sig;
  auto Output = makeFloatOutput(1);
  Output.ComponentCount = 3;
  Sig.Elements = {makeFloatInput(0), Output};
  FemeStageElement InputElement{};
  InputElement.ComponentCount = InputElement.RowCount = 1;
  InputElement.InvocationStride = 4;
  FemeStageLayout InputLayout{};
  InputLayout.Elements = &InputElement;
  InputLayout.ElementCount = 1;
  FemeStageElement OutputElements[2]{};
  OutputElements[1].ElementID = 1;
  OutputElements[1].ComponentCount = 3;
  OutputElements[1].RowCount = 1;
  OutputElements[1].InvocationStride = 12;
  OutputElements[1].ComponentStride = 4;
  FemeStageLayout OutputLayout{};
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 2;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_TRUE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (unsigned QuadCount : {1u, 3u}) {
      SCOPED_TRACE(testing::Message()
                   << "wave=" << WaveSize << " quads=" << QuadCount);
      std::vector<float> Inputs(4 * QuadCount);
      for (unsigned Lane = 0; Lane < Inputs.size(); ++Lane)
        Inputs[Lane] = (Lane & 1) ? 0.5f : 0.0f;
      std::vector<float> Outputs(12 * QuadCount + 2, -42.0f);
      std::vector<FemeFragmentInvocation> Invocations(QuadCount);
      std::vector<FemeFragmentResult> Results(QuadCount);
      for (auto &Invocation : Invocations) {
        Invocation.LiveMask = 0xf;
        Invocation.SideEffectMask = 0x5;
      }
      FragmentResources Resources;
      Resources.ImageHeap = ArrayRef<FemeImageDescriptor>(&Image, 1);
      Resources.SamplerHeap = ArrayRef<FemeSamplerDescriptor>(&Sampler, 1);
      Resources.InputLayout = &InputLayout;
      Resources.Inputs = Inputs.data();
      Resources.OutputLayout = &OutputLayout;
      Resources.Outputs = Outputs.data() + 1;
      Resources.Invocations = Invocations;
      Resources.Results = Results;
      auto Prepared =
          PreparedFragmentBatch::create((*Stage)->getResourceInfo(), Resources);
      for (unsigned Repeat = 0; Repeat < 2; ++Repeat) {
        ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
        EXPECT_EQ(Outputs.front(), -42.0f);
        EXPECT_EQ(Outputs.back(), -42.0f);
        for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
          EXPECT_EQ(Outputs[1 + Lane * 3], (Lane & 1) ? -42.0f : 1.0f);
          EXPECT_EQ(Outputs[2 + Lane * 3], (Lane & 1) ? -42.0f : 0.0f);
          EXPECT_EQ(Outputs[3 + Lane * 3], (Lane & 1) ? -42.0f : 0.0f);
        }
        for (const auto &Result : Results) {
          EXPECT_EQ(Result.LiveMask, 0xfu);
          EXPECT_EQ(Result.SideEffectMask, 0x5u);
        }
      }
    }
  }
}

TEST(CompiledStageTest, FragmentArrayComparisonSelectsLayerAndMip) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %u = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %layer = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %ref = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %clamp = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 3, i32 0)
      %c0 = insertelement <3 x float> poison, float %u, i32 0
      %c1 = insertelement <3 x float> %c0, float 0.5, i32 1
      %coord = insertelement <3 x float> %c1, float %layer, i32 2
      %t = call target("dx.Texture", <4 x float>, 0, 0, 1, 7) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_1_7t(i32 0)
      %s = call target("dx.Sampler", 1) @llvm.dx.resource.handlefromheap.tdx.Sampler_1t(i32 0)
      %implicit = call float @llvm.dx.resource.samplecmp.f32.tdx.Texture_v4f32_0_0_1_7t.tdx.Sampler_1t.v3f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 1, 7) %t, target("dx.Sampler", 1) %s, <3 x float> %coord, float %ref, <2 x i32> zeroinitializer)
      %explicit = call float @llvm.dx.resource.samplecmplevelzero.f32.tdx.Texture_v4f32_0_0_1_7t.tdx.Sampler_1t.v3f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 1, 7) %t, target("dx.Sampler", 1) %s, <3 x float> %coord, float %ref, <2 x i32> zeroinitializer)
      %clamped = call float @llvm.dx.resource.samplecmp.clamp.f32.tdx.Texture_v4f32_0_0_1_7t.tdx.Sampler_1t.v3f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 1, 7) %t, target("dx.Sampler", 1) %s, <3 x float> %coord, float %ref, <2 x i32> zeroinitializer, float %clamp)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %implicit, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %explicit, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %clamped, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 1, 7) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_1_7t(i32)
    declare target("dx.Sampler", 1) @llvm.dx.resource.handlefromheap.tdx.Sampler_1t(i32)
    declare float @llvm.dx.resource.samplecmp.f32.tdx.Texture_v4f32_0_0_1_7t.tdx.Sampler_1t.v3f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 1, 7), target("dx.Sampler", 1), <3 x float>, float, <2 x i32>)
    declare float @llvm.dx.resource.samplecmplevelzero.f32.tdx.Texture_v4f32_0_0_1_7t.tdx.Sampler_1t.v3f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 1, 7), target("dx.Sampler", 1), <3 x float>, float, <2 x i32>)
    declare float @llvm.dx.resource.samplecmp.clamp.f32.tdx.Texture_v4f32_0_0_1_7t.tdx.Sampler_1t.v3f32.v2i32(target("dx.Texture", <4 x float>, 0, 0, 1, 7), target("dx.Sampler", 1), <3 x float>, float, <2 x i32>, float)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  // Mip-major storage, with complementary layer depths at each mip.
  std::vector<float> Texels(42, 0.25f);
  std::fill(Texels.begin() + 16, Texels.begin() + 36, 0.75f);
  Texels[41] = 0.75f;
  FemeImageSubresourceLayout Mips[] = {
      {0, 16, 64, 0}, {128, 8, 16, 0}, {160, 4, 4, 0}};
  FemeImageDescriptor Image{};
  Image.Data = Texels.data();
  Image.SizeInBytes = Texels.size() * sizeof(float);
  Image.Dimension = static_cast<uint32_t>(ImageDimension::Texture2DArray);
  Image.Format = static_cast<uint32_t>(ResourceFormat::R32_FLOAT);
  Image.Width = Image.Height = 4;
  Image.Depth = Image.PlaneCount = Image.SampleCount = 1;
  Image.ArrayLayers = 2;
  Image.MipLevels = Image.MipLayoutCount = 3;
  Image.MipLayouts = Mips;
  Image.Flags = FEME_IMAGE_SAMPLED;
  FemeSamplerDescriptor Sampler{};
  Sampler.Flags = FEME_SAMPLER_COMPARE_ENABLE;
  Sampler.CompareFunc = static_cast<uint32_t>(SamplerCompareFunc::Less);
  Sampler.MaxLod = 2.0f;
  Sampler.AddressU = Sampler.AddressV =
      static_cast<uint32_t>(SamplerAddressMode::ClampToEdge);

  auto Input = makeFloatInput(0);
  auto Output = makeFloatOutput(1);
  Input.ComponentCount = 4;
  Output.ComponentCount = 3;
  EntrySignature Sig;
  Sig.Elements = {Input, Output};
  FemeStageElement InputElement{};
  InputElement.ComponentCount = 4;
  InputElement.RowCount = 1;
  InputElement.InvocationStride = 16;
  InputElement.ComponentStride = 4;
  FemeStageLayout InputLayout{};
  InputLayout.Elements = &InputElement;
  InputLayout.ElementCount = 1;
  FemeStageElement OutputElements[2]{};
  OutputElements[1].ElementID = 1;
  OutputElements[1].ComponentCount = 3;
  OutputElements[1].RowCount = 1;
  OutputElements[1].InvocationStride = 12;
  OutputElements[1].ComponentStride = 4;
  FemeStageLayout OutputLayout{};
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 2;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_TRUE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (unsigned QuadCount : {1u, 3u}) {
      SCOPED_TRACE(testing::Message()
                   << "wave=" << WaveSize << " quads=" << QuadCount);
      std::vector<float> Inputs(16 * QuadCount);
      for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
        Inputs[Lane * 4] = (Lane & 1) ? 0.5f : 0.0f;
        Inputs[Lane * 4 + 1] = ((Lane ^ (Lane >> 1)) & 1) ? 1.0f : 0.0f;
        Inputs[Lane * 4 + 2] = Lane / 4 == 1   ? 0.125f
                               : Lane / 4 == 2 ? 0.875f
                                               : 0.5f;
        Inputs[Lane * 4 + 3] = (Lane & 2) ? 0.0f : 2.0f;
      }
      std::vector<float> Outputs(12 * QuadCount + 2, -42.0f);
      std::vector<FemeFragmentInvocation> Invocations(QuadCount);
      std::vector<FemeFragmentResult> Results(QuadCount);
      for (auto &Invocation : Invocations) {
        Invocation.LiveMask = 0xf;
        Invocation.SideEffectMask = 0x5;
      }
      FragmentResources Resources;
      Resources.ImageHeap = ArrayRef<FemeImageDescriptor>(&Image, 1);
      Resources.SamplerHeap = ArrayRef<FemeSamplerDescriptor>(&Sampler, 1);
      Resources.InputLayout = &InputLayout;
      Resources.Inputs = Inputs.data();
      Resources.OutputLayout = &OutputLayout;
      Resources.Outputs = Outputs.data() + 1;
      Resources.Invocations = Invocations;
      Resources.Results = Results;
      auto Prepared =
          PreparedFragmentBatch::create((*Stage)->getResourceInfo(), Resources);
      for (unsigned Repeat = 0; Repeat < 2; ++Repeat) {
        for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane)
          Inputs[Lane * 4 + 3] = ((Lane + Repeat * 2) & 2) ? 0.0f : 2.0f;
        std::fill(Outputs.begin(), Outputs.end(), -42.0f);
        ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
        EXPECT_EQ(Outputs.front(), -42.0f);
        EXPECT_EQ(Outputs.back(), -42.0f);
        for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
          float Layer = Inputs[Lane * 4 + 1];
          float Ref = Inputs[Lane * 4 + 2];
          float Implicit = Ref < (Layer == 0 ? 0.75f : 0.25f);
          float Explicit = Ref < (Layer == 0 ? 0.25f : 0.75f);
          float Clamped = Inputs[Lane * 4 + 3] == 2.0f ? Explicit : Implicit;
          EXPECT_EQ(Outputs[1 + Lane * 3], (Lane & 1) ? -42.0f : Implicit);
          EXPECT_EQ(Outputs[2 + Lane * 3], (Lane & 1) ? -42.0f : Explicit);
          EXPECT_EQ(Outputs[3 + Lane * 3], (Lane & 1) ? -42.0f : Clamped);
        }
        for (const auto &Result : Results) {
          EXPECT_EQ(Result.LiveMask, 0xfu);
          EXPECT_EQ(Result.SideEffectMask, 0x5u);
        }
      }
    }
  }
}

TEST(CompiledStageTest, Fragment1DComparisonsUseSpatialDerivativesAndClamp) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %u = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %layer = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %ref = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %clamp = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 3, i32 0)
      %c0 = insertelement <2 x float> poison, float %u, i32 0
      %coord = insertelement <2 x float> %c0, float %layer, i32 1
      %t = call target("dx.Texture", <4 x float>, 0, 0, 1, 1) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_1_1t(i32 0)
      %a = call target("dx.Texture", <4 x float>, 0, 0, 1, 6) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_1_6t(i32 1)
      %s = call target("dx.Sampler", 1) @llvm.dx.resource.handlefromheap.tdx.Sampler_1t(i32 0)
      %implicit = call float @llvm.dx.resource.samplecmp.f32.tdx.Texture_v4f32_0_0_1_1t.tdx.Sampler_1t.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 1, 1) %t, target("dx.Sampler", 1) %s, float %u, float %ref, i32 -1)
      %explicit = call float @llvm.dx.resource.samplecmplevelzero.f32.tdx.Texture_v4f32_0_0_1_1t.tdx.Sampler_1t.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 1, 1) %t, target("dx.Sampler", 1) %s, float %u, float %ref, i32 -1)
      %clamped = call float @llvm.dx.resource.samplecmp.clamp.f32.tdx.Texture_v4f32_0_0_1_1t.tdx.Sampler_1t.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 1, 1) %t, target("dx.Sampler", 1) %s, float %u, float %ref, i32 -1, float %clamp)
      %array = call float @llvm.dx.resource.samplecmp.f32.tdx.Texture_v4f32_0_0_1_6t.tdx.Sampler_1t.v2f32.i32(target("dx.Texture", <4 x float>, 0, 0, 1, 6) %a, target("dx.Sampler", 1) %s, <2 x float> %coord, float %ref, i32 -1)
      %arrayzero = call float @llvm.dx.resource.samplecmplevelzero.f32.tdx.Texture_v4f32_0_0_1_6t.tdx.Sampler_1t.v2f32.i32(target("dx.Texture", <4 x float>, 0, 0, 1, 6) %a, target("dx.Sampler", 1) %s, <2 x float> %coord, float %ref, i32 -1)
      %arrayclamp = call float @llvm.dx.resource.samplecmp.clamp.f32.tdx.Texture_v4f32_0_0_1_6t.tdx.Sampler_1t.v2f32.i32(target("dx.Texture", <4 x float>, 0, 0, 1, 6) %a, target("dx.Sampler", 1) %s, <2 x float> %coord, float %ref, i32 -1, float %clamp)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %implicit, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 1, float %explicit, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 2, float %clamped, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %array, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %arrayzero, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float %arrayclamp, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 1, 1) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_1_1t(i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 1, 6) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_1_6t(i32)
    declare target("dx.Sampler", 1) @llvm.dx.resource.handlefromheap.tdx.Sampler_1t(i32)
    declare float @llvm.dx.resource.samplecmp.f32.tdx.Texture_v4f32_0_0_1_1t.tdx.Sampler_1t.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 1, 1), target("dx.Sampler", 1), float, float, i32)
    declare float @llvm.dx.resource.samplecmplevelzero.f32.tdx.Texture_v4f32_0_0_1_1t.tdx.Sampler_1t.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 1, 1), target("dx.Sampler", 1), float, float, i32)
    declare float @llvm.dx.resource.samplecmp.clamp.f32.tdx.Texture_v4f32_0_0_1_1t.tdx.Sampler_1t.f32.i32(target("dx.Texture", <4 x float>, 0, 0, 1, 1), target("dx.Sampler", 1), float, float, i32, float)
    declare float @llvm.dx.resource.samplecmp.f32.tdx.Texture_v4f32_0_0_1_6t.tdx.Sampler_1t.v2f32.i32(target("dx.Texture", <4 x float>, 0, 0, 1, 6), target("dx.Sampler", 1), <2 x float>, float, i32)
    declare float @llvm.dx.resource.samplecmplevelzero.f32.tdx.Texture_v4f32_0_0_1_6t.tdx.Sampler_1t.v2f32.i32(target("dx.Texture", <4 x float>, 0, 0, 1, 6), target("dx.Sampler", 1), <2 x float>, float, i32)
    declare float @llvm.dx.resource.samplecmp.clamp.f32.tdx.Texture_v4f32_0_0_1_6t.tdx.Sampler_1t.v2f32.i32(target("dx.Texture", <4 x float>, 0, 0, 1, 6), target("dx.Sampler", 1), <2 x float>, float, i32, float)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  float PlainTexels[] = {0.25f, 0.25f, 0.25f, 0.25f, 0.75f, 0.75f, 0.25f};
  float ArrayTexels[] = {0.25f, 0.25f, 0.25f, 0.25f, 0.75f, 0.75f, 0.75f,
                         0.75f, 0.75f, 0.75f, 0.25f, 0.25f, 0.25f, 0.75f};
  FemeImageSubresourceLayout PlainMips[] = {
      {0, 16, 16, 0}, {16, 8, 8, 0}, {24, 4, 4, 0}};
  FemeImageSubresourceLayout ArrayMips[] = {
      {0, 16, 16, 0}, {32, 8, 8, 0}, {48, 4, 4, 0}};
  FemeImageDescriptor Images[2]{};
  Images[0].Data = PlainTexels;
  Images[0].SizeInBytes = sizeof(PlainTexels);
  Images[0].Dimension = static_cast<uint32_t>(ImageDimension::Texture1D);
  Images[0].Format = static_cast<uint32_t>(ResourceFormat::R32_FLOAT);
  Images[0].Width = 4;
  Images[0].Height = Images[0].Depth = Images[0].ArrayLayers =
      Images[0].PlaneCount = Images[0].SampleCount = 1;
  Images[0].MipLevels = Images[0].MipLayoutCount = 3;
  Images[0].MipLayouts = PlainMips;
  Images[0].Flags = FEME_IMAGE_SAMPLED;
  Images[1] = Images[0];
  Images[1].Data = ArrayTexels;
  Images[1].SizeInBytes = sizeof(ArrayTexels);
  Images[1].Dimension = static_cast<uint32_t>(ImageDimension::Texture1DArray);
  Images[1].ArrayLayers = 2;
  Images[1].MipLayouts = ArrayMips;
  FemeSamplerDescriptor Sampler{};
  Sampler.Flags = FEME_SAMPLER_COMPARE_ENABLE;
  Sampler.CompareFunc = static_cast<uint32_t>(SamplerCompareFunc::Less);
  Sampler.MaxLod = 2.0f;
  Sampler.AddressU = static_cast<uint32_t>(SamplerAddressMode::ClampToEdge);

  auto Input = makeFloatInput(0);
  auto PlainOutput = makeFloatOutput(1);
  auto ArrayOutput = makeFloatOutput(2);
  Input.ComponentCount = 4;
  PlainOutput.ComponentCount = ArrayOutput.ComponentCount = 3;
  EntrySignature Sig;
  Sig.Elements = {Input, PlainOutput, ArrayOutput};
  FemeStageElement InputElement{};
  InputElement.ComponentCount = 4;
  InputElement.RowCount = 1;
  InputElement.InvocationStride = 16;
  InputElement.ComponentStride = 4;
  FemeStageLayout InputLayout{};
  InputLayout.Elements = &InputElement;
  InputLayout.ElementCount = 1;
  FemeStageElement OutputElements[3]{};
  for (unsigned ID : {1u, 2u}) {
    OutputElements[ID].ElementID = ID;
    OutputElements[ID].ComponentCount = 3;
    OutputElements[ID].RowCount = 1;
    OutputElements[ID].InvocationStride = 24;
    OutputElements[ID].ComponentStride = 4;
    OutputElements[ID].DataOffset = (ID - 1) * 12;
  }
  FemeStageLayout OutputLayout{};
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 3;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_TRUE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (unsigned QuadCount : {1u, 3u})
      for (bool Vertical : {false, true}) {
        SCOPED_TRACE(testing::Message()
                     << "wave=" << WaveSize << " quads=" << QuadCount
                     << " vertical=" << Vertical);
        std::vector<float> Inputs(16 * QuadCount);
        for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
          Inputs[Lane * 4] = (Lane & (Vertical ? 2 : 1)) ? 0.5f : 0.0f;
          Inputs[Lane * 4 + 1] = ((Lane ^ (Lane >> 1)) & 1) ? 1.0f : 0.0f;
          Inputs[Lane * 4 + 2] = Lane / 4 == 1   ? 0.125f
                                 : Lane / 4 == 2 ? 0.875f
                                                 : 0.5f;
        }
        std::vector<float> Outputs(24 * QuadCount + 2, -42.0f);
        std::vector<FemeFragmentInvocation> Invocations(QuadCount);
        std::vector<FemeFragmentResult> Results(QuadCount);
        for (auto &Invocation : Invocations) {
          Invocation.LiveMask = 0xf;
          Invocation.SideEffectMask = 0x5;
        }
        FragmentResources Resources;
        Resources.ImageHeap = Images;
        Resources.SamplerHeap = ArrayRef<FemeSamplerDescriptor>(&Sampler, 1);
        Resources.InputLayout = &InputLayout;
        Resources.Inputs = Inputs.data();
        Resources.OutputLayout = &OutputLayout;
        Resources.Outputs = Outputs.data() + 1;
        Resources.Invocations = Invocations;
        Resources.Results = Results;
        auto Prepared = PreparedFragmentBatch::create(
            (*Stage)->getResourceInfo(), Resources);
        for (unsigned Repeat = 0; Repeat < 2; ++Repeat) {
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane)
            Inputs[Lane * 4 + 3] = ((Lane + Repeat * 2) & 2) ? 0.0f : 2.0f;
          std::fill(Outputs.begin(), Outputs.end(), -42.0f);
          ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
          EXPECT_EQ(Outputs.front(), -42.0f);
          EXPECT_EQ(Outputs.back(), -42.0f);
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
            float Ref = Inputs[Lane * 4 + 2];
            bool Layer = Inputs[Lane * 4 + 1] != 0;
            bool Clamped = Inputs[Lane * 4 + 3] == 2.0f;
            bool Expected[] = {Ref < 0.75f,
                               Ref < 0.25f,
                               Ref < (Clamped ? 0.25f : 0.75f),
                               Ref < (Layer ? 0.25f : 0.75f),
                               Ref < (Layer ? 0.75f : 0.25f),
                               Ref < ((Layer != Clamped) ? 0.25f : 0.75f)};
            for (unsigned Component = 0; Component < 6; ++Component)
              EXPECT_EQ(Outputs[1 + Lane * 6 + Component],
                        (Lane & 1) ? -42.0f : Expected[Component]);
          }
          for (const auto &Result : Results) {
            EXPECT_EQ(Result.LiveMask, 0xfu);
            EXPECT_EQ(Result.SideEffectMask, 0x5u);
          }
        }
      }
  }
}

TEST(CompiledStageTest, FragmentCubeComparisonsSelectFaceElementAndMip) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %x = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %y = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 1, i32 0)
      %z = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 2, i32 0)
      %layer = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 0, i32 0)
      %ref = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 1, i32 0)
      %clamp = call float @feme.stage.input.load.f32(i32 1, i32 0, i32 2, i32 0)
      %d0 = insertelement <3 x float> poison, float %x, i32 0
      %d1 = insertelement <3 x float> %d0, float %y, i32 1
      %dir = insertelement <3 x float> %d1, float %z, i32 2
      %a0 = insertelement <4 x float> poison, float %x, i32 0
      %a1 = insertelement <4 x float> %a0, float %y, i32 1
      %a2 = insertelement <4 x float> %a1, float %z, i32 2
      %coord = insertelement <4 x float> %a2, float %layer, i32 3
      %t = call target("dx.Texture", <4 x float>, 0, 0, 1, 5) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_1_5t(i32 0)
      %a = call target("dx.Texture", <4 x float>, 0, 0, 1, 9) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_1_9t(i32 1)
      %s = call target("dx.Sampler", 1) @llvm.dx.resource.handlefromheap.tdx.Sampler_1t(i32 0)
      %implicit = call float @llvm.dx.resource.samplecmp.f32.tdx.Texture_v4f32_0_0_1_5t.tdx.Sampler_1t.v3f32.i32(target("dx.Texture", <4 x float>, 0, 0, 1, 5) %t, target("dx.Sampler", 1) %s, <3 x float> %dir, float %ref, i32 poison)
      %explicit = call float @llvm.dx.resource.samplecmplevelzero.f32.tdx.Texture_v4f32_0_0_1_5t.tdx.Sampler_1t.v3f32.i32(target("dx.Texture", <4 x float>, 0, 0, 1, 5) %t, target("dx.Sampler", 1) %s, <3 x float> %dir, float %ref, i32 poison)
      %clamped = call float @llvm.dx.resource.samplecmp.clamp.f32.tdx.Texture_v4f32_0_0_1_5t.tdx.Sampler_1t.v3f32.i32(target("dx.Texture", <4 x float>, 0, 0, 1, 5) %t, target("dx.Sampler", 1) %s, <3 x float> %dir, float %ref, i32 poison, float %clamp)
      %array = call float @llvm.dx.resource.samplecmp.f32.tdx.Texture_v4f32_0_0_1_9t.tdx.Sampler_1t.v4f32.i32(target("dx.Texture", <4 x float>, 0, 0, 1, 9) %a, target("dx.Sampler", 1) %s, <4 x float> %coord, float %ref, i32 poison)
      %arrayzero = call float @llvm.dx.resource.samplecmplevelzero.f32.tdx.Texture_v4f32_0_0_1_9t.tdx.Sampler_1t.v4f32.i32(target("dx.Texture", <4 x float>, 0, 0, 1, 9) %a, target("dx.Sampler", 1) %s, <4 x float> %coord, float %ref, i32 poison)
      %arrayclamp = call float @llvm.dx.resource.samplecmp.clamp.f32.tdx.Texture_v4f32_0_0_1_9t.tdx.Sampler_1t.v4f32.i32(target("dx.Texture", <4 x float>, 0, 0, 1, 9) %a, target("dx.Sampler", 1) %s, <4 x float> %coord, float %ref, i32 poison, float %clamp)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %implicit, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 1, float %explicit, i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 2, float %clamped, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %array, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 1, float %arrayzero, i32 0)
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 2, float %arrayclamp, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 1, 5) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_1_5t(i32)
    declare target("dx.Texture", <4 x float>, 0, 0, 1, 9) @llvm.dx.resource.handlefromheap.tdx.Texture_v4f32_0_0_1_9t(i32)
    declare target("dx.Sampler", 1) @llvm.dx.resource.handlefromheap.tdx.Sampler_1t(i32)
    declare float @llvm.dx.resource.samplecmp.f32.tdx.Texture_v4f32_0_0_1_5t.tdx.Sampler_1t.v3f32.i32(target("dx.Texture", <4 x float>, 0, 0, 1, 5), target("dx.Sampler", 1), <3 x float>, float, i32)
    declare float @llvm.dx.resource.samplecmplevelzero.f32.tdx.Texture_v4f32_0_0_1_5t.tdx.Sampler_1t.v3f32.i32(target("dx.Texture", <4 x float>, 0, 0, 1, 5), target("dx.Sampler", 1), <3 x float>, float, i32)
    declare float @llvm.dx.resource.samplecmp.clamp.f32.tdx.Texture_v4f32_0_0_1_5t.tdx.Sampler_1t.v3f32.i32(target("dx.Texture", <4 x float>, 0, 0, 1, 5), target("dx.Sampler", 1), <3 x float>, float, i32, float)
    declare float @llvm.dx.resource.samplecmp.f32.tdx.Texture_v4f32_0_0_1_9t.tdx.Sampler_1t.v4f32.i32(target("dx.Texture", <4 x float>, 0, 0, 1, 9), target("dx.Sampler", 1), <4 x float>, float, i32)
    declare float @llvm.dx.resource.samplecmplevelzero.f32.tdx.Texture_v4f32_0_0_1_9t.tdx.Sampler_1t.v4f32.i32(target("dx.Texture", <4 x float>, 0, 0, 1, 9), target("dx.Sampler", 1), <4 x float>, float, i32)
    declare float @llvm.dx.resource.samplecmp.clamp.f32.tdx.Texture_v4f32_0_0_1_9t.tdx.Sampler_1t.v4f32.i32(target("dx.Texture", <4 x float>, 0, 0, 1, 9), target("dx.Sampler", 1), <4 x float>, float, i32, float)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  std::vector<float> CubeTexels(126);
  std::vector<float> ArrayTexels(252);
  unsigned CubeOffset = 0, ArrayOffset = 0;
  for (unsigned Mip = 0; Mip < 3; ++Mip) {
    unsigned FaceTexels = (4u >> Mip) * (4u >> Mip);
    for (unsigned Face = 0; Face < 12; ++Face) {
      float Base = float(Face % 6 + 1) / 8.0f;
      float Depth = Base + (((Mip == 1) != (Face >= 6)) ? 0.03125f : -0.03125f);
      std::fill_n(ArrayTexels.begin() + ArrayOffset + Face * FaceTexels,
                  FaceTexels, Depth);
      if (Face < 6)
        std::fill_n(CubeTexels.begin() + CubeOffset + Face * FaceTexels,
                    FaceTexels, Depth);
    }
    CubeOffset += 6 * FaceTexels;
    ArrayOffset += 12 * FaceTexels;
  }
  FemeImageSubresourceLayout CubeMips[] = {
      {0, 16, 64, 0}, {384, 8, 16, 0}, {480, 4, 4, 0}};
  FemeImageSubresourceLayout ArrayMips[] = {
      {0, 16, 64, 0}, {768, 8, 16, 0}, {960, 4, 4, 0}};
  FemeImageDescriptor Images[2]{};
  Images[0].Data = CubeTexels.data();
  Images[0].SizeInBytes = CubeTexels.size() * sizeof(float);
  Images[0].Dimension = static_cast<uint32_t>(ImageDimension::TextureCube);
  Images[0].Format = static_cast<uint32_t>(ResourceFormat::R32_FLOAT);
  Images[0].Width = Images[0].Height = 4;
  Images[0].Depth = Images[0].PlaneCount = Images[0].SampleCount = 1;
  Images[0].ArrayLayers = 6;
  Images[0].MipLevels = Images[0].MipLayoutCount = 3;
  Images[0].MipLayouts = CubeMips;
  Images[0].Flags = FEME_IMAGE_SAMPLED;
  Images[1] = Images[0];
  Images[1].Data = ArrayTexels.data();
  Images[1].SizeInBytes = ArrayTexels.size() * sizeof(float);
  Images[1].Dimension = static_cast<uint32_t>(ImageDimension::TextureCubeArray);
  Images[1].ArrayLayers = 12;
  Images[1].MipLayouts = ArrayMips;
  FemeSamplerDescriptor Sampler{};
  Sampler.Flags = FEME_SAMPLER_COMPARE_ENABLE;
  Sampler.CompareFunc = static_cast<uint32_t>(SamplerCompareFunc::Less);
  Sampler.MaxLod = 2.0f;
  Sampler.AddressU = Sampler.AddressV =
      static_cast<uint32_t>(SamplerAddressMode::ClampToEdge);

  EntrySignature Sig;
  for (unsigned ID = 0; ID < 4; ++ID) {
    auto Element = ID < 2 ? makeFloatInput(ID) : makeFloatOutput(ID);
    Element.ComponentCount = 3;
    Sig.Elements.push_back(Element);
  }
  FemeStageElement InputElements[2]{};
  FemeStageElement OutputElements[4]{};
  for (unsigned I = 0; I < 2; ++I) {
    InputElements[I].ElementID = I;
    InputElements[I].ComponentCount = 3;
    InputElements[I].RowCount = 1;
    InputElements[I].InvocationStride = 24;
    InputElements[I].ComponentStride = 4;
    InputElements[I].DataOffset = I * 12;
    OutputElements[I + 2] = InputElements[I];
    OutputElements[I + 2].ElementID = I + 2;
  }
  FemeStageLayout InputLayout{};
  InputLayout.Elements = InputElements;
  InputLayout.ElementCount = 2;
  FemeStageLayout OutputLayout{};
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 4;
  for (unsigned WaveSize : {4u, 8u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    EXPECT_TRUE((*Stage)->getResourceInfo().UsesSamplerHeap);
    for (unsigned QuadCount : {1u, 3u})
      for (unsigned Face = 0; Face < 6; ++Face)
        for (bool Vertical : {false, true}) {
          SCOPED_TRACE(testing::Message()
                       << "wave=" << WaveSize << " quads=" << QuadCount
                       << " face=" << Face << " vertical=" << Vertical);
          float Base = float(Face + 1) / 8.0f;
          std::vector<float> Inputs(24 * QuadCount);
          for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
            Inputs[Lane * 6 + Face / 2] = (Face & 1) ? -1.0f : 1.0f;
            Inputs[Lane * 6 + (Face / 2 + 1) % 3] =
                (Lane & (Vertical ? 2 : 1)) ? 0.5f : -0.5f;
            Inputs[Lane * 6 + 3] = ((Lane ^ (Lane >> 1)) & 1) ? 1.0f : 0.0f;
            Inputs[Lane * 6 + 4] = Base + (Lane / 4 == 1   ? -0.0625f
                                           : Lane / 4 == 2 ? 0.0625f
                                                           : 0.0f);
          }
          std::vector<float> Outputs(24 * QuadCount + 2, -42.0f);
          std::vector<FemeFragmentInvocation> Invocations(QuadCount);
          std::vector<FemeFragmentResult> Results(QuadCount);
          for (auto &Invocation : Invocations) {
            Invocation.LiveMask = 0xf;
            Invocation.SideEffectMask = 0x5;
          }
          FragmentResources Resources;
          Resources.ImageHeap = Images;
          Resources.SamplerHeap = ArrayRef<FemeSamplerDescriptor>(&Sampler, 1);
          Resources.InputLayout = &InputLayout;
          Resources.Inputs = Inputs.data();
          Resources.OutputLayout = &OutputLayout;
          Resources.Outputs = Outputs.data() + 1;
          Resources.Invocations = Invocations;
          Resources.Results = Results;
          auto Prepared = PreparedFragmentBatch::create(
              (*Stage)->getResourceInfo(), Resources);
          for (unsigned Repeat = 0; Repeat < 2; ++Repeat) {
            for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane)
              Inputs[Lane * 6 + 5] = ((Lane + Repeat * 2) & 2) ? 0.0f : 2.0f;
            std::fill(Outputs.begin(), Outputs.end(), -42.0f);
            ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
            EXPECT_EQ(Outputs.front(), -42.0f);
            EXPECT_EQ(Outputs.back(), -42.0f);
            for (unsigned Lane = 0; Lane < 4 * QuadCount; ++Lane) {
              float Ref = Inputs[Lane * 6 + 4];
              bool Layer = Inputs[Lane * 6 + 3] != 0;
              bool Clamped = Inputs[Lane * 6 + 5] == 2.0f;
              bool Expected[] = {
                  Ref < Base + 0.03125f,
                  Ref < Base - 0.03125f,
                  Ref < Base + (Clamped ? -0.03125f : 0.03125f),
                  Ref < Base + (Layer ? -0.03125f : 0.03125f),
                  Ref < Base + (Layer ? 0.03125f : -0.03125f),
                  Ref < Base + ((Layer != Clamped) ? -0.03125f : 0.03125f)};
              for (unsigned Component = 0; Component < 6; ++Component)
                EXPECT_EQ(Outputs[1 + Lane * 6 + Component],
                          (Lane & 1) ? -42.0f : Expected[Component]);
            }
            for (const auto &Result : Results) {
              EXPECT_EQ(Result.LiveMask, 0xfu);
              EXPECT_EQ(Result.SideEffectMask, 0x5u);
            }
          }
        }
  }
}

TEST(CompiledStageTest, InvokePatchRunsStageAwarePath) {
  Context Ctx;
  EntrySignature Sig;
  Sig.Elements = {makeFloatInput(0), makeOutputControlPointIDInput(1),
                  makeFloatOutput(2)};
  Expected<std::unique_ptr<CompiledStage>> Stage = compileGraphicsStage(
      Ctx, HullShaderIR, "hs_main", Sig, ShaderStage::Hull, 4);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  EXPECT_EQ((*Stage)->getStage(), ShaderStage::Hull);

  FemeStageElement InputElements[2] = {};
  InputElements[0].ElementID = 0;
  InputElements[0].FirstComponent = 0;
  InputElements[0].ComponentCount = 1;
  InputElements[0].RowCount = 1;
  InputElements[0].InvocationStride = 4;
  InputElements[1].ElementID = 1;
  FemeStageLayout InputLayout{};
  InputLayout.Elements = InputElements;
  InputLayout.ElementCount = 2;

  FemeStageElement OutputElements[3] = {};
  OutputElements[2].ElementID = 2;
  OutputElements[2].FirstComponent = 0;
  OutputElements[2].ComponentCount = 1;
  OutputElements[2].RowCount = 1;
  OutputElements[2].InvocationStride = 4;
  FemeStageLayout OutputLayout{};
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 3;

  std::vector<float> Inputs = {1.0f, 2.0f, 3.0f};
  std::vector<float> Outputs(3, -1.0f);

  PatchResources Resources;
  Resources.InputLayout = &InputLayout;
  Resources.Inputs = Inputs.data();
  Resources.OutputLayout = &OutputLayout;
  Resources.Outputs = Outputs.data();
  Resources.OutputControlPointCount = 3;
  PreparedPatchBatch Prepared =
      PreparedPatchBatch::create((*Stage)->getResourceInfo(), Resources);

  ASSERT_THAT_ERROR((*Stage)->invokePatch(Prepared), Succeeded());
  EXPECT_EQ(Outputs[0], 2.0f);
  EXPECT_EQ(Outputs[1], 4.0f);
  EXPECT_EQ(Outputs[2], 6.0f);

  StageArtifactInfo Artifact = (*Stage)->getArtifactInfo();
  EXPECT_EQ(Artifact.Stage, ShaderStage::Hull);
  EXPECT_FALSE(Artifact.Signature.empty());
}

TEST(CompiledStageTest, InvokePatchConstantRunsStageAwarePath) {
  Context Ctx;
  EntrySignature Sig;
  Sig.Elements = {makeFloatInput(0), makeFloatPatchOutput(1)};
  Expected<std::unique_ptr<CompiledStage>> Stage = compileGraphicsStage(
      Ctx, PatchConstantShaderIR, "pc_main", Sig, ShaderStage::Hull, 4);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  EXPECT_EQ((*Stage)->getStage(), ShaderStage::Hull);

  FemeStageElement InputElements[1] = {};
  InputElements[0].ElementID = 0;
  InputElements[0].FirstComponent = 0;
  InputElements[0].ComponentCount = 1;
  InputElements[0].RowCount = 1;
  InputElements[0].InvocationStride = 4;
  FemeStageLayout InputLayout{};
  InputLayout.Elements = InputElements;
  InputLayout.ElementCount = 1;

  FemeStageElement OutputElements[2] = {};
  OutputElements[1].ElementID = 1;
  OutputElements[1].FirstComponent = 0;
  OutputElements[1].ComponentCount = 1;
  OutputElements[1].RowCount = 1;
  OutputElements[1].InvocationStride = 4;
  FemeStageLayout OutputLayout{};
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 2;

  // Two output control points' worth of the completed `OutputPatch`.
  std::vector<float> Inputs = {5.0f, 7.0f};
  std::vector<float> Outputs(1, -1.0f);

  PatchConstantResources Resources;
  Resources.InputLayout = &InputLayout;
  Resources.Inputs = Inputs.data();
  Resources.OutputLayout = &OutputLayout;
  Resources.Outputs = Outputs.data();
  Resources.OutputControlPointCount = 2;
  PreparedPatchConstantBatch Prepared = PreparedPatchConstantBatch::create(
      (*Stage)->getResourceInfo(), Resources);

  ASSERT_THAT_ERROR((*Stage)->invokePatchConstant(Prepared), Succeeded());
  EXPECT_EQ(Outputs[0], 12.0f);

  StageArtifactInfo Artifact = (*Stage)->getArtifactInfo();
  EXPECT_EQ(Artifact.Stage, ShaderStage::Hull);
  EXPECT_FALSE(Artifact.Signature.empty());
}

TEST(CompiledStageTest,
     TessellationPatchProgramCommitsExplicitIndexWithoutPatchConstants) {
  Context Ctx;
  EntrySignature Sig;
  Sig.Elements = {makeFloatOutput(0)};
  auto Stage = compileGraphicsStage(Ctx, R"(
    define void @pc_main() #0 {
      call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float 12.0, i32 3)
      ret void
    }
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="hull"
                      "feme.tessellation.patch_program" }
  )",
                                    "pc_main", Sig, ShaderStage::Hull, 4);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  auto Output = graphics::buildStageStorage(Sig, SignatureDirection::Output, 6);
  ASSERT_THAT_EXPECTED(Output, Succeeded());
  for (unsigned I = 0; I != 6; ++I)
    Output->writeFloat(0, 0, I, -999.0f);
  auto Layout = Output->layout();
  PatchConstantResources Resources;
  Resources.PerVertexOutputLayout = &Layout;
  Resources.PerVertexOutputs = Output->Data.data();
  Resources.OutputControlPointCount = 5;
  auto Prepared = PreparedPatchConstantBatch::create(
      (*Stage)->getResourceInfo(), Resources);
  ASSERT_THAT_ERROR((*Stage)->invokePatchConstant(Prepared), Succeeded());
  for (unsigned I = 0; I != 6; ++I)
    EXPECT_EQ(Output->readFloat(0, 0, I), I == 3 ? 12.0f : -999.0f);
}

TEST(CompiledStageTest, TessellationPatchProgramPreservesSixBarrierPhases) {
  for (unsigned Width : {4u, 8u}) {
    SCOPED_TRACE(Width);
    Context Ctx;
    SMDiagnostic Err;
    auto M = parseAssemblyString(R"(
      @id = external addrspace(7) constant i32, !spirv.Decorations !0
      @input = external addrspace(7) constant [32 x float], !spirv.Decorations !2
      @output = external addrspace(8) global [32 x float], !spirv.Decorations !2
      @patch = external addrspace(8) global float, !spirv.Decorations !4
      define void @main() #0 {
      entry:
        %local = alloca float
        %id = load i32, ptr addrspace(7) @id
        %in = getelementptr [32 x float], ptr addrspace(7) @input, i32 0, i32 %id
        %out = getelementptr [32 x float], ptr addrspace(8) @output, i32 0, i32 %id
        %v = load float, ptr addrspace(7) %in
        store float %v, ptr addrspace(8) %out
        store float 0.0, ptr addrspace(8) @patch
        call void @llvm.spv.all.memory.barrier.with.group.sync()
        %writer = icmp eq i32 %id, 5
        br i1 %writer, label %first.write, label %second
      first.write:
        store float 0.5, ptr addrspace(8) @patch
        br label %second
      second:
        call void @llvm.spv.all.memory.barrier.with.group.sync()
        %shared = load float, ptr addrspace(8) @patch
        %own = load float, ptr addrspace(8) %out
        %temp = fadd float %shared, %own
        store float %temp, ptr %local
        call void @llvm.spv.all.memory.barrier.with.group.sync()
        %last = icmp eq i32 %id, 31
        br i1 %last, label %last.write, label %fourth
      last.write:
        store float 31.0, ptr addrspace(8) @patch
        br label %fourth
      fourth:
        call void @llvm.spv.all.memory.barrier.with.group.sync()
        %saved = load float, ptr %local
        store float %saved, ptr addrspace(8) %out
        call void @llvm.spv.all.memory.barrier.with.group.sync()
        %next = add i32 %id, 1
        %neighbor = urem i32 %next, 32
        %other = getelementptr [32 x float], ptr addrspace(8) @output, i32 0, i32 %neighbor
        %read = load float, ptr addrspace(8) %other
        %sum = fadd float %temp, %read
        store float %sum, ptr %local
        call void @llvm.spv.all.memory.barrier.with.group.sync()
        %final = load float, ptr %local
        %scaled = fmul float %final, 0.25
        store float %scaled, ptr addrspace(8) %out
        ret void
      }
      declare void @llvm.spv.all.memory.barrier.with.group.sync()
      attributes #0 = { "feme.shader.stage"="hull"
                        "feme.entry.name"="control"
                        "feme.tessellation.output_control_points"="32" }
      !0 = !{!1}
      !1 = !{i32 11, i32 8}
      !2 = !{!3}
      !3 = !{i32 30, i32 0}
      !4 = !{!5, !6}
      !5 = !{i32 15}
      !6 = !{i32 30, i32 1}
    )",
                                 Err, Ctx.getLLVMContext());
    ASSERT_TRUE(M) << Err.getMessage().str();
    ModuleAnalysisManager MAM;
    graphics::CanonicalizeStagePass().run(*M, MAM);
    auto Sig = dxil::getEntrySignature(*M->getFunction("main.patchconstant"));
    ASSERT_TRUE(Sig);
    StageCompileOptions Opts;
    Opts.Stage = ShaderStage::Hull;
    Opts.EntryPoint = "control.patchconstant";
    Opts.WaveSize = Width;
    auto Stage = CompiledStage::create(
        Ctx, feme::Module::fromLLVMIR(std::move(M)), Opts);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    auto Inputs =
        graphics::buildStageStorage(*Sig, SignatureDirection::Input, 32);
    auto Outputs =
        graphics::buildStageStorage(*Sig, SignatureDirection::Output, 34);
    auto Patch =
        graphics::buildStageStorage(*Sig, SignatureDirection::PatchOutput, 1);
    ASSERT_THAT_EXPECTED(Inputs, Succeeded());
    ASSERT_THAT_EXPECTED(Outputs, Succeeded());
    ASSERT_THAT_EXPECTED(Patch, Succeeded());
    const SignatureElement *In =
        graphics::findElementByLocation(*Sig, SignatureDirection::Input, 0);
    const SignatureElement *Out =
        graphics::findElementByLocation(*Sig, SignatureDirection::Output, 0);
    const SignatureElement *PC = graphics::findElementByLocation(
        *Sig, SignatureDirection::PatchOutput, 1);
    ASSERT_NE(In, nullptr);
    ASSERT_NE(Out, nullptr);
    ASSERT_NE(PC, nullptr);
    auto InLayout = Inputs->layout();
    auto OutLayout = Outputs->layout();
    auto PatchLayout = Patch->layout();
    PatchConstantResources Resources;
    Resources.InputPatchLayout = &InLayout;
    Resources.InputPatch = Inputs->Data.data();
    Resources.InputPatchControlPointCount = 32;
    Resources.OutputLayout = &PatchLayout;
    Resources.Outputs = Patch->Data.data();
    Resources.PerVertexOutputLayout = &OutLayout;
    Resources.PerVertexOutputs = Outputs->Data.data();
    Resources.OutputControlPointCount = 32;
    auto Prepared = PreparedPatchConstantBatch::create(
        (*Stage)->getResourceInfo(), Resources);
    for (unsigned Round = 0; Round != 3; ++Round) {
      SCOPED_TRACE(Round);
      for (unsigned I = 0; I != 32; ++I)
        Inputs->writeFloat(In->ElementID, 0, I, float(I + Round * 4));
      for (unsigned I = 0; I != 34; ++I)
        Outputs->writeFloat(Out->ElementID, 0, I, -999.0f);
      ASSERT_THAT_ERROR((*Stage)->invokePatchConstant(Prepared), Succeeded());
      EXPECT_EQ(Patch->readFloat(PC->ElementID, 0, 0), 31.0f);
      for (unsigned I = 0; I != 32; ++I) {
        SCOPED_TRACE(I);
        float Expected = 0.25f * (1 + I + (I + 1) % 32 + Round * 8);
        EXPECT_EQ(Outputs->readFloat(Out->ElementID, 0, I), Expected);
      }
      EXPECT_EQ(Outputs->readFloat(Out->ElementID, 0, 32), -999.0f);
      EXPECT_EQ(Outputs->readFloat(Out->ElementID, 0, 33), -999.0f);
    }
  }
}

TEST(CompiledStageTest,
     InvokePatchConstantReadsInputPatchSeparatelyFromOutputPatch) {
  Context Ctx;
  EntrySignature Sig;
  Sig.Elements = {makeFloatInputPatchInput(0), makeFloatInput(1),
                  makeFloatPatchOutput(2)};
  Expected<std::unique_ptr<CompiledStage>> Stage =
      compileGraphicsStage(Ctx, PatchConstantShaderWithInputPatchIR, "pc_main",
                           Sig, ShaderStage::Hull, 4);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  EXPECT_EQ((*Stage)->getStage(), ShaderStage::Hull);

  FemeStageElement InputPatchElements[1] = {};
  InputPatchElements[0].ElementID = 0;
  InputPatchElements[0].FirstComponent = 0;
  InputPatchElements[0].ComponentCount = 1;
  InputPatchElements[0].RowCount = 1;
  InputPatchElements[0].InvocationStride = 4;
  FemeStageLayout InputPatchLayout{};
  InputPatchLayout.Elements = InputPatchElements;
  InputPatchLayout.ElementCount = 1;

  FemeStageElement InputElements[2] = {};
  InputElements[1].ElementID = 1;
  InputElements[1].FirstComponent = 0;
  InputElements[1].ComponentCount = 1;
  InputElements[1].RowCount = 1;
  InputElements[1].InvocationStride = 4;
  FemeStageLayout InputLayout{};
  InputLayout.Elements = InputElements;
  InputLayout.ElementCount = 2;

  FemeStageElement OutputElements[3] = {};
  OutputElements[2].ElementID = 2;
  OutputElements[2].FirstComponent = 0;
  OutputElements[2].ComponentCount = 1;
  OutputElements[2].RowCount = 1;
  OutputElements[2].InvocationStride = 4;
  FemeStageLayout OutputLayout{};
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 3;

  // The original (pre-hull) input control point's own attribute...
  std::vector<float> InputPatch = {3.0f};
  // ... distinct from the completed output control point's attribute the
  // control-point phase produced.
  std::vector<float> Inputs = {10.0f};
  std::vector<float> Outputs(1, -1.0f);

  PatchConstantResources Resources;
  Resources.InputLayout = &InputLayout;
  Resources.Inputs = Inputs.data();
  Resources.InputPatchLayout = &InputPatchLayout;
  Resources.InputPatch = InputPatch.data();
  Resources.OutputLayout = &OutputLayout;
  Resources.Outputs = Outputs.data();
  Resources.OutputControlPointCount = 1;
  Resources.InputPatchControlPointCount = 1;
  PreparedPatchConstantBatch Prepared = PreparedPatchConstantBatch::create(
      (*Stage)->getResourceInfo(), Resources);

  ASSERT_THAT_ERROR((*Stage)->invokePatchConstant(Prepared), Succeeded());
  // 10.0 (OutputPatch) - 3.0 (InputPatch): reading the wrong block would
  // instead alias the two and produce 0.
  EXPECT_EQ(Outputs[0], 7.0f);

  StageArtifactInfo Artifact = (*Stage)->getArtifactInfo();
  EXPECT_EQ(Artifact.Stage, ShaderStage::Hull);
  EXPECT_FALSE(Artifact.Signature.empty());
}

TEST(CompiledStageTest, InvokeDomainRunsStageAwarePath) {
  Context Ctx;
  EntrySignature Sig;
  Sig.Elements = {makeFloatInput(0), makeDomainLocationInput(1),
                  makeFloatPatchInput(2), makeFloatOutput(3)};
  Expected<std::unique_ptr<CompiledStage>> Stage = compileGraphicsStage(
      Ctx, DomainShaderIR, "ds_main", Sig, ShaderStage::Domain, 4);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  EXPECT_EQ((*Stage)->getStage(), ShaderStage::Domain);

  // The completed patch's control points, indexed by control point.
  FemeStageElement InputElements[2] = {};
  InputElements[0].ElementID = 0;
  InputElements[0].FirstComponent = 0;
  InputElements[0].ComponentCount = 1;
  InputElements[0].RowCount = 1;
  InputElements[0].InvocationStride = 4;
  InputElements[1].ElementID = 1;
  FemeStageLayout InputLayout{};
  InputLayout.Elements = InputElements;
  InputLayout.ElementCount = 2;

  // The patch constants, addressed per patch rather than per invocation.
  FemeStageElement PatchConstantElements[3] = {};
  PatchConstantElements[2].ElementID = 2;
  PatchConstantElements[2].FirstComponent = 0;
  PatchConstantElements[2].ComponentCount = 1;
  PatchConstantElements[2].RowCount = 1;
  FemeStageLayout PatchConstantLayout{};
  PatchConstantLayout.Elements = PatchConstantElements;
  PatchConstantLayout.ElementCount = 3;

  FemeStageElement OutputElements[4] = {};
  OutputElements[3].ElementID = 3;
  OutputElements[3].FirstComponent = 0;
  OutputElements[3].ComponentCount = 1;
  OutputElements[3].RowCount = 1;
  OutputElements[3].InvocationStride = 4;
  FemeStageLayout OutputLayout{};
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 4;

  std::vector<float> Inputs = {2.0f, 6.0f};
  std::vector<float> PatchConstants = {10.0f};
  std::vector<float> Outputs(3, -1.0f);
  FemeDomainInvocation Invocations[3] = {};
  Invocations[0].DomainLocation[0] = 0.0f;
  Invocations[1].DomainLocation[0] = 0.5f;
  Invocations[2].DomainLocation[0] = 1.0f;

  DomainResources Resources;
  Resources.InputLayout = &InputLayout;
  Resources.Inputs = Inputs.data();
  Resources.PatchConstantLayout = &PatchConstantLayout;
  Resources.PatchConstants = PatchConstants.data();
  Resources.OutputLayout = &OutputLayout;
  Resources.Outputs = Outputs.data();
  Resources.Invocations = Invocations;
  Resources.OutputControlPointCount = 2;
  PreparedDomainBatch Prepared =
      PreparedDomainBatch::create((*Stage)->getResourceInfo(), Resources);

  ASSERT_THAT_ERROR((*Stage)->invokeDomain(Prepared), Succeeded());
  // lerp(2, 6, u) * 10, evaluated at u = 0, 0.5 and 1.
  EXPECT_EQ(Outputs[0], 20.0f);
  EXPECT_EQ(Outputs[1], 40.0f);
  EXPECT_EQ(Outputs[2], 60.0f);

  StageArtifactInfo Artifact = (*Stage)->getArtifactInfo();
  EXPECT_EQ(Artifact.Stage, ShaderStage::Domain);
  EXPECT_FALSE(Artifact.Signature.empty());
}

Expected<sys::OwningMemoryBlock> allocateWithGuardPage() {
  unsigned PageSize = sys::Process::getPageSizeEstimate();
  std::error_code EC;
  sys::OwningMemoryBlock Memory(sys::Memory::allocateMappedMemory(
      2 * PageSize, nullptr, sys::Memory::MF_READ | sys::Memory::MF_WRITE, EC));
  if (EC)
    return createStringError(EC, "allocating guarded stage storage");
  void *Guard =
      static_cast<uint8_t *>(Memory.base()) + Memory.allocatedSize() - PageSize;
#if defined(_WIN32)
  DWORD OldProtection;
  if (!VirtualProtect(Guard, PageSize, PAGE_NOACCESS, &OldProtection))
    EC = std::error_code(static_cast<int>(GetLastError()),
                         std::system_category());
#else
  if (mprotect(Guard, PageSize, PROT_NONE))
    EC = std::error_code(errno, std::generic_category());
#endif
  if (EC)
    return createStringError(EC, "protecting stage storage guard page");
  return std::move(Memory);
}

TEST(CompiledStageTest, PartialDomainWavesDoNotAccessPastGuardedStorage) {
  constexpr char IR[] = R"(
    define void @ds_main() #0 {
      %u = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %p = call i32 @feme.stage.input.load.i32(i32 1, i32 0, i32 0, i32 0)
      %v = call i32 @feme.stage.input.load.i32(i32 2, i32 0, i32 0, i32 0)
      %sum = add i32 %p, %v
      %f = uitofp i32 %sum to float
      %r = fadd float %u, %f
      call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %r, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare i32 @feme.stage.input.load.i32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="domain" }
  )";
  EntrySignature Sig;
  auto PrimitiveID = makeFloatInput(1);
  PrimitiveID.ComponentType = SignatureComponentType::UInt;
  PrimitiveID.SystemValue = SignatureSystemValue::PrimitiveID;
  auto ViewIndex = PrimitiveID;
  ViewIndex.ElementID = 2;
  ViewIndex.SystemValue = SignatureSystemValue::ViewIndex;
  Sig.Elements = {makeDomainLocationInput(0), PrimitiveID, ViewIndex,
                  makeFloatOutput(3)};
  FemeStageElement OutputElements[4] = {};
  OutputElements[3].ElementID = 3;
  OutputElements[3].ComponentCount = 1;
  OutputElements[3].RowCount = 1;
  OutputElements[3].InvocationStride = sizeof(float);
  FemeStageLayout OutputLayout{};
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 4;

  for (unsigned WaveSize : {4u, 8u, 16u, 32u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ds_main", Sig,
                                      ShaderStage::Domain, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    for (unsigned Count : {1u, 3u, 5u, 18u}) {
      SCOPED_TRACE(testing::Message()
                   << "wave=" << WaveSize << " count=" << Count);
      auto InvocationMemory = allocateWithGuardPage();
      auto OutputMemory = allocateWithGuardPage();
      ASSERT_THAT_EXPECTED(InvocationMemory, Succeeded());
      ASSERT_THAT_EXPECTED(OutputMemory, Succeeded());
      unsigned PageSize = sys::Process::getPageSizeEstimate();
      auto *Invocations = reinterpret_cast<FemeDomainInvocation *>(
          static_cast<uint8_t *>(InvocationMemory->base()) +
          InvocationMemory->allocatedSize() - PageSize -
          Count * sizeof(FemeDomainInvocation));
      auto *Outputs = reinterpret_cast<float *>(
          static_cast<uint8_t *>(OutputMemory->base()) +
          OutputMemory->allocatedSize() - PageSize - Count * sizeof(float));
      for (unsigned I = 0; I != Count; ++I) {
        new (&Invocations[I]) FemeDomainInvocation{};
        Invocations[I].DomainLocation[0] = I * 0.25f;
        Invocations[I].PrimitiveID = I + 10;
        Invocations[I].ViewIndex = I + 100;
        new (&Outputs[I]) float(-1.0f);
      }
      DomainResources Resources;
      Resources.Invocations =
          ArrayRef<FemeDomainInvocation>(Invocations, Count);
      Resources.OutputLayout = &OutputLayout;
      Resources.Outputs = Outputs;
      auto Prepared =
          PreparedDomainBatch::create((*Stage)->getResourceInfo(), Resources);
      ASSERT_THAT_ERROR((*Stage)->invokeDomain(Prepared), Succeeded());
      for (unsigned I = 0; I != Count; ++I)
        EXPECT_FLOAT_EQ(Outputs[I], 110.0f + I * 2.25f);
    }
  }
}

TEST(CompiledStageTest, PartialFragmentWavesDoNotAccessPastGuardedStorage) {
  constexpr char IR[] = R"(
    define void @ps_main() #0 {
      %in = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %in, i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    attributes #0 = { "feme.shader.stage"="fragment" }
  )";
  EntrySignature Sig;
  Sig.Elements = {makeFloatInput(0), makeFloatOutput(1)};
  FemeStageElement InputElement{};
  InputElement.ComponentCount = 1;
  InputElement.RowCount = 1;
  InputElement.InvocationStride = sizeof(float);
  FemeStageLayout InputLayout{};
  InputLayout.Elements = &InputElement;
  InputLayout.ElementCount = 1;
  FemeStageElement OutputElements[2] = {};
  OutputElements[1] = InputElement;
  OutputElements[1].ElementID = 1;
  FemeStageLayout OutputLayout{};
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 2;

  for (unsigned WaveSize : {4u, 8u, 16u, 32u}) {
    Context Ctx;
    auto Stage = compileGraphicsStage(Ctx, IR, "ps_main", Sig,
                                      ShaderStage::Fragment, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());
    for (unsigned QuadCount : {1u, 3u, 5u}) {
      SCOPED_TRACE(testing::Message()
                   << "wave=" << WaveSize << " quads=" << QuadCount);
      auto InvocationMemory = allocateWithGuardPage();
      auto ResultMemory = allocateWithGuardPage();
      auto InputMemory = allocateWithGuardPage();
      auto OutputMemory = allocateWithGuardPage();
      ASSERT_THAT_EXPECTED(InvocationMemory, Succeeded());
      ASSERT_THAT_EXPECTED(ResultMemory, Succeeded());
      ASSERT_THAT_EXPECTED(InputMemory, Succeeded());
      ASSERT_THAT_EXPECTED(OutputMemory, Succeeded());
      auto Tail = [](const sys::OwningMemoryBlock &Memory, size_t Bytes) {
        return static_cast<uint8_t *>(Memory.base()) + Memory.allocatedSize() -
               sys::Process::getPageSizeEstimate() - Bytes;
      };
      auto *Invocations = reinterpret_cast<FemeFragmentInvocation *>(
          Tail(*InvocationMemory, QuadCount * sizeof(FemeFragmentInvocation)));
      auto *Results = reinterpret_cast<FemeFragmentResult *>(
          Tail(*ResultMemory, QuadCount * sizeof(FemeFragmentResult)));
      auto *Inputs = reinterpret_cast<float *>(
          Tail(*InputMemory, QuadCount * 4 * sizeof(float)));
      auto *Outputs = reinterpret_cast<float *>(
          Tail(*OutputMemory, QuadCount * 4 * sizeof(float)));
      for (unsigned Q = 0; Q != QuadCount; ++Q) {
        new (&Invocations[Q]) FemeFragmentInvocation{};
        bool Live = QuadCount == 1 || Q + 1 != QuadCount;
        Invocations[Q].LiveMask = Live ? 0xf : 0;
        Invocations[Q].SideEffectMask = Live ? 0x7 : 0;
        new (&Results[Q]) FemeFragmentResult{};
        Results[Q].LiveMask = Results[Q].SideEffectMask = 0xf;
        for (unsigned Lane = 0; Lane != 4; ++Lane) {
          new (&Inputs[Q * 4 + Lane]) float(Q * 20.0f + (Lane / 2) * 10.0f +
                                            (Lane % 2));
          new (&Outputs[Q * 4 + Lane]) float(-1.0f);
        }
      }
      FragmentResources Resources;
      Resources.InputLayout = &InputLayout;
      Resources.Inputs = Inputs;
      Resources.OutputLayout = &OutputLayout;
      Resources.Outputs = Outputs;
      Resources.Invocations =
          ArrayRef<FemeFragmentInvocation>(Invocations, QuadCount);
      Resources.Results =
          MutableArrayRef<FemeFragmentResult>(Results, QuadCount);
      auto Prepared =
          PreparedFragmentBatch::create((*Stage)->getResourceInfo(), Resources);
      ASSERT_THAT_ERROR((*Stage)->invokeFragments(Prepared), Succeeded());
      for (unsigned Q = 0; Q != QuadCount; ++Q) {
        EXPECT_EQ(Results[Q].LiveMask, Invocations[Q].LiveMask);
        EXPECT_EQ(Results[Q].SideEffectMask, Invocations[Q].SideEffectMask);
        for (unsigned Lane = 0; Lane != 4; ++Lane)
          EXPECT_FLOAT_EQ(Outputs[Q * 4 + Lane],
                          (Invocations[Q].SideEffectMask & (1u << Lane))
                              ? Inputs[Q * 4 + Lane]
                              : -1.0f);
      }
    }
  }
}

// One input vertex per primitive (`VerticesPerPrimitive` == 1): scales that
// vertex's own attribute (element 0) by `SV_PrimitiveID` (element 1) and
// emits/cuts a single-vertex strip onto stream 0 -- covers input load,
// `SV_PrimitiveID`, output store, `emit`, and `cut` lowering all at once
// (see GeometryWrapper.cpp).
constexpr char GeometryShaderIR[] = R"(
  define void @gs_main() #0 {
    %v = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %pid = call i32 @feme.stage.input.load.i32(i32 1, i32 0, i32 0, i32 0)
    %pidf = uitofp i32 %pid to float
    %r = fmul float %v, %pidf
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %r, i32 0)
    call void @feme.stage.stream.emit(i32 0)
    call void @feme.stage.stream.cut(i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare i32 @feme.stage.input.load.i32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  declare void @feme.stage.stream.emit(i32)
  declare void @feme.stage.stream.cut(i32)
  attributes #0 = { "feme.shader.stage"="geometry" }
)";

SignatureElement makePrimitiveIDInput(uint32_t ElementID) {
  SignatureElement Elt;
  Elt.ElementID = ElementID;
  Elt.Direction = SignatureDirection::Input;
  Elt.SystemValue = SignatureSystemValue::PrimitiveID;
  Elt.ComponentType = SignatureComponentType::UInt;
  Elt.BitWidth = 32;
  return Elt;
}

// (Roadmap H5d-a) One input vertex per primitive: scales that vertex's own
// attribute (element 0) by `10 * SV_PrimitiveID + gl_InvocationID` (elements
// 1/2), distinguishing the two system values from each other -- covers
// `InvocationID` input-load lowering (see GeometryWrapper.cpp's
// `lowerGeometryInvocationID`), which a shader declaring
// `layout(invocations = N)` for `N > 1` needs to tell its own repeated
// invocations of the same primitive apart.
constexpr char GeometryInvocationIDShaderIR[] = R"(
  define void @gs_main() #0 {
    %v = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    %pid = call i32 @feme.stage.input.load.i32(i32 1, i32 0, i32 0, i32 0)
    %iid = call i32 @feme.stage.input.load.i32(i32 2, i32 0, i32 0, i32 0)
    %pid10 = mul i32 %pid, 10
    %key = add i32 %pid10, %iid
    %keyf = uitofp i32 %key to float
    %r = fmul float %v, %keyf
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %r, i32 0)
    call void @feme.stage.stream.emit(i32 0)
    call void @feme.stage.stream.cut(i32 0)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare i32 @feme.stage.input.load.i32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  declare void @feme.stage.stream.emit(i32)
  declare void @feme.stage.stream.cut(i32)
  attributes #0 = { "feme.shader.stage"="geometry" }
)";

SignatureElement makeInvocationIDInput(uint32_t ElementID) {
  SignatureElement Elt;
  Elt.ElementID = ElementID;
  Elt.Direction = SignatureDirection::Input;
  Elt.SystemValue = SignatureSystemValue::InvocationID;
  Elt.ComponentType = SignatureComponentType::UInt;
  Elt.BitWidth = 32;
  return Elt;
}

TEST(CompiledStageTest, InvokeGeometryReadsInvocationIDDistinctFromPrimitiveID) {
  Context Ctx;
  EntrySignature Sig;
  Sig.Elements = {makeFloatInput(0), makePrimitiveIDInput(1),
                  makeInvocationIDInput(2), makeFloatOutput(3)};
  Expected<std::unique_ptr<CompiledStage>> Stage =
      compileGraphicsStage(Ctx, GeometryInvocationIDShaderIR, "gs_main", Sig,
                          ShaderStage::Geometry, 4);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());

  FemeStageElement InputElements[1] = {};
  InputElements[0].ElementID = 0;
  InputElements[0].FirstComponent = 0;
  InputElements[0].ComponentCount = 1;
  InputElements[0].RowCount = 1;
  InputElements[0].InvocationStride = 4;
  FemeStageLayout InputLayout{};
  InputLayout.Elements = InputElements;
  InputLayout.ElementCount = 1;

  FemeStageElement OutputElements[4] = {};
  OutputElements[3].ElementID = 3;
  OutputElements[3].FirstComponent = 0;
  OutputElements[3].ComponentCount = 1;
  OutputElements[3].RowCount = 1;
  OutputElements[3].InvocationStride = 4;
  FemeStageLayout OutputLayout{};
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 4;

  // Two primitives, each run twice (`GeometryState::Invocations` == 2):
  // every row shares its primitive's own single input vertex, but carries a
  // distinct `InvocationID`.
  constexpr uint32_t RowCount = 4;
  constexpr uint32_t MaxVerticesPerStream = 1;
  constexpr uint32_t OutputScalarsPerVertex = 1;

  std::vector<float> Inputs = {10.0f, 10.0f, 20.0f, 20.0f};
  std::vector<float> Outputs(RowCount, -1.0f);
  FemeGeometryInvocation Invocations[RowCount] = {};
  Invocations[0].PrimitiveID = 2;
  Invocations[0].InvocationID = 0;
  Invocations[1].PrimitiveID = 2;
  Invocations[1].InvocationID = 1;
  Invocations[2].PrimitiveID = 5;
  Invocations[2].InvocationID = 0;
  Invocations[3].PrimitiveID = 5;
  Invocations[3].InvocationID = 1;

  std::vector<float> EmittedVertices(RowCount * MaxVerticesPerStream *
                                        OutputScalarsPerVertex,
                                    0.0f);
  std::vector<uint32_t> EmittedVertexCounts(RowCount, 0);
  std::vector<uint8_t> StripEndsAfter(RowCount * MaxVerticesPerStream, 0);

  GeometryResources Resources;
  Resources.InputLayout = &InputLayout;
  Resources.Inputs = Inputs.data();
  Resources.OutputLayout = &OutputLayout;
  Resources.Outputs = Outputs.data();
  Resources.Invocations = Invocations;
  Resources.VerticesPerPrimitive = 1;
  Resources.MaxVerticesPerStream = MaxVerticesPerStream;
  Resources.OutputScalarsPerVertex = OutputScalarsPerVertex;
  Resources.EmittedVertices = EmittedVertices;
  Resources.EmittedVertexCounts = EmittedVertexCounts;
  Resources.StripEndsAfter = StripEndsAfter;
  PreparedGeometryBatch Prepared =
      PreparedGeometryBatch::create((*Stage)->getResourceInfo(), Resources);

  ASSERT_THAT_ERROR((*Stage)->invokeGeometry(Prepared), Succeeded());
  // row 0: 10 * (10*2 + 0) == 200; row 1: 10 * (10*2 + 1) == 210;
  // row 2: 20 * (10*5 + 0) == 1000; row 3: 20 * (10*5 + 1) == 1020.
  EXPECT_EQ(EmittedVertices[0], 200.0f);
  EXPECT_EQ(EmittedVertices[1], 210.0f);
  EXPECT_EQ(EmittedVertices[2], 1000.0f);
  EXPECT_EQ(EmittedVertices[3], 1020.0f);
}

TEST(CompiledStageTest, InvokeGeometryRunsStageAwarePath) {
  Context Ctx;
  EntrySignature Sig;
  Sig.Elements = {makeFloatInput(0), makePrimitiveIDInput(1),
                  makeFloatOutput(2)};
  Expected<std::unique_ptr<CompiledStage>> Stage = compileGraphicsStage(
      Ctx, GeometryShaderIR, "gs_main", Sig, ShaderStage::Geometry, 4);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  EXPECT_EQ((*Stage)->getStage(), ShaderStage::Geometry);

  FemeStageElement InputElements[1] = {};
  InputElements[0].ElementID = 0;
  InputElements[0].FirstComponent = 0;
  InputElements[0].ComponentCount = 1;
  InputElements[0].RowCount = 1;
  InputElements[0].InvocationStride = 4;
  FemeStageLayout InputLayout{};
  InputLayout.Elements = InputElements;
  InputLayout.ElementCount = 1;

  FemeStageElement OutputElements[3] = {};
  OutputElements[2].ElementID = 2;
  OutputElements[2].FirstComponent = 0;
  OutputElements[2].ComponentCount = 1;
  OutputElements[2].RowCount = 1;
  OutputElements[2].InvocationStride = 4;
  FemeStageLayout OutputLayout{};
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 3;

  constexpr uint32_t PrimitiveCount = 2;
  constexpr uint32_t MaxVerticesPerStream = 2;
  constexpr uint32_t OutputScalarsPerVertex = 1;

  std::vector<float> Inputs = {10.0f, 20.0f};
  std::vector<float> Outputs(PrimitiveCount, -1.0f);
  FemeGeometryInvocation Invocations[PrimitiveCount] = {};
  Invocations[0].PrimitiveID = 2;
  Invocations[1].PrimitiveID = 3;

  std::vector<float> EmittedVertices(
      PrimitiveCount * MaxVerticesPerStream * OutputScalarsPerVertex, 0.0f);
  std::vector<uint32_t> EmittedVertexCounts(PrimitiveCount, 0);
  std::vector<uint8_t> StripEndsAfter(PrimitiveCount * MaxVerticesPerStream, 0);

  GeometryResources Resources;
  Resources.InputLayout = &InputLayout;
  Resources.Inputs = Inputs.data();
  Resources.OutputLayout = &OutputLayout;
  Resources.Outputs = Outputs.data();
  Resources.Invocations = Invocations;
  Resources.VerticesPerPrimitive = 1;
  Resources.MaxVerticesPerStream = MaxVerticesPerStream;
  Resources.OutputScalarsPerVertex = OutputScalarsPerVertex;
  Resources.EmittedVertices = EmittedVertices;
  Resources.EmittedVertexCounts = EmittedVertexCounts;
  Resources.StripEndsAfter = StripEndsAfter;
  PreparedGeometryBatch Prepared =
      PreparedGeometryBatch::create((*Stage)->getResourceInfo(), Resources);

  ASSERT_THAT_ERROR((*Stage)->invokeGeometry(Prepared), Succeeded());
  // 10 * 2 and 20 * 3: one vertex emitted (and immediately cut into its own
  // strip) per primitive.
  EXPECT_EQ(EmittedVertexCounts[0], 1u);
  EXPECT_EQ(EmittedVertexCounts[1], 1u);
  EXPECT_EQ(EmittedVertices[0 * MaxVerticesPerStream], 20.0f);
  EXPECT_EQ(EmittedVertices[1 * MaxVerticesPerStream], 60.0f);
  EXPECT_TRUE(StripEndsAfter[0 * MaxVerticesPerStream]);
  EXPECT_TRUE(StripEndsAfter[1 * MaxVerticesPerStream]);

  StageArtifactInfo Artifact = (*Stage)->getArtifactInfo();
  EXPECT_EQ(Artifact.Stage, ShaderStage::Geometry);
  EXPECT_FALSE(Artifact.Signature.empty());
}

// (Roadmap H21e) One input vertex per primitive: emits that vertex's own
// attribute (element 0) unchanged onto stream 0, and `10x` it onto stream
// 1, cutting both -- covers `lowerGeometryStreamEmit`/`Cut`'s own
// `[0, StreamCount)` addressing end to end (each stream's own
// `EmittedVertices`/`EmittedVertexCounts`/`StripEndsAfter` sub-range must
// be written independently of the other's).
constexpr char GeometryMultiStreamShaderIR[] = R"(
  define void @gs_main() #0 {
    %v = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
    call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %v, i32 0)
    call void @feme.stage.stream.emit(i32 0)
    call void @feme.stage.stream.cut(i32 0)
    %v10 = fmul float %v, 10.0
    call void @feme.stage.output.store.f32(i32 3, i32 0, i32 0, float %v10, i32 0)
    call void @feme.stage.stream.emit(i32 1)
    call void @feme.stage.stream.cut(i32 1)
    ret void
  }
  declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  declare void @feme.stage.stream.emit(i32)
  declare void @feme.stage.stream.cut(i32)
  attributes #0 = { "feme.shader.stage"="geometry" }
)";

TEST(CompiledStageTest, InvokeGeometryCapturesIndependentStreams) {
  Context Ctx;
  EntrySignature Sig;
  SignatureElement Stream0Out = makeFloatOutput(2);
  Stream0Out.Stream = 0;
  SignatureElement Stream1Out = makeFloatOutput(3);
  Stream1Out.Stream = 1;
  Sig.Elements = {makeFloatInput(0), Stream0Out, Stream1Out};
  Expected<std::unique_ptr<CompiledStage>> Stage =
      compileGraphicsStage(Ctx, GeometryMultiStreamShaderIR, "gs_main", Sig,
                           ShaderStage::Geometry, 4);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());

  FemeStageElement InputElements[1] = {};
  InputElements[0].ElementID = 0;
  InputElements[0].FirstComponent = 0;
  InputElements[0].ComponentCount = 1;
  InputElements[0].RowCount = 1;
  InputElements[0].InvocationStride = 4;
  FemeStageLayout InputLayout{};
  InputLayout.Elements = InputElements;
  InputLayout.ElementCount = 1;

  FemeStageElement OutputElements[4] = {};
  OutputElements[2].ElementID = 2;
  OutputElements[2].FirstComponent = 0;
  OutputElements[2].ComponentCount = 1;
  OutputElements[2].RowCount = 1;
  OutputElements[2].InvocationStride = 4;
  OutputElements[3].ElementID = 3;
  OutputElements[3].FirstComponent = 0;
  OutputElements[3].ComponentCount = 1;
  OutputElements[3].RowCount = 1;
  OutputElements[3].InvocationStride = 4;
  FemeStageLayout OutputLayout{};
  OutputLayout.Elements = OutputElements;
  OutputLayout.ElementCount = 4;

  constexpr uint32_t PrimitiveCount = 2;
  constexpr uint32_t StreamCount = 2;
  constexpr uint32_t MaxVerticesPerStream = 2;
  constexpr uint32_t OutputScalarsPerVertex = 1;

  std::vector<float> Inputs = {5.0f, 7.0f};
  std::vector<float> Outputs(PrimitiveCount * 2, -1.0f);
  FemeGeometryInvocation Invocations[PrimitiveCount] = {};

  std::vector<float> EmittedVertices(PrimitiveCount * StreamCount *
                                         MaxVerticesPerStream *
                                         OutputScalarsPerVertex,
                                     0.0f);
  std::vector<uint32_t> EmittedVertexCounts(PrimitiveCount * StreamCount, 0);
  std::vector<uint8_t> StripEndsAfter(
      PrimitiveCount * StreamCount * MaxVerticesPerStream, 0);

  GeometryResources Resources;
  Resources.InputLayout = &InputLayout;
  Resources.Inputs = Inputs.data();
  Resources.OutputLayout = &OutputLayout;
  Resources.Outputs = Outputs.data();
  Resources.Invocations = Invocations;
  Resources.VerticesPerPrimitive = 1;
  Resources.MaxVerticesPerStream = MaxVerticesPerStream;
  Resources.OutputScalarsPerVertex = OutputScalarsPerVertex;
  Resources.StreamCount = StreamCount;
  Resources.EmittedVertices = EmittedVertices;
  Resources.EmittedVertexCounts = EmittedVertexCounts;
  Resources.StripEndsAfter = StripEndsAfter;
  PreparedGeometryBatch Prepared =
      PreparedGeometryBatch::create((*Stage)->getResourceInfo(), Resources);

  ASSERT_THAT_ERROR((*Stage)->invokeGeometry(Prepared), Succeeded());

  auto Slot = [&](uint32_t Primitive, uint32_t Stream) {
    return Primitive * StreamCount + Stream;
  };
  EXPECT_EQ(EmittedVertexCounts[Slot(0, 0)], 1u);
  EXPECT_EQ(EmittedVertexCounts[Slot(0, 1)], 1u);
  EXPECT_EQ(EmittedVertexCounts[Slot(1, 0)], 1u);
  EXPECT_EQ(EmittedVertexCounts[Slot(1, 1)], 1u);
  EXPECT_EQ(EmittedVertices[Slot(0, 0) * MaxVerticesPerStream], 5.0f);
  EXPECT_EQ(EmittedVertices[Slot(0, 1) * MaxVerticesPerStream], 50.0f);
  EXPECT_EQ(EmittedVertices[Slot(1, 0) * MaxVerticesPerStream], 7.0f);
  EXPECT_EQ(EmittedVertices[Slot(1, 1) * MaxVerticesPerStream], 70.0f);
  EXPECT_TRUE(StripEndsAfter[Slot(0, 0) * MaxVerticesPerStream]);
  EXPECT_TRUE(StripEndsAfter[Slot(0, 1) * MaxVerticesPerStream]);
  EXPECT_TRUE(StripEndsAfter[Slot(1, 0) * MaxVerticesPerStream]);
  EXPECT_TRUE(StripEndsAfter[Slot(1, 1) * MaxVerticesPerStream]);
}

// Roadmap H6c: a mesh entry point dispatches as a bounded workgroup exactly
// like compute, so `feme::cpu::EntryWrapperPass` -- the same group loop,
// groupshared allocation and barrier-region splitting compute already
// uses -- builds its `feme_cpu_entry_<name>` unmodified (see Pipeline.cpp's
// wrapper-selection comment). This writes `GroupID.x` into groupshared,
// barriers, reads it back, doubles it, and stores the result into a bound
// buffer -- covers `FemeMeshArgs`' shared `Resources`/`GroupID`/
// `GroupShared` prefix reaching a real compiled mesh entry point exactly
// the way it already reaches a compute one.
constexpr char MeshGroupSharedBarrierShaderIR[] = R"(
  @shared = internal addrspace(3) global [4 x i32] undef
  define void @ms_main() #0 {
    %h = call target("dx.RawBuffer", i8, 1, 0)
        @llvm.dx.resource.handlefromheap(i32 0)
    %gid = call i32 @llvm.dx.group.id(i32 0)
    %ptr = getelementptr inbounds [4 x i32], ptr addrspace(3) @shared, i32 0, i32 0
    store i32 %gid, ptr addrspace(3) %ptr
    call void @llvm.dx.group.memory.barrier.with.group.sync()
    %val = load i32, ptr addrspace(3) %ptr
    %doubled = mul i32 %val, 2
    %offset = mul i32 %gid, 4
    call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %h, i32 %offset, i32 poison, i32 %doubled)
    ret void
  }
  declare target("dx.RawBuffer", i8, 1, 0)
      @llvm.dx.resource.handlefromheap(i32)
  declare void @llvm.dx.resource.store.rawbuffer.i32(
      target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
  declare i32 @llvm.dx.group.id(i32)
  declare void @llvm.dx.group.memory.barrier.with.group.sync()
  attributes #0 = { "hlsl.shader"="mesh" "hlsl.numthreads"="1,1,1" }
)";

// Same shape as `MeshGroupSharedBarrierShaderIR`, tagged as the task
// (amplification) stage instead -- `MeshState`'s own file comment notes the
// task stage dispatches the same bounded-workgroup way mesh does.
constexpr char TaskGroupSharedBarrierShaderIR[] = R"(
  @shared = internal addrspace(3) global [4 x i32] undef
  define void @ts_main() #0 {
    %h = call target("dx.RawBuffer", i8, 1, 0)
        @llvm.dx.resource.handlefromheap(i32 0)
    %gid = call i32 @llvm.dx.group.id(i32 0)
    %ptr = getelementptr inbounds [4 x i32], ptr addrspace(3) @shared, i32 0, i32 0
    store i32 %gid, ptr addrspace(3) %ptr
    call void @llvm.dx.group.memory.barrier.with.group.sync()
    %val = load i32, ptr addrspace(3) %ptr
    %doubled = mul i32 %val, 2
    %offset = mul i32 %gid, 4
    call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %h, i32 %offset, i32 poison, i32 %doubled)
    ret void
  }
  declare target("dx.RawBuffer", i8, 1, 0)
      @llvm.dx.resource.handlefromheap(i32)
  declare void @llvm.dx.resource.store.rawbuffer.i32(
      target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
  declare i32 @llvm.dx.group.id(i32)
  declare void @llvm.dx.group.memory.barrier.with.group.sync()
  attributes #0 = { "hlsl.shader"="amplification" "hlsl.numthreads"="1,1,1" }
)";

Expected<std::unique_ptr<CompiledStage>>
compileStage(Context &Ctx, StringRef IR, ShaderStage Stage,
            unsigned WaveSize = 4) {
  SMDiagnostic Err;
  auto LLVMMod = parseAssemblyString(IR, Err, Ctx.getLLVMContext());
  if (!LLVMMod)
    return createStringError(inconvertibleErrorCode(), "parse error: %s",
                             Err.getMessage().str().c_str());
  feme::Module Mod = feme::Module::fromLLVMIR(std::move(LLVMMod));
  StageCompileOptions Opts;
  Opts.Stage = Stage;
  Opts.WaveSize = WaveSize;
  return CompiledStage::create(Ctx, std::move(Mod), Opts);
}

TEST(CompiledStageTest, InvokeMeshReusesComputeGroupSharedAndBarrierLowering) {
  Context Ctx;
  Expected<std::unique_ptr<CompiledStage>> Stage =
      compileStage(Ctx, MeshGroupSharedBarrierShaderIR, ShaderStage::Mesh);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  EXPECT_EQ((*Stage)->getStage(), ShaderStage::Mesh);

  std::vector<int32_t> Buffer(4, -1);
  FemeDescriptor Desc{};
  Desc.Data = Buffer.data();
  Desc.SizeInBytes = Buffer.size() * sizeof(int32_t);
  Desc.Kind = static_cast<uint32_t>(ResourceKind::Raw);
  Desc.Flags = FEME_DESCRIPTOR_UAV;

  MeshResources Resources;
  Resources.ResourceHeap = ArrayRef<FemeDescriptor>(&Desc, 1);
  Resources.GroupID = {2, 0, 0};
  Resources.GroupCount = {4, 1, 1};
  std::vector<uint8_t> GroupShared(16, 0);
  Resources.GroupShared = GroupShared;
  PreparedMeshBatch Prepared =
      PreparedMeshBatch::create((*Stage)->getResourceInfo(), Resources);

  ASSERT_THAT_ERROR((*Stage)->invokeMesh(Prepared), Succeeded());
  // Group 2 writes 2 (its own GroupID) doubled, i.e. 4, at its own slot.
  EXPECT_EQ(Buffer, (std::vector<int32_t>{-1, -1, 4, -1}));
}

TEST(CompiledStageTest, InvokeMeshRejectsANonMeshStage) {
  Context Ctx;
  Expected<std::unique_ptr<CompiledStage>> Stage =
      compile(Ctx); // ordinary compute stage.
  ASSERT_THAT_EXPECTED(Stage, Succeeded());

  MeshResources Resources;
  PreparedMeshBatch Prepared =
      PreparedMeshBatch::create((*Stage)->getResourceInfo(), Resources);
  EXPECT_THAT_ERROR((*Stage)->invokeMesh(Prepared), Failed());
}

// Roadmap H6c-a-a: a mesh entry's own canonicalized (H6b-shaped)
// `feme.stage.output.store` with a dynamic `Vertex` operand (here, this
// workgroup's own `GroupID`, standing in for a real `SetMeshOutputsEXT`-
// bounded per-vertex loop variable) reaches `MeshOutputWrapperPass`'s new
// lowering, through `EntryWrapperPass`'s reused compute-style group-loop
// wrapper, and lands in `FemeMeshArgs::VertexOutputs` -- the same buffer
// `feme::graphics::Executor::runMeshWorkgroup`'s already-built
// `MeshOutputBuilder` consumer (Executor.cpp) reads from.
constexpr char MeshOutputStoreShaderIR[] = R"(
  define void @ms_main() #0 {
    %gid = call i32 @llvm.dx.group.id(i32 0)
    %gidf = uitofp i32 %gid to float
    call void @feme.stage.output.store.f32(i32 0, i32 0, i32 0, float %gidf, i32 %gid)
    ret void
  }
  declare i32 @llvm.dx.group.id(i32)
  declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
  attributes #0 = { "hlsl.shader"="mesh" "hlsl.numthreads"="1,1,1" }
)";

Expected<std::unique_ptr<CompiledStage>>
compileMeshStage(Context &Ctx, StringRef IR, StringRef EntryName,
                 const EntrySignature &Sig) {
  SMDiagnostic Err;
  auto LLVMMod = parseAssemblyString(IR, Err, Ctx.getLLVMContext());
  if (!LLVMMod)
    return createStringError(inconvertibleErrorCode(), "parse error: %s",
                             Err.getMessage().str().c_str());
  dxil::setEntrySignature(*LLVMMod->getFunction(EntryName), Sig);
  feme::Module Mod = feme::Module::fromLLVMIR(std::move(LLVMMod));
  StageCompileOptions Opts;
  Opts.Stage = ShaderStage::Mesh;
  Opts.WaveSize = 4;
  return CompiledStage::create(Ctx, std::move(Mod), Opts);
}

TEST(CompiledStageTest, InvokeMeshWritesPerVertexOutputStore) {
  Context Ctx;
  EntrySignature Sig;
  SignatureElement Elt;
  Elt.ElementID = 0;
  Elt.Direction = SignatureDirection::Output;
  Elt.ComponentType = SignatureComponentType::Float;
  Elt.Frequency = SignatureFrequency::PerVertex;
  Sig.Elements = {Elt};

  Expected<std::unique_ptr<CompiledStage>> Stage =
      compileMeshStage(Ctx, MeshOutputStoreShaderIR, "ms_main", Sig);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  EXPECT_EQ((*Stage)->getStage(), ShaderStage::Mesh);

  FemeStageElement VertexOutputElements[1] = {};
  VertexOutputElements[0].ElementID = 0;
  VertexOutputElements[0].FirstComponent = 0;
  VertexOutputElements[0].ComponentCount = 1;
  VertexOutputElements[0].RowCount = 1;
  VertexOutputElements[0].InvocationStride = 4;
  FemeStageLayout VertexOutputLayout{};
  VertexOutputLayout.Elements = VertexOutputElements;
  VertexOutputLayout.ElementCount = 1;

  std::vector<float> VertexOutputs(4, -1.0f);

  MeshResources Resources;
  Resources.GroupID = {2, 0, 0};
  Resources.GroupCount = {4, 1, 1};
  Resources.MaxOutputVertices = 4;
  Resources.VertexOutputLayout = &VertexOutputLayout;
  Resources.VertexOutputs = MutableArrayRef<uint8_t>(
      reinterpret_cast<uint8_t *>(VertexOutputs.data()),
      VertexOutputs.size() * sizeof(float));
  PreparedMeshBatch Prepared =
      PreparedMeshBatch::create((*Stage)->getResourceInfo(), Resources);

  ASSERT_THAT_ERROR((*Stage)->invokeMesh(Prepared), Succeeded());
  // This group's own workgroup (GroupID 2) writes its own id, as a float,
  // at slot 2 of `VertexOutputs`; every other slot stays untouched.
  EXPECT_EQ(VertexOutputs, (std::vector<float>{-1.0f, -1.0f, 2.0f, -1.0f}));
}

// Roadmap H6c-a-a-i: a mesh entry's own canonicalized
// `feme.stage.set_mesh_outputs` -- the form SPIR-V's `SetMeshOutputsEXT`
// converts directly into at the MLIR conversion level
// (`SetMeshOutputsEXTConversionPattern`, SPIRVToLLVMPatterns.cpp) -- reaches
// `MeshOutputWrapperPass`'s new lowering and lands in `FemeMeshArgs::
// ActualVertexCount`/`ActualPrimitiveCount`: the real counts
// `feme::graphics::MeshOutputBuilder::assembleMeshlet` (H6d) trims a
// meshlet's own vertex/primitive arrays down to, instead of always reading
// 0 (the gap H6c-a-a's own closing re-run discovered).
constexpr char MeshSetOutputsShaderIR[] = R"(
  define void @ms_main() #0 {
    call void @feme.stage.set_mesh_outputs(i32 3, i32 1)
    ret void
  }
  declare void @feme.stage.set_mesh_outputs(i32, i32)
  attributes #0 = { "hlsl.shader"="mesh" "hlsl.numthreads"="1,1,1" }
)";

TEST(CompiledStageTest, InvokeMeshWritesSetMeshOutputs) {
  Context Ctx;
  EntrySignature Sig;

  Expected<std::unique_ptr<CompiledStage>> Stage =
      compileMeshStage(Ctx, MeshSetOutputsShaderIR, "ms_main", Sig);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  EXPECT_EQ((*Stage)->getStage(), ShaderStage::Mesh);

  uint32_t ActualVertexCount = 0xFFFFFFFFu;
  uint32_t ActualPrimitiveCount = 0xFFFFFFFFu;

  MeshResources Resources;
  Resources.GroupID = {0, 0, 0};
  Resources.GroupCount = {1, 1, 1};
  Resources.MaxOutputVertices = 64;
  Resources.MaxOutputPrimitives = 126;
  Resources.ActualVertexCount = &ActualVertexCount;
  Resources.ActualPrimitiveCount = &ActualPrimitiveCount;
  PreparedMeshBatch Prepared =
      PreparedMeshBatch::create((*Stage)->getResourceInfo(), Resources);

  ASSERT_THAT_ERROR((*Stage)->invokeMesh(Prepared), Succeeded());
  EXPECT_EQ(ActualVertexCount, 3u);
  EXPECT_EQ(ActualPrimitiveCount, 1u);
}

TEST(CompiledStageTest, InvokeTaskReusesComputeGroupSharedAndBarrierLowering) {
  Context Ctx;
  Expected<std::unique_ptr<CompiledStage>> Stage = compileStage(
      Ctx, TaskGroupSharedBarrierShaderIR, ShaderStage::Amplification);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  EXPECT_EQ((*Stage)->getStage(), ShaderStage::Amplification);

  std::vector<int32_t> Buffer(4, -1);
  FemeDescriptor Desc{};
  Desc.Data = Buffer.data();
  Desc.SizeInBytes = Buffer.size() * sizeof(int32_t);
  Desc.Kind = static_cast<uint32_t>(ResourceKind::Raw);
  Desc.Flags = FEME_DESCRIPTOR_UAV;

  TaskResources Resources;
  Resources.ResourceHeap = ArrayRef<FemeDescriptor>(&Desc, 1);
  Resources.GroupID = {3, 0, 0};
  Resources.GroupCount = {4, 1, 1};
  std::vector<uint8_t> GroupShared(16, 0);
  Resources.GroupShared = GroupShared;
  PreparedTaskBatch Prepared =
      PreparedTaskBatch::create((*Stage)->getResourceInfo(), Resources);

  ASSERT_THAT_ERROR((*Stage)->invokeTask(Prepared), Succeeded());
  // Group 3 writes 3 (its own GroupID) doubled, i.e. 6, at its own slot.
  EXPECT_EQ(Buffer, (std::vector<int32_t>{-1, -1, -1, 6}));
}

// Roadmap H6c-a-b: a task entry's own canonicalized (H6i-shaped)
// `feme.stage.task.payload.store` with a compile-time-constant `offset`
// operand reaches `TaskPayloadWrapperPass`'s new lowering, through
// `EntryWrapperPass`'s reused compute-style group-loop wrapper, and lands
// in `FemeTaskArgs::Payload` -- the same buffer
// `feme::graphics::Executor::executeDraws`'s `TaskPayloadBuilder` (wired in
// `Executor.cpp`) hands to every mesh workgroup this task workgroup's own
// `EmitMeshTasksEXT` request would dispatch, through `FemeMeshArgs::
// Payload`.
constexpr char TaskPayloadStoreShaderIR[] = R"(
  define void @as_main() #0 {
    call void @feme.stage.task.payload.store.i32(i32 4, i32 1234)
    ret void
  }
  declare void @feme.stage.task.payload.store.i32(i32, i32)
  attributes #0 = { "hlsl.shader"="amplification" "hlsl.numthreads"="1,1,1" }
)";

TEST(CompiledStageTest, InvokeTaskWritesPayloadStore) {
  Context Ctx;
  Expected<std::unique_ptr<CompiledStage>> Stage =
      compileStage(Ctx, TaskPayloadStoreShaderIR, ShaderStage::Amplification);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  EXPECT_EQ((*Stage)->getStage(), ShaderStage::Amplification);

  std::vector<uint8_t> Payload(8, 0);

  TaskResources Resources;
  Resources.GroupID = {0, 0, 0};
  Resources.GroupCount = {1, 1, 1};
  Resources.Payload = Payload;
  PreparedTaskBatch Prepared =
      PreparedTaskBatch::create((*Stage)->getResourceInfo(), Resources);

  ASSERT_THAT_ERROR((*Stage)->invokeTask(Prepared), Succeeded());
  // The store at byte offset 4 writes 1234 as a little-endian i32; byte
  // offset 0 stays untouched (this workgroup's payload struct's own other
  // member, never written).
  int32_t Written;
  std::memcpy(&Written, Payload.data() + 4, sizeof(Written));
  EXPECT_EQ(Written, 1234);
  EXPECT_EQ(std::vector<uint8_t>(Payload.begin(), Payload.begin() + 4),
           (std::vector<uint8_t>{0, 0, 0, 0}));
}

TEST(CompiledStageTest, TaskPayloadAtomicResultsRemainPerInvocation) {
  constexpr char IR[] = R"(
    define void @as_main() #0 {
      %ticket = call i32 @feme.stage.task.payload.atomicrmw.i32.i32(i32 0, i32 1, i32 1)
      %byte = mul i32 %ticket, 4
      %offset = add i32 %byte, 16
      %value = add i32 %ticket, 100
      call void @feme.stage.task.payload.store.i32(i32 %offset, i32 %value)
      %old = call i32 @feme.stage.task.payload.cmpxchg.i32.i32(i32 4, i32 0, i32 1)
      %won = icmp eq i32 %old, 0
      br i1 %won, label %winner, label %exit
    winner:
      %count = call i32 @feme.stage.task.payload.atomicrmw.i32.i32(i32 8, i32 1, i32 1)
      br label %exit
    exit:
      ret void
    }
    declare i32 @feme.stage.task.payload.atomicrmw.i32.i32(i32, i32, i32)
    declare i32 @feme.stage.task.payload.cmpxchg.i32.i32(i32, i32, i32)
    declare void @feme.stage.task.payload.store.i32(i32, i32)
    attributes #0 = { "hlsl.shader"="amplification" "hlsl.numthreads"="32,1,1" }
  )";

  for (unsigned WaveSize : {4u, 8u}) {
    SCOPED_TRACE(WaveSize);
    Context Ctx;
    Expected<std::unique_ptr<CompiledStage>> Stage =
        compileStage(Ctx, IR, ShaderStage::Amplification, WaveSize);
    ASSERT_THAT_EXPECTED(Stage, Succeeded());

    std::vector<uint32_t> Payload(37, 0xcdcdcdcdu);
    std::fill_n(Payload.begin(), 3, 0);
    TaskResources Resources;
    Resources.GroupCount = {1, 1, 1};
    Resources.Payload =
        MutableArrayRef<uint8_t>(reinterpret_cast<uint8_t *>(Payload.data()),
                                 Payload.size() * sizeof(uint32_t));
    PreparedTaskBatch Prepared =
        PreparedTaskBatch::create((*Stage)->getResourceInfo(), Resources);

    ASSERT_THAT_ERROR((*Stage)->invokeTask(Prepared), Succeeded());
    EXPECT_EQ(Payload[0], 32u);
    EXPECT_EQ(Payload[1], 1u);
    EXPECT_EQ(Payload[2], 1u);
    EXPECT_EQ(Payload[3], 0xcdcdcdcdu);
    for (unsigned I = 0; I != 32; ++I)
      EXPECT_EQ(Payload[4 + I], 100u + I) << "ticket " << I;
    EXPECT_EQ(Payload[36], 0xcdcdcdcdu);
  }
}

TEST(CompiledStageTest, InvokeTaskRejectsANonTaskStage) {
  Context Ctx;
  Expected<std::unique_ptr<CompiledStage>> Stage =
      compile(Ctx); // ordinary compute stage.
  ASSERT_THAT_EXPECTED(Stage, Succeeded());

  TaskResources Resources;
  PreparedTaskBatch Prepared =
      PreparedTaskBatch::create((*Stage)->getResourceInfo(), Resources);
  EXPECT_THAT_ERROR((*Stage)->invokeTask(Prepared), Failed());
}

} // namespace
