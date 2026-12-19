//===- RayTracingStageTest.cpp - Compiled ray tracing on the CPU ----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// End-to-end coverage of the canonical `feme.ray.*` contract (RayCalls.h):
// hand-written stages using the raised calls are compiled through the CPU
// pipeline and executed against acceleration structures built with
// FeMeRayTracing, with expected values derived analytically from the
// scene geometry.
//
//===----------------------------------------------------------------------===//

#include "feme/Core/Context.h"
#include "feme/Core/Module.h"
#include "feme/Core/Signature.h"
#include "feme/RayTracing/Executor.h"
#include "feme/Target/CPU/CompiledStage.h"
#include "feme/Target/CPU/JITEngine.h"
#include "feme/Transforms/CPU/RayCalls.h"
#include "feme/Transforms/DXIL/SignatureImport.h"

#include "../../RayTracing/RayTracingTestUtils.h"

#include "llvm/AsmParser/Parser.h"
#include "llvm/ExecutionEngine/Orc/JITTargetMachineBuilder.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/ThreadPool.h"
#include "llvm/Testing/Support/Error.h"
#include "gtest/gtest.h"

#include <array>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using namespace feme;
using namespace feme::cpu;
using namespace feme::raytracing;
using namespace feme::raytracing::test;
using namespace llvm;

namespace {

// Compiles the module's single entry point, whatever its stage.
Expected<std::unique_ptr<CompiledStage>> compile(Context &Ctx, StringRef IR,
                                                 unsigned WaveSize = 0,
                                                 bool Reference = false) {
  SMDiagnostic Err;
  auto LLVMMod = parseAssemblyString(IR, Err, Ctx.getLLVMContext());
  if (!LLVMMod)
    return createStringError(inconvertibleErrorCode(), "parse error: %s",
                             Err.getMessage().str().c_str());
  ShaderStage Stage = ShaderStage::Compute;
  for (const Function &F : *LLVMMod)
    if (std::optional<ShaderStage> S = feme::getShaderStage(F))
      Stage = *S;
  feme::Module Mod = feme::Module::fromLLVMIR(std::move(LLVMMod));
  if (Reference) {
    JITOptions Opts;
    Opts.WaveSize = WaveSize;
    Opts.Reference = true;
    return CompiledStage::create(Ctx, std::move(Mod), Opts);
  }
  StageCompileOptions Opts;
  Opts.Stage = Stage;
  Opts.WaveSize = WaveSize;
  return CompiledStage::create(Ctx, std::move(Mod), Opts);
}

uint32_t bits(float F) {
  uint32_t U;
  std::memcpy(&U, &F, 4);
  return U;
}

float asFloat(uint32_t U) {
  float F;
  std::memcpy(&F, &U, 4);
  return F;
}

FemeDescriptor uavOver(std::vector<uint32_t> &Out) {
  FemeDescriptor D{};
  D.Data = Out.data();
  D.SizeInBytes = Out.size() * 4;
  D.Kind = uint32_t(ResourceKind::Raw);
  D.Flags = FEME_DESCRIPTOR_UAV;
  return D;
}

// The triangle (-1,-1,0) (3,-1,0) (-1,3,0) covers the square [-1,1]^2 of
// its z = 0 plane; a +z ray through (x, y) hits its back face (the vertices
// wind counterclockwise seen from the origin) with barycentrics
// ((x + 1) / 4, (y + 1) / 4).
const std::vector<float> &triangle() {
  static const std::vector<float> V = {-1, -1, 0, 3, -1, 0, -1, 3, 0};
  return V;
}

const std::vector<float> &unitBox() {
  static const std::vector<float> B = {-1, -1, -1, 1, 1, 1};
  return B;
}

//===----------------------------------------------------------------------===//
// ABI layout
//===----------------------------------------------------------------------===//

TEST(RayTracingStageTest, StageArgsTypeMatchesHostLayout) {
  auto JTMB = orc::JITTargetMachineBuilder::detectHost();
  ASSERT_THAT_EXPECTED(JTMB, Succeeded());
  auto DL = JTMB->getDefaultDataLayoutForTarget();
  ASSERT_THAT_EXPECTED(DL, Succeeded());
  LLVMContext LLVMCtx;
  const StructLayout *SL = DL->getStructLayout(getRayStageArgsType(LLVMCtx));
  EXPECT_EQ(SL->getSizeInBytes(), sizeof(FemeRayStageArgs));
  EXPECT_EQ(SL->getElementOffset(RayStageArgsStatus),
            offsetof(FemeRayStageArgs, Status));
  EXPECT_EQ(SL->getElementOffset(RayStageArgsResources),
            offsetof(FemeRayStageArgs, Resources));
  EXPECT_EQ(SL->getElementOffset(RayStageArgsRayContext),
            offsetof(FemeRayStageArgs, RayContext));
  EXPECT_EQ(SL->getElementOffset(RayStageArgsPayload),
            offsetof(FemeRayStageArgs, Payload));
  EXPECT_EQ(SL->getElementOffset(RayStageArgsAttributes),
            offsetof(FemeRayStageArgs, Attributes));
  EXPECT_EQ(SL->getElementOffset(RayStageArgsShaderRecord),
            offsetof(FemeRayStageArgs, ShaderRecord));
  EXPECT_EQ(SL->getElementOffset(RayStageArgsSystemValues),
            offsetof(FemeRayStageArgs, SystemValues));
  EXPECT_EQ(SL->getElementOffset(RayStageArgsReserved),
            offsetof(FemeRayStageArgs, Reserved));
}

//===----------------------------------------------------------------------===//
// Inline ray queries in a SIMD compute stage
//===----------------------------------------------------------------------===//

// Lane i shoots a +z ray from (Xs[i], 0, 0). Query 1 walks every candidate,
// committing only the far triangle instance (ID 11) and every procedural
// candidate at t = 4.25; query 2 has the constant flag
// SKIP_PROCEDURAL_PRIMITIVES, commits the first triangle and aborts.
// Per lane it stores 12 words.
constexpr char InlineQueryIR[] = R"(
  @xs = internal constant [8 x float]
      [float 0.0, float 0.5, float 4.0, float 4.5,
       float 10.0, float -0.5, float 4.0, float 20.0]

  define void @main() #0 {
  entry:
    %h = call target("dx.RawBuffer", i8, 1, 0)
        @llvm.dx.resource.handlefromheap(i32 0)
    %tid = call i32 @llvm.dx.thread.id(i32 0)
    %xp = getelementptr [8 x float], ptr @xs, i32 0, i32 %tid
    %x = load float, ptr %xp
    %q = call i32 @feme.ray.query.allocate(i32 0)
    call void @feme.ray.query.trace_inline(i32 %q, i64 4096, i32 0,
        i32 255, float %x, float 0.0, float 0.0, float 0.0,
        float 0.0, float 0.0, float 1.0, float 100.0)
    br label %loop
  loop:
    %count = phi i32 [0, %entry], [%count.next, %latch]
    %more = call i1 @feme.ray.query.proceed(i32 %q)
    br i1 %more, label %body, label %done
  body:
    %count.next = add i32 %count, 1
    %ct = call i32 @feme.ray.query.get.i32(i32 %q, i32 1, i32 0)
    %istri = icmp eq i32 %ct, 0
    br i1 %istri, label %tri, label %proc
  tri:
    %cid = call i32 @feme.ray.query.get.i32(i32 %q, i32 276, i32 0)
    %far = icmp eq i32 %cid, 11
    br i1 %far, label %commit, label %latch
  commit:
    call void @feme.ray.query.commit_triangle(i32 %q)
    br label %latch
  proc:
    call void @feme.ray.query.commit_procedural(i32 %q, float 4.25)
    br label %latch
  latch:
    br label %loop
  done:
    %status = call i32 @feme.ray.query.get.i32(i32 %q, i32 0, i32 0)
    %t = call float @feme.ray.query.get.f32(i32 %q, i32 16, i32 0)
    %iid = call i32 @feme.ray.query.get.i32(i32 %q, i32 20, i32 0)
    %u = call float @feme.ray.query.get.f32(i32 %q, i32 17, i32 0)
    %oz = call float @feme.ray.query.get.f32(i32 %q, i32 24, i32 2)
    %o2w = call float @feme.ray.query.get.f32(i32 %q, i32 26, i32 11)
    %w2o = call float @feme.ray.query.get.f32(i32 %q, i32 27, i32 11)
    %pos = call float @feme.ray.query.get.f32(i32 %q, i32 28, i32 3)

    %q2 = call i32 @feme.ray.query.allocate(i32 512)
    call void @feme.ray.query.trace_inline(i32 %q2, i64 4096, i32 0,
        i32 255, float %x, float 0.0, float 0.0, float 0.0,
        float 0.0, float 0.0, float 1.0, float 100.0)
    br label %loop2
  loop2:
    %more2 = call i1 @feme.ray.query.proceed(i32 %q2)
    br i1 %more2, label %body2, label %done2
  body2:
    call void @feme.ray.query.commit_triangle(i32 %q2)
    call void @feme.ray.query.abort(i32 %q2)
    br label %loop2
  done2:
    %status2 = call i32 @feme.ray.query.get.i32(i32 %q2, i32 0, i32 0)
    %iid2 = call i32 @feme.ray.query.get.i32(i32 %q2, i32 20, i32 0)
    %flags2 = call i32 @feme.ray.query.get.i32(i32 %q2, i32 2, i32 0)

    %base = mul i32 %tid, 48
    %a1 = add i32 %base, 4
    %a2 = add i32 %base, 8
    %a3 = add i32 %base, 12
    %a4 = add i32 %base, 16
    %a5 = add i32 %base, 20
    %a6 = add i32 %base, 24
    %a7 = add i32 %base, 28
    %a8 = add i32 %base, 32
    %a9 = add i32 %base, 36
    %a10 = add i32 %base, 40
    %a11 = add i32 %base, 44
    %tb = bitcast float %t to i32
    %ub = bitcast float %u to i32
    %ozb = bitcast float %oz to i32
    %o2wb = bitcast float %o2w to i32
    %w2ob = bitcast float %w2o to i32
    %posb = bitcast float %pos to i32
    call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %h, i32 %base, i32 poison, i32 %status)
    call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %h, i32 %a1, i32 poison, i32 %tb)
    call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %h, i32 %a2, i32 poison, i32 %iid)
    call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %h, i32 %a3, i32 poison, i32 %count)
    call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %h, i32 %a4, i32 poison, i32 %ub)
    call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %h, i32 %a5, i32 poison, i32 %ozb)
    call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %h, i32 %a6, i32 poison, i32 %o2wb)
    call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %h, i32 %a7, i32 poison, i32 %w2ob)
    call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %h, i32 %a8, i32 poison, i32 %posb)
    call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %h, i32 %a9, i32 poison, i32 %status2)
    call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %h, i32 %a10, i32 poison, i32 %iid2)
    call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %h, i32 %a11, i32 poison, i32 %flags2)
    ret void
  }


  declare target("dx.RawBuffer", i8, 1, 0)
      @llvm.dx.resource.handlefromheap(i32)
  declare void @llvm.dx.resource.store.rawbuffer.i32(
      target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
  declare i32 @llvm.dx.thread.id(i32)
  declare i32 @feme.ray.query.allocate(i32)
  declare void @feme.ray.query.trace_inline(i32, i64, i32, i32, float, float,
      float, float, float, float, float, float)
  declare i1 @feme.ray.query.proceed(i32)
  declare void @feme.ray.query.abort(i32)
  declare void @feme.ray.query.commit_triangle(i32)
  declare void @feme.ray.query.commit_procedural(i32, float)
  declare i32 @feme.ray.query.get.i32(i32, i32, i32)
  declare float @feme.ray.query.get.f32(i32, i32, i32)
  attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="8,1,1" }
)";

constexpr unsigned InlineWords = 12;

// A non-opaque triangle instance at z = 5 (ID 7), the same triangle at
// z = 8 (ID 11) and a non-opaque unit box at (4, 0, 5) (ID 9).
struct InlineScene {
  Blob Tri, Box, Tlas;
  MapResolver Resolver;
  std::vector<GeometryDesc> TriGeom = {triangleGeometry(triangle(), 0)};
  std::vector<GeometryDesc> BoxGeom = {aabbGeometry(unitBox(), 0)};

  InlineScene() {
    Tri = buildBlas(TriGeom);
    Box = buildBlas(BoxGeom);
    Resolver.Structures[0x100] = &Tri;
    Resolver.Structures[0x200] = &Box;
    Tlas = buildTlas(
        {makeInstanceDesc(translation(0, 0, 5), 7, 0xFF, 0, 0, 0x100),
         makeInstanceDesc(translation(4, 0, 5), 9, 0xFF, 0, 0, 0x200),
         makeInstanceDesc(translation(0, 0, 8), 11, 0xFF, 0, 0, 0x100)},
        Resolver);
    Resolver.Structures[4096] = &Tlas;
  }
};

void checkInlineLane(ArrayRef<uint32_t> Out, unsigned Lane, float X) {
  SCOPED_TRACE("lane " + std::to_string(Lane));
  ArrayRef<uint32_t> W = Out.slice(Lane * InlineWords, InlineWords);
  EXPECT_EQ(W[11], 0x200u) << "query 2 RayFlags carries its constant flags";
  bool TriLane = X >= -1 && X <= 1;
  bool BoxLane = X >= 3 && X <= 5;
  if (TriLane) {
    EXPECT_EQ(W[0], uint32_t(CommittedStatus::TriangleHit));
    EXPECT_EQ(asFloat(W[1]), 8.0f);
    EXPECT_EQ(W[2], 11u);
    EXPECT_EQ(W[3], 2u) << "both triangle candidates were visited";
    EXPECT_EQ(asFloat(W[4]), (X + 1) / 4);
    EXPECT_EQ(asFloat(W[5]), -8.0f);
    EXPECT_EQ(asFloat(W[6]), 8.0f);
    EXPECT_EQ(asFloat(W[7]), -8.0f);
    EXPECT_EQ(asFloat(W[8]), 3.0f);
    EXPECT_EQ(W[9], uint32_t(CommittedStatus::TriangleHit));
    EXPECT_EQ(W[10], 7u) << "query 2 committed the near triangle and aborted";
  } else if (BoxLane) {
    EXPECT_EQ(W[0], uint32_t(CommittedStatus::ProceduralPrimitiveHit));
    EXPECT_EQ(asFloat(W[1]), 4.25f);
    EXPECT_EQ(W[2], 9u);
    EXPECT_EQ(W[3], 1u);
    EXPECT_EQ(asFloat(W[5]), -5.0f);
    EXPECT_EQ(asFloat(W[6]), 5.0f);
    EXPECT_EQ(asFloat(W[7]), -5.0f);
    EXPECT_EQ(W[9], uint32_t(CommittedStatus::Nothing))
        << "SKIP_PROCEDURAL_PRIMITIVES from the constant flags";
  } else {
    EXPECT_EQ(W[0], uint32_t(CommittedStatus::Nothing));
    EXPECT_EQ(W[3], 0u);
    EXPECT_EQ(W[9], uint32_t(CommittedStatus::Nothing));
  }
}

// The same queries with a group barrier between them, so the 8-thread group
// runs as cooperating waves whose query state crosses the barrier.
std::string withGroupBarrier() {
  std::string IR = InlineQueryIR;
  auto Insert = [&](StringRef At, StringRef Text) {
    size_t Pos = IR.find(At.str());
    EXPECT_NE(Pos, std::string::npos);
    IR.insert(Pos + At.size(), Text.str());
  };
  Insert("  done:\n", "    call void "
                      "@llvm.dx.group.memory.barrier.with.group.sync()\n");
  Insert("  declare i32 @llvm.dx.thread.id(i32)\n",
         "  declare void @llvm.dx.group.memory.barrier.with.group.sync()\n");
  return IR;
}

void runInlineQueries(unsigned WaveSize, bool Reference, bool Barrier = false) {
  InlineScene Scene;
  ASSERT_FALSE(Scene.Tlas.empty());
  Context Ctx;
  std::string IR = Barrier ? withGroupBarrier() : std::string(InlineQueryIR);
  auto Stage = compile(Ctx, IR, WaveSize, Reference);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  if (!Reference)
    EXPECT_EQ((*Stage)->getWaveSize(), WaveSize);

  std::vector<uint32_t> Out(8 * InlineWords, 0xDEADBEEF);
  FemeDescriptor D = uavOver(Out);
  RayQueryContext Rays(&Scene.Resolver);
  DispatchResources Resources;
  Resources.ResourceHeap = {&D, 1};
  Resources.RayContext = Rays.get();
  auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                           Resources, {1, 1, 1});
  // A barrier context too large for the worker's stack lives in the
  // group's host-supplied buffer.
  std::vector<uint8_t> Shared((*Stage)->getArtifactInfo().GroupSharedSize);
  ASSERT_THAT_ERROR((*Stage)->invokeGroup(Prepared, {0, 0, 0}, Shared),
                    Succeeded());
  const float Xs[] = {0.0f, 0.5f, 4.0f, 4.5f, 10.0f, -0.5f, 4.0f, 20.0f};
  for (unsigned Lane = 0; Lane != 8; ++Lane)
    checkInlineLane(Out, Lane, Xs[Lane]);
}

class InlineRayQueryTest : public ::testing::TestWithParam<unsigned> {};

TEST_P(InlineRayQueryTest, DivergentQueriesMatchAnalyticHits) {
  runInlineQueries(GetParam(), /*Reference=*/false);
}

TEST(RayTracingStageTest, ReferencePathRunsInlineQueries) {
  runInlineQueries(4, /*Reference=*/true);
}

TEST_P(InlineRayQueryTest, QueriesAcrossGroupBarriers) {
  runInlineQueries(GetParam(), /*Reference=*/false, /*Barrier=*/true);
}

INSTANTIATE_TEST_SUITE_P(WaveSizes, InlineRayQueryTest,
                         ::testing::Values(4u, 8u, 16u));

// The first half of the group traces at the triangle and the second half
// past it; with \p Barrier the query proceeds only after a group barrier,
// so a later wave's initialization would clobber an earlier wave's state
// if the waves shared storage. The last of \p Queries queries is used.
std::string queryAcrossWavesIR(bool Barrier, unsigned Queries,
                               unsigned Threads) {
  std::string IR = R"(
    define void @main() #0 {
      %h = call target("dx.RawBuffer", i8, 1, 0)
          @llvm.dx.resource.handlefromheap(i32 0)
      %tid = call i32 @llvm.dx.thread.id(i32 0)
      %wave1 = icmp uge i32 %tid, )" +
                   std::to_string(Threads / 2) + R"(
      %x = select i1 %wave1, float 20.0, float 0.0
  )";
  for (unsigned I = 1; I != Queries; ++I)
    IR += "  %q" + std::to_string(I) +
          " = call i32 @feme.ray.query.allocate(i32 0)\n";
  IR += R"(
      %q = call i32 @feme.ray.query.allocate(i32 0)
      call void @feme.ray.query.trace_inline(i32 %q, i64 4096, i32 0,
          i32 255, float %x, float 0.0, float 0.0, float 0.0,
          float 0.0, float 0.0, float 1.0, float 100.0)
  )";
  if (Barrier)
    IR += "  call void @llvm.dx.group.memory.barrier.with.group.sync()\n";
  IR += R"(
      br label %loop
    loop:
      %more = call i1 @feme.ray.query.proceed(i32 %q)
      br i1 %more, label %body, label %done
    body:
      call void @feme.ray.query.commit_triangle(i32 %q)
      br label %loop
    done:
      %status = call i32 @feme.ray.query.get.i32(i32 %q, i32 0, i32 0)
      %iid = call i32 @feme.ray.query.get.i32(i32 %q, i32 20, i32 0)
      %base = mul i32 %tid, 8
      %a1 = add i32 %base, 4
      call void @llvm.dx.resource.store.rawbuffer.i32(
          target("dx.RawBuffer", i8, 1, 0) %h, i32 %base, i32 poison,
          i32 %status)
      call void @llvm.dx.resource.store.rawbuffer.i32(
          target("dx.RawBuffer", i8, 1, 0) %h, i32 %a1, i32 poison, i32 %iid)
      ret void
    }
    declare target("dx.RawBuffer", i8, 1, 0)
        @llvm.dx.resource.handlefromheap(i32)
    declare void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
    declare i32 @llvm.dx.thread.id(i32)
    declare void @llvm.dx.group.memory.barrier.with.group.sync()
    declare i32 @feme.ray.query.allocate(i32)
    declare void @feme.ray.query.trace_inline(i32, i64, i32, i32, float, float,
        float, float, float, float, float, float)
    declare i1 @feme.ray.query.proceed(i32)
    declare void @feme.ray.query.commit_triangle(i32)
    declare i32 @feme.ray.query.get.i32(i32, i32, i32)
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"=")" +
        std::to_string(Threads) + R"(,1,1" }
  )";
  return IR;
}

void runQueryAcrossWaves(const std::string &IR, unsigned WaveSize,
                         unsigned Threads, uint64_t MinShared,
                         uint64_t MaxShared) {
  InlineScene Scene;
  ASSERT_FALSE(Scene.Tlas.empty());
  Context Ctx;
  auto Stage = compile(Ctx, IR, WaveSize);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());
  uint32_t SharedSize = (*Stage)->getArtifactInfo().GroupSharedSize;
  EXPECT_GE(SharedSize, MinShared);
  EXPECT_LT(SharedSize, MaxShared);

  std::vector<uint32_t> Out(Threads * 2, 0xDEADBEEF);
  FemeDescriptor D = uavOver(Out);
  RayQueryContext Rays(&Scene.Resolver);
  DispatchResources Resources;
  Resources.ResourceHeap = {&D, 1};
  Resources.RayContext = Rays.get();
  auto Prepared = PreparedDispatch::create((*Stage)->getResourceInfo(),
                                           Resources, {1, 1, 1});
  std::vector<uint8_t> Shared(SharedSize, 0xCD);
  ASSERT_THAT_ERROR((*Stage)->invokeGroup(Prepared, {0, 0, 0}, Shared),
                    Succeeded());
  for (unsigned Lane = 0; Lane != Threads; ++Lane) {
    SCOPED_TRACE("lane " + std::to_string(Lane));
    if (Lane < Threads / 2) {
      EXPECT_EQ(Out[Lane * 2], uint32_t(CommittedStatus::TriangleHit));
      EXPECT_EQ(Out[Lane * 2 + 1], 7u);
    } else {
      EXPECT_EQ(Out[Lane * 2], uint32_t(CommittedStatus::Nothing));
    }
  }
}

class LargeQueryStateTest : public ::testing::TestWithParam<bool> {};

// Five queries at wave size 16 need 320 KiB of query state per wave, more
// than `FemeRayQueryStorageLimit` allows on the native stack, so it lives
// in the host-supplied per-group buffer: one region per wave when a
// barrier interleaves the two waves, else one shared region.
TEST_P(LargeQueryStateTest, LivesInPerGroupHostStorage) {
  bool Barrier = GetParam();
  constexpr uint64_t PerWave = 5 * 16 * FemeRayQueryStateSize;
  static_assert(PerWave > FemeRayQueryStorageLimit);
  runQueryAcrossWaves(queryAcrossWavesIR(Barrier, 5, 32), 16, 32,
                      (Barrier ? 2 : 1) * PerWave, (Barrier ? 3 : 2) * PerWave);
}

INSTANTIATE_TEST_SUITE_P(Barrier, LargeQueryStateTest, ::testing::Bool());

// One query at wave size 4 stays on the stack, but a barrier spills it into
// the per-wave continuation context; 64 waves of it exceed what the
// wrapper keeps on a worker thread's stack, so the context moves to the
// host-supplied per-group buffer.
TEST(RayTracingStageTest, LargeBarrierSpillLivesInHostStorage) {
  constexpr uint64_t Spill = 64 * 4 * FemeRayQueryStateSize;
  runQueryAcrossWaves(queryAcrossWavesIR(/*Barrier=*/true, 1, 256), 4, 256,
                      Spill, 2 * Spill);
}

// A vertex stage reaches the ray context through FemeVertexArgs::RayContext.
TEST(RayTracingStageTest, VertexStageRunsInlineQueries) {
  constexpr char IR[] = R"(
    define void @vs_main() #0 {
    entry:
      %x = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %q = call i32 @feme.ray.query.allocate(i32 1)
      call void @feme.ray.query.trace_inline(i32 %q, i64 4096, i32 0,
          i32 255, float %x, float 0.0, float 0.0, float 0.0,
          float 0.0, float 0.0, float 1.0, float 100.0)
      br label %loop
    loop:
      %more = call i1 @feme.ray.query.proceed(i32 %q)
      br i1 %more, label %loop, label %done
    done:
      %status = call i32 @feme.ray.query.get.i32(i32 %q, i32 0, i32 0)
      %t = call float @feme.ray.query.get.f32(i32 %q, i32 16, i32 0)
      %sf = uitofp i32 %status to float
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %t,
          i32 0)
      call void @feme.stage.output.store.f32(i32 2, i32 0, i32 0, float %sf,
          i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    declare i32 @feme.ray.query.allocate(i32)
    declare void @feme.ray.query.trace_inline(i32, i64, i32, i32, float,
        float, float, float, float, float, float, float)
    declare i1 @feme.ray.query.proceed(i32)
    declare i32 @feme.ray.query.get.i32(i32, i32, i32)
    declare float @feme.ray.query.get.f32(i32, i32, i32)
    attributes #0 = { "feme.shader.stage"="vertex" }
  )";
  InlineScene Scene;
  Context Ctx;
  SMDiagnostic Err;
  auto LLVMMod = parseAssemblyString(IR, Err, Ctx.getLLVMContext());
  ASSERT_TRUE(LLVMMod);
  EntrySignature Sig;
  for (uint32_t ID = 0; ID != 3; ++ID) {
    SignatureElement Elt;
    Elt.ElementID = ID;
    Elt.Direction = ID ? SignatureDirection::Output : SignatureDirection::Input;
    Elt.ComponentType = SignatureComponentType::Float;
    Elt.BitWidth = 32;
    Sig.Elements.push_back(Elt);
  }
  dxil::setEntrySignature(*LLVMMod->getFunction("vs_main"), Sig);
  StageCompileOptions Opts;
  Opts.Stage = ShaderStage::Vertex;
  Opts.WaveSize = 4;
  auto Stage = CompiledStage::create(
      Ctx, feme::Module::fromLLVMIR(std::move(LLVMMod)), Opts);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());

  constexpr unsigned N = 5;
  FemeStageElement In[1] = {};
  In[0].ComponentCount = 1;
  In[0].RowCount = 1;
  In[0].InvocationStride = 4;
  FemeStageLayout InLayout{In, 1};
  FemeStageElement OutElts[3] = {};
  for (unsigned I = 1; I != 3; ++I) {
    OutElts[I].ElementID = I;
    OutElts[I].ComponentCount = 1;
    OutElts[I].RowCount = 1;
    OutElts[I].InvocationStride = 4;
    OutElts[I].DataOffset = (I - 1) * N * 4;
  }
  FemeStageLayout OutLayout{OutElts, 3};
  std::vector<float> Inputs = {0.0f, 4.0f, 20.0f, 0.5f, -0.5f};
  std::vector<float> Outputs(2 * N, -1.0f);
  FemeVertexInvocation Invocations[N] = {};
  RayQueryContext Rays(&Scene.Resolver);
  VertexResources Resources;
  Resources.InputLayout = &InLayout;
  Resources.Inputs = Inputs.data();
  Resources.OutputLayout = &OutLayout;
  Resources.Outputs = Outputs.data();
  Resources.Invocations = Invocations;
  Resources.RayContext = Rays.get();
  PreparedVertexBatch Prepared =
      PreparedVertexBatch::create((*Stage)->getResourceInfo(), Resources);
  ASSERT_THAT_ERROR((*Stage)->invokeVertices(Prepared), Succeeded());
  for (unsigned I = 0; I != N; ++I) {
    SCOPED_TRACE("vertex " + std::to_string(I));
    bool Tri = Inputs[I] >= -1 && Inputs[I] <= 1;
    if (Tri)
      EXPECT_EQ(Outputs[I], 5.0f);
    EXPECT_EQ(Outputs[N + I],
              float(Tri ? uint32_t(CommittedStatus::TriangleHit) : 0u));
  }
}

// A geometry stage reaches the ray context through
// FemeGeometryArgs::RayContext.
TEST(RayTracingStageTest, GeometryStageRunsInlineQueries) {
  constexpr char IR[] = R"(
    define void @gs_main() #0 {
    entry:
      %x = call float @feme.stage.input.load.f32(i32 0, i32 0, i32 0, i32 0)
      %q = call i32 @feme.ray.query.allocate(i32 1)
      call void @feme.ray.query.trace_inline(i32 %q, i64 4096, i32 0,
          i32 255, float %x, float 0.0, float 0.0, float 0.0,
          float 0.0, float 0.0, float 1.0, float 100.0)
      br label %loop
    loop:
      %more = call i1 @feme.ray.query.proceed(i32 %q)
      br i1 %more, label %loop, label %done
    done:
      %status = call i32 @feme.ray.query.get.i32(i32 %q, i32 0, i32 0)
      %sf = uitofp i32 %status to float
      call void @feme.stage.output.store.f32(i32 1, i32 0, i32 0, float %sf,
          i32 0)
      call void @feme.stage.stream.emit(i32 0)
      ret void
    }
    declare float @feme.stage.input.load.f32(i32, i32, i32, i32)
    declare void @feme.stage.output.store.f32(i32, i32, i32, float, i32)
    declare void @feme.stage.stream.emit(i32)
    declare i32 @feme.ray.query.allocate(i32)
    declare void @feme.ray.query.trace_inline(i32, i64, i32, i32, float,
        float, float, float, float, float, float, float)
    declare i1 @feme.ray.query.proceed(i32)
    declare i32 @feme.ray.query.get.i32(i32, i32, i32)
    attributes #0 = { "feme.shader.stage"="geometry" }
  )";
  InlineScene Scene;
  Context Ctx;
  SMDiagnostic Err;
  auto LLVMMod = parseAssemblyString(IR, Err, Ctx.getLLVMContext());
  ASSERT_TRUE(LLVMMod);
  EntrySignature Sig;
  for (uint32_t ID = 0; ID != 2; ++ID) {
    SignatureElement Elt;
    Elt.ElementID = ID;
    Elt.Direction = ID ? SignatureDirection::Output : SignatureDirection::Input;
    Elt.ComponentType = SignatureComponentType::Float;
    Elt.BitWidth = 32;
    Sig.Elements.push_back(Elt);
  }
  dxil::setEntrySignature(*LLVMMod->getFunction("gs_main"), Sig);
  StageCompileOptions Opts;
  Opts.Stage = ShaderStage::Geometry;
  Opts.WaveSize = 4;
  auto Stage = CompiledStage::create(
      Ctx, feme::Module::fromLLVMIR(std::move(LLVMMod)), Opts);
  ASSERT_THAT_EXPECTED(Stage, Succeeded());

  constexpr unsigned N = 5;
  FemeStageElement In[1] = {};
  In[0].ComponentCount = 1;
  In[0].RowCount = 1;
  In[0].InvocationStride = 4;
  FemeStageLayout InLayout{In, 1};
  FemeStageElement OutElts[2] = {};
  OutElts[1].ElementID = 1;
  OutElts[1].ComponentCount = 1;
  OutElts[1].RowCount = 1;
  OutElts[1].InvocationStride = 4;
  FemeStageLayout OutLayout{OutElts, 2};
  std::vector<float> Inputs = {0.0f, 4.0f, 20.0f, 0.5f, -0.5f};
  std::vector<float> Outputs(N, -1.0f);
  std::vector<float> Emitted(N, -1.0f);
  std::vector<uint32_t> EmittedCounts(N, 0);
  std::vector<uint8_t> StripEnds(N, 0);
  FemeGeometryInvocation Invocations[N] = {};
  RayQueryContext Rays(&Scene.Resolver);
  GeometryResources Resources;
  Resources.InputLayout = &InLayout;
  Resources.Inputs = Inputs.data();
  Resources.OutputLayout = &OutLayout;
  Resources.Outputs = Outputs.data();
  Resources.Invocations = Invocations;
  Resources.VerticesPerPrimitive = 1;
  Resources.MaxVerticesPerStream = 1;
  Resources.OutputScalarsPerVertex = 1;
  Resources.EmittedVertices = Emitted;
  Resources.EmittedVertexCounts = EmittedCounts;
  Resources.StripEndsAfter = StripEnds;
  Resources.RayContext = Rays.get();
  PreparedGeometryBatch Prepared =
      PreparedGeometryBatch::create((*Stage)->getResourceInfo(), Resources);
  ASSERT_THAT_ERROR((*Stage)->invokeGeometry(Prepared), Succeeded());
  for (unsigned I = 0; I != N; ++I) {
    SCOPED_TRACE("primitive " + std::to_string(I));
    bool Tri = Inputs[I] >= -1 && Inputs[I] <= 1;
    EXPECT_EQ(EmittedCounts[I], 1u);
    EXPECT_EQ(Emitted[I],
              float(Tri ? uint32_t(CommittedStatus::TriangleHit) : 0u));
  }
}
TEST(RayTracingStageTest, PipelineOpsOutsideRayStagesAreRejected) {
  constexpr char IR[] = R"(
    define void @main() #0 {
      call void @feme.ray.ignore_hit()
      ret void
    }
    declare void @feme.ray.ignore_hit()
    attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="1,1,1" }
  )";
  Context Ctx;
  auto Stage = compile(Ctx, IR, 4);
  EXPECT_THAT_EXPECTED(Stage,
                       FailedWithMessage(testing::HasSubstr(
                           "lowering ray-tracing operations for 'main'")));
}

TEST(RayTracingStageTest, TraceRayIsRejectedInAnyHit) {
  constexpr char IR[] = R"(
    define void @ah() #0 {
      call void @feme.ray.trace(i64 0, i32 0, i32 255, i32 0, i32 0, i32 0,
          float 0.0, float 0.0, float 0.0, float 0.0, float 0.0, float 0.0,
          float 1.0, float 1.0, ptr null, i32 0)
      ret void
    }
    declare void @feme.ray.trace(i64, i32, i32, i32, i32, i32, float, float,
        float, float, float, float, float, float, ptr, i32)
    attributes #0 = { "hlsl.shader"="anyhit" }
  )";
  Context Ctx;
  auto Stage = compile(Ctx, IR);
  EXPECT_THAT_EXPECTED(Stage, FailedWithMessage(testing::HasSubstr(
                                  "lowering ray-tracing operations for 'ah'")));
}

//===----------------------------------------------------------------------===//
// Ray tracing pipeline
//===----------------------------------------------------------------------===//

// A ray stage runs one invocation at a time with no group to synchronize
// with, so its memory barriers become plain fences rather than reaching
// instruction selection as target intrinsics.
TEST(RayTracingStageTest, RayStageBarriersBecomeFences) {
  constexpr char IR[] = R"(
    define void @call() #0 {
      %d = call ptr @feme.ray.incoming(i32 0)
      store i32 1, ptr %d
      call void @llvm.spv.all.memory.barrier()
      call void @llvm.dx.device.memory.barrier()
      store i32 2, ptr %d
      ret void
    }
    declare ptr @feme.ray.incoming(i32)
    declare void @llvm.spv.all.memory.barrier()
    declare void @llvm.dx.device.memory.barrier()
    attributes #0 = { "hlsl.shader"="callable" }
  )";
  Context Ctx;
  EXPECT_THAT_EXPECTED(compile(Ctx, IR), Succeeded());
}

constexpr char PipelineDecls[] = R"(
  declare void @feme.ray.trace(i64, i32, i32, i32, i32, i32, float, float,
      float, float, float, float, float, float, ptr, i32)
  declare i1 @feme.ray.report_hit(float, i32, ptr, i32)
  declare void @feme.ray.ignore_hit()
  declare void @feme.ray.accept_hit_and_end_search()
  declare void @feme.ray.call_shader(i32, ptr, i32)
  declare i32 @feme.ray.sysval.i32(i32, i32)
  declare float @feme.ray.sysval.f32(i32, i32)
  declare ptr @feme.ray.incoming(i32)
  declare target("dx.RawBuffer", i8, 1, 0)
      @llvm.dx.resource.handlefromheap(i32)
  declare void @llvm.dx.resource.store.rawbuffer.i32(
      target("dx.RawBuffer", i8, 1, 0), i32, i32, i32)
  declare void @llvm.memset.p0.i32(ptr, i8, i32, i1)
)";

std::string stage(StringRef Stage, StringRef Body) {
  return (Twine(Body) + PipelineDecls + "attributes #0 = { \"hlsl.shader\"=\"" +
          Stage + "\" }\n")
      .str();
}

// Payload words: 0 kind (1 triangle, 2 procedural, 100 miss), 1 RayTCurrent,
// 2 instance ID (miss: launch index), 3 hit kind, 4 a per-shader system
// value, 5 attribute 0, 6 the nested trace's miss result, 7 any-hit count.
//
// Ray generation: launch index i shoots +z from (10 i, 0, 0), then calls
// callable 0 with {i, 0}, and stores the payload, the callable result and
// DispatchRaysDimensions.x as 10 words at 40 i.
const std::string RayGenIR = stage("raygeneration", R"(
  define void @rg() #0 {
    %h = call target("dx.RawBuffer", i8, 1, 0)
        @llvm.dx.resource.handlefromheap(i32 0)
    %i = call i32 @feme.ray.sysval.i32(i32 0, i32 0)
    %n = call i32 @feme.ray.sysval.i32(i32 1, i32 0)
    %fi = uitofp i32 %i to float
    %x = fmul float %fi, 10.0
    %p = alloca [8 x i32], align 4
    call void @llvm.memset.p0.i32(ptr %p, i8 0, i32 32, i1 false)
    call void @feme.ray.trace(i64 8192, i32 0, i32 255, i32 0, i32 1, i32 0,
        float %x, float 0.0, float 0.0, float 0.0,
        float 0.0, float 0.0, float 1.0, float 100.0, ptr %p, i32 32)
    %c = alloca [2 x i32], align 4
    store i32 %i, ptr %c
    %c1 = getelementptr i32, ptr %c, i32 1
    store i32 0, ptr %c1
    call void @feme.ray.call_shader(i32 0, ptr %c, i32 8)
    %cr = load i32, ptr %c1
    %base = mul i32 %i, 40
    br label %loop
  loop:
    %k = phi i32 [0, %0], [%k.next, %loop]
    %pk = getelementptr i32, ptr %p, i32 %k
    %v = load i32, ptr %pk
    %k4 = mul i32 %k, 4
    %o = add i32 %base, %k4
    call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %h, i32 %o, i32 poison, i32 %v)
    %k.next = add i32 %k, 1
    %end = icmp eq i32 %k.next, 8
    br i1 %end, label %tail, label %loop
  tail:
    %o8 = add i32 %base, 32
    call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %h, i32 %o8, i32 poison, i32 %cr)
    %o9 = add i32 %base, 36
    call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %h, i32 %o9, i32 poison, i32 %n)
    ret void
  }
)");

// Miss 0: kind 100, RayTCurrent (= TMax), the launch index, IncomingRayFlags.
const std::string Miss0IR = stage("miss", R"(
  define void @miss0() #0 {
    %p = call ptr @feme.ray.incoming(i32 0)
    store i32 100, ptr %p
    %t = call float @feme.ray.sysval.f32(i32 5, i32 0)
    %p1 = getelementptr i32, ptr %p, i32 1
    store float %t, ptr %p1
    %i = call i32 @feme.ray.sysval.i32(i32 0, i32 0)
    %p2 = getelementptr i32, ptr %p, i32 2
    store i32 %i, ptr %p2
    %fl = call i32 @feme.ray.sysval.i32(i32 8, i32 0)
    %p4 = getelementptr i32, ptr %p, i32 4
    store i32 %fl, ptr %p4
    ret void
  }
)");

// Miss 1 (the nested trace): word 6 = 222 + the record's local data.
const std::string Miss1IR = stage("miss", R"(
  define void @miss1() #0 {
    %p = call ptr @feme.ray.incoming(i32 0)
    %r = call ptr @feme.ray.incoming(i32 2)
    %rv = load i32, ptr %r
    %v = add i32 %rv, 222
    %p6 = getelementptr i32, ptr %p, i32 6
    store i32 %v, ptr %p6
    ret void
  }
)");

// Triangle closest hit: kind 1, RayTCurrent, InstanceID, HitKind,
// ObjectRayOrigin.z, barycentric u; instance 7 also traces a nested ray
// from (60, 0, 0) with miss index 1 into the same payload.
const std::string ClosestTriIR = stage("closesthit", R"(
  define void @chtri() #0 {
    %p = call ptr @feme.ray.incoming(i32 0)
    %a = call ptr @feme.ray.incoming(i32 1)
    store i32 1, ptr %p
    %t = call float @feme.ray.sysval.f32(i32 5, i32 0)
    %p1 = getelementptr i32, ptr %p, i32 1
    store float %t, ptr %p1
    %id = call i32 @feme.ray.sysval.i32(i32 11, i32 0)
    %p2 = getelementptr i32, ptr %p, i32 2
    store i32 %id, ptr %p2
    %hk = call i32 @feme.ray.sysval.i32(i32 14, i32 0)
    %p3 = getelementptr i32, ptr %p, i32 3
    store i32 %hk, ptr %p3
    %oz = call float @feme.ray.sysval.f32(i32 6, i32 2)
    %p4 = getelementptr i32, ptr %p, i32 4
    store float %oz, ptr %p4
    %u = load float, ptr %a
    %p5 = getelementptr i32, ptr %p, i32 5
    store float %u, ptr %p5
    %nest = icmp eq i32 %id, 7
    br i1 %nest, label %trace, label %done
  trace:
    call void @feme.ray.trace(i64 8192, i32 0, i32 255, i32 0, i32 1, i32 1,
        float 60.0, float 0.0, float 0.0, float 0.0,
        float 0.0, float 0.0, float 1.0, float 100.0, ptr %p, i32 32)
    br label %done
  done:
    ret void
  }
)");

// Procedural closest hit: kind 2, RayTCurrent, InstanceID, HitKind,
// ObjectToWorld[0][3], attribute 0.
const std::string ClosestProcIR = stage("closesthit", R"(
  define void @chproc() #0 {
    %p = call ptr @feme.ray.incoming(i32 0)
    %a = call ptr @feme.ray.incoming(i32 1)
    store i32 2, ptr %p
    %t = call float @feme.ray.sysval.f32(i32 5, i32 0)
    %p1 = getelementptr i32, ptr %p, i32 1
    store float %t, ptr %p1
    %id = call i32 @feme.ray.sysval.i32(i32 11, i32 0)
    %p2 = getelementptr i32, ptr %p, i32 2
    store i32 %id, ptr %p2
    %hk = call i32 @feme.ray.sysval.i32(i32 14, i32 0)
    %p3 = getelementptr i32, ptr %p, i32 3
    store i32 %hk, ptr %p3
    %tx = call float @feme.ray.sysval.f32(i32 15, i32 3)
    %p4 = getelementptr i32, ptr %p, i32 4
    store float %tx, ptr %p4
    %u = load float, ptr %a
    %p5 = getelementptr i32, ptr %p, i32 5
    store float %u, ptr %p5
    ret void
  }
)");

std::string anyHit(StringRef Name, int Increment, StringRef Op) {
  return stage("anyhit", (Twine("define void @") + Name + R"(() #0 {
    %p = call ptr @feme.ray.incoming(i32 0)
    %p7 = getelementptr i32, ptr %p, i32 7
    %c = load i32, ptr %p7
    %n = add i32 %c, )" + Twine(Increment) +
                          R"(
    store i32 %n, ptr %p7
    )" + Op + R"(
    ret void
  }
)")
                             .str());
}

const std::string AnyHitIgnoreIR =
    anyHit("ahignore", 1, "call void @feme.ray.ignore_hit()");
const std::string AnyHitEndIR =
    anyHit("ahend", 10, "call void @feme.ray.accept_hit_and_end_search()");
const std::string AnyHitAcceptIR = anyHit("ahaccept", 1, "");

// Reports t = 5.5 (kind 5, attribute 0.75), then t = 4.5 (kind 6,
// attribute 0.25) unless the first report ended the search, and then
// records 1 + accepted1 + 2 * accepted2 in output word 60 + InstanceID - 10.
const std::string IntersectionIR = stage("intersection", R"(
  define void @isect() #0 {
    %h = call target("dx.RawBuffer", i8, 1, 0)
        @llvm.dx.resource.handlefromheap(i32 0)
    %a = alloca float, align 4
    store float 0.75, ptr %a
    %r1 = call i1 @feme.ray.report_hit(float 5.5, i32 5, ptr %a, i32 4)
    store float 0.25, ptr %a
    %r2 = call i1 @feme.ray.report_hit(float 4.5, i32 6, ptr %a, i32 4)
    %z1 = zext i1 %r1 to i32
    %z2 = zext i1 %r2 to i32
    %z2x2 = shl i32 %z2, 1
    %s = add i32 %z1, %z2x2
    %v = add i32 %s, 1
    %id = call i32 @feme.ray.sysval.i32(i32 11, i32 0)
    %slot = add i32 %id, 50
    %o = mul i32 %slot, 4
    call void @llvm.dx.resource.store.rawbuffer.i32(
        target("dx.RawBuffer", i8, 1, 0) %h, i32 %o, i32 poison, i32 %v)
    ret void
  }
)");

// Callable: data[1] = data[0] * 3 + the record's local data.
const std::string CallableIR = stage("callable", R"(
  define void @callable() #0 {
    %d = call ptr @feme.ray.incoming(i32 0)
    %r = call ptr @feme.ray.incoming(i32 2)
    %rv = load i32, ptr %r
    %i = load i32, ptr %d
    %i3 = mul i32 %i, 3
    %v = add i32 %i3, %rv
    %d1 = getelementptr i32, ptr %d, i32 1
    store i32 %v, ptr %d1
    ret void
  }
)");

// Shader records: a 32-byte identifier holding the group index (or
// UINT32_MAX for none), then one word of local data.
constexpr uint32_t RecordStride = 64;

class IndexRecords : public ShaderRecordResolver {
public:
  std::optional<uint32_t>
  resolveShaderGroup(const uint8_t *Record) const override {
    uint32_t Group;
    std::memcpy(&Group, Record, 4);
    if (Group == UINT32_MAX)
      return std::nullopt;
    return Group;
  }
};

struct ShaderTable {
  std::vector<uint8_t> Bytes;
  void add(uint32_t Group, uint32_t Data) {
    size_t Base = Bytes.size();
    Bytes.resize(Base + RecordStride);
    std::memcpy(&Bytes[Base], &Group, 4);
    std::memcpy(&Bytes[Base + 32], &Data, 4);
  }
  ShaderTableRegion region() const {
    return {Bytes.data(), RecordStride, Bytes.size()};
  }
};

class RayPipelineTest : public ::testing::Test {
protected:
  void SetUp() override {
    Opaque = buildBlas(OpaqueGeom);
    NonOpaque = buildBlas(NonOpaqueGeom);
    Box = buildBlas(BoxGeom);
    Resolver.Structures[0x100] = &Opaque;
    Resolver.Structures[0x200] = &NonOpaque;
    Resolver.Structures[0x300] = &Box;
    // Instance i sits at (10 i, 0, 5) with ID 7 + i and hit record i.
    Tlas = buildTlas(
        {makeInstanceDesc(translation(0, 0, 5), 7, 0xFF, 0, 0, 0x100),
         makeInstanceDesc(translation(10, 0, 5), 8, 0xFF, 1, 0, 0x200),
         makeInstanceDesc(translation(20, 0, 5), 9, 0xFF, 2, 0, 0x200),
         makeInstanceDesc(translation(30, 0, 5), 10, 0xFF, 3, 0, 0x300),
         makeInstanceDesc(translation(40, 0, 5), 11, 0xFF, 4, 0, 0x300)},
        Resolver);
    Resolver.Structures[8192] = &Tlas;

    for (const std::string *IR :
         {&RayGenIR, &Miss0IR, &Miss1IR, &ClosestTriIR, &ClosestProcIR,
          &AnyHitIgnoreIR, &AnyHitEndIR, &AnyHitAcceptIR, &IntersectionIR,
          &CallableIR}) {
      auto Stage = compile(Ctx, *IR);
      ASSERT_THAT_EXPECTED(Stage, Succeeded());
      Stages.push_back(std::move(*Stage));
    }
    auto Fn = [&](unsigned I) {
      return reinterpret_cast<RayStageEntryFn>(Stages[I]->EntryFn);
    };
    RayStageEntryFn RG = Fn(0), M0 = Fn(1), M1 = Fn(2), CHT = Fn(3),
                    CHP = Fn(4), AHI = Fn(5), AHE = Fn(6), AHA = Fn(7),
                    IS = Fn(8), CS = Fn(9);
    // Groups: 0 raygen, 1-2 miss, 3 callable, 4-8 hit groups.
    Pipeline.Groups = {{RG},
                       {M0},
                       {M1},
                       {CS},
                       {nullptr, CHT},
                       {nullptr, CHT, AHI},
                       {nullptr, CHT, AHE},
                       {nullptr, CHP, AHA, IS},
                       {nullptr, CHP, AHE, IS}};
    Pipeline.Limits.MaxRecursionDepth = 2;

    RayGenTable.add(0, 0);
    MissTable.add(1, 0);
    MissTable.add(2, 5);
    CallableTable.add(3, 1000);
    for (uint32_t I = 0; I != 5; ++I)
      HitTable.add(4 + I, 0);

    Output.assign(LaunchCount * 10 + 2, 0);
    Descriptor = uavOver(Output);
    DispatchResources Resources;
    Resources.ResourceHeap = {&Descriptor, 1};
    Prepared.emplace(PreparedDispatch::create(Stages[0]->getResourceInfo(),
                                              Resources, {1, 1, 1}));
    Trace.RayGen = RayGenTable.region();
    Trace.Miss = MissTable.region();
    Trace.HitGroup = HitTable.region();
    Trace.Callable = CallableTable.region();
    Trace.Records = &Records;
    Trace.Resolver = &Resolver;
    Trace.Resources = Prepared->argsFor({0, 0, 0}, {}).Resources;
    Trace.LaunchSize = {LaunchCount, 1, 1};
  }

  ArrayRef<uint32_t> launch(unsigned I) const {
    return ArrayRef(Output).slice(I * 10, 10);
  }

  void checkResults() {
    // 0: opaque triangle, nested trace into miss 1 (222 + 5).
    EXPECT_EQ(launch(0),
              ArrayRef<uint32_t>({1, bits(5.0f), 7, HitKindTriangleBackFace,
                                  bits(-5.0f), bits(0.25f), 227, 0, 1000,
                                  LaunchCount}));
    // 1: any-hit ignores the only candidate: miss 0.
    EXPECT_EQ(launch(1), ArrayRef<uint32_t>({100, bits(100.0f), 1, 0, 0, 0, 0,
                                             1, 1003, LaunchCount}));
    // 2: any-hit accepts and ends the search.
    EXPECT_EQ(launch(2),
              ArrayRef<uint32_t>({1, bits(5.0f), 9, HitKindTriangleBackFace,
                                  bits(-5.0f), bits(0.25f), 0, 10, 1006,
                                  LaunchCount}));
    // 3: both reports commit; the nearer second one wins.
    EXPECT_EQ(launch(3),
              ArrayRef<uint32_t>({2, bits(4.5f), 10, 6, bits(30.0f),
                                  bits(0.25f), 0, 2, 1009, LaunchCount}));
    // 4: any-hit ends the search on the first report.
    EXPECT_EQ(launch(4),
              ArrayRef<uint32_t>({2, bits(5.5f), 11, 5, bits(40.0f),
                                  bits(0.75f), 0, 10, 1012, LaunchCount}));
    // The intersection stage returned right after an ending report.
    EXPECT_EQ(Output[60], 4u) << "instance 10 reported twice";
    EXPECT_EQ(Output[61], 0u) << "instance 11 never got past its report";
    // 5: nothing there: miss 0.
    EXPECT_EQ(launch(5), ArrayRef<uint32_t>({100, bits(100.0f), 5, 0, 0, 0, 0,
                                             0, 1015, LaunchCount}));
  }

  static constexpr uint32_t LaunchCount = 6;
  Context Ctx;
  std::vector<std::unique_ptr<CompiledStage>> Stages;
  std::vector<GeometryDesc> OpaqueGeom = {triangleGeometry(triangle())};
  std::vector<GeometryDesc> NonOpaqueGeom = {triangleGeometry(triangle(), 0)};
  std::vector<GeometryDesc> BoxGeom = {aabbGeometry(unitBox(), 0)};
  Blob Opaque, NonOpaque, Box, Tlas;
  MapResolver Resolver;
  RayPipeline Pipeline;
  ShaderTable RayGenTable, MissTable, HitTable, CallableTable;
  IndexRecords Records;
  std::vector<uint32_t> Output;
  FemeDescriptor Descriptor;
  std::optional<PreparedDispatch> Prepared;
  PreparedTrace Trace;
};

TEST_F(RayPipelineTest, TracesMatchAnalyticResults) {
  ASSERT_THAT_ERROR(dispatchRays(Pipeline, Trace), Succeeded());
  checkResults();
}

TEST_F(RayPipelineTest, ThreadPoolDispatchMatchesSerial) {
  llvm::DefaultThreadPool Pool(llvm::hardware_concurrency(3));
  ASSERT_THAT_ERROR(dispatchRays(Pipeline, Trace, &Pool), Succeeded());
  checkResults();
}

TEST_F(RayPipelineTest, RecursionBeyondTheLimitIsAnError) {
  Pipeline.Limits.MaxRecursionDepth = 1;
  EXPECT_THAT_ERROR(dispatchRays(Pipeline, Trace),
                    FailedWithMessage(testing::HasSubstr("recursion depth")));
  // The refused nested trace never reached miss 1; everything else ran.
  EXPECT_EQ(launch(0)[6], 0u);
  EXPECT_EQ(launch(0)[0], 1u);
  EXPECT_EQ(launch(5)[0], 100u);
}

TEST_F(RayPipelineTest, NullMissRecordRunsNoShader) {
  // A null miss record means no shader runs: the payload stays zero.
  MissTable.Bytes.clear();
  MissTable.add(UINT32_MAX, 0);
  MissTable.add(2, 5);
  Trace.Miss = MissTable.region();
  ASSERT_THAT_ERROR(dispatchRays(Pipeline, Trace), Succeeded());
  EXPECT_EQ(launch(5)[0], 0u);
  EXPECT_EQ(launch(1)[7], 1u) << "any-hit still ran";
  EXPECT_EQ(launch(0)[6], 227u);
}

TEST_F(RayPipelineTest, OutOfRangeRecordsAreErrors) {
  HitTable.Bytes.resize(2 * RecordStride);
  Trace.HitGroup = HitTable.region();
  EXPECT_THAT_ERROR(dispatchRays(Pipeline, Trace),
                    FailedWithMessage(testing::HasSubstr("outside the shader "
                                                         "table")));
  // Instances 0 and 1 still resolved.
  EXPECT_EQ(launch(0)[0], 1u);
  EXPECT_EQ(launch(1)[0], 100u);
}

TEST_F(RayPipelineTest, RecordsNamingAnotherKindOfGroupAreErrors) {
  Pipeline.Groups[0].GeneralKind = RayGeneralKind::RayGeneration;
  Pipeline.Groups[1].GeneralKind = RayGeneralKind::Miss;
  Pipeline.Groups[2].GeneralKind = RayGeneralKind::Miss;
  Pipeline.Groups[3].GeneralKind = RayGeneralKind::Callable;
  // Miss 0 is the callable group: launches that miss report an error, and
  // the callable stage never runs with a payload as its callable data.
  MissTable.Bytes.clear();
  MissTable.add(3, 0);
  MissTable.add(2, 5);
  Trace.Miss = MissTable.region();
  EXPECT_THAT_ERROR(dispatchRays(Pipeline, Trace),
                    FailedWithMessage(testing::HasSubstr("another kind")));
  EXPECT_EQ(launch(5)[0], 0u);
  EXPECT_EQ(launch(0)[6], 227u) << "miss 1 still ran";

  // A miss group as ray generation runs nothing at all.
  std::fill(Output.begin(), Output.end(), 0);
  RayGenTable.Bytes.clear();
  RayGenTable.add(1, 0);
  Trace.RayGen = RayGenTable.region();
  EXPECT_THAT_ERROR(dispatchRays(Pipeline, Trace),
                    FailedWithMessage(testing::HasSubstr("another kind")));
  EXPECT_THAT(Output, testing::Each(0u));
}

TEST_F(RayPipelineTest, StackBudgetRefusesNestedCalls) {
  Pipeline.Limits.StackBudget = 1;
  EXPECT_THAT_ERROR(dispatchRays(Pipeline, Trace),
                    FailedWithMessage(testing::HasSubstr("stack budget")));
  EXPECT_EQ(launch(0)[0], 0u) << "the primary trace was refused";
}

TEST_F(RayPipelineTest, PerEntryResourcesOverrideTraceResources) {
  // Both intersection groups write through their own bindings.
  std::vector<uint32_t> Other(Output.size(), 0);
  FemeDescriptor OtherDescriptor = uavOver(Other);
  DispatchResources Resources;
  Resources.ResourceHeap = {&OtherDescriptor, 1};
  PreparedDispatch OtherPrepared = PreparedDispatch::create(
      Stages[8]->getResourceInfo(), Resources, {1, 1, 1});
  FemeShaderResources OtherResources =
      OtherPrepared.argsFor({0, 0, 0}, {}).Resources;
  Pipeline.Groups[7].IntersectionResources = &OtherResources;
  Pipeline.Groups[8].IntersectionResources = &OtherResources;
  ASSERT_THAT_ERROR(dispatchRays(Pipeline, Trace), Succeeded());
  EXPECT_EQ(Output[60], 0u);
  EXPECT_EQ(Other[60], 4u);
  EXPECT_EQ(Other[61], 0u);
  // Everything else still used the trace's bindings.
  EXPECT_EQ(launch(3)[0], 2u);
  EXPECT_EQ(launch(0)[6], 227u);
}

TEST_F(RayPipelineTest, PipelineRayFlagsApplyToEveryTrace) {
  Pipeline.RayFlags = RayFlagSkipProceduralPrimitives;
  ASSERT_THAT_ERROR(dispatchRays(Pipeline, Trace), Succeeded());
  // The procedural instances are skipped; their intersection stage never
  // runs. Triangles still hit.
  EXPECT_EQ(launch(3)[0], 100u);
  EXPECT_EQ(launch(4)[0], 100u);
  // D3D12's RayFlags() includes the pipeline's flags.
  EXPECT_EQ(launch(3)[4], uint32_t(RayFlagSkipProceduralPrimitives));
  EXPECT_EQ(Output[60], 0u);
  EXPECT_EQ(launch(0)[0], 1u);
  EXPECT_EQ(launch(0)[6], 227u);
}

TEST_F(RayPipelineTest, PipelineRayFlagsCanStayOutOfIncomingRayFlags) {
  Pipeline.RayFlags = RayFlagSkipProceduralPrimitives;
  Pipeline.IncomingRayFlagsIncludePipelineFlags = false;
  ASSERT_THAT_ERROR(dispatchRays(Pipeline, Trace), Succeeded());
  EXPECT_EQ(launch(3)[0], 100u);
  // Vulkan's IncomingRayFlagsKHR reports only the trace's own flags.
  EXPECT_EQ(launch(3)[4], 0u);
}

} // namespace
