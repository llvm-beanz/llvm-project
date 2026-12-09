//===- StageStorageTest.cpp - Tests for feme::graphics::StageStorage ----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// (Roadmap L98(a)) Covers `buildStageStorage`'s acceptance of a 16-bit
// `float16_t` element (stored as a widened `float32`, per
// `StageStorage.h`'s own "Scope" comment) alongside its continued
// rejection of any other still-unsupported scalar width.
//
//===----------------------------------------------------------------------===//

#include "feme/Graphics/StageStorage.h"

#include "feme/Graphics/Pipeline.h"

#include "llvm/Testing/Support/Error.h"
#include "gtest/gtest.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

using namespace llvm;
using namespace feme;
using namespace feme::graphics;

namespace {

SignatureElement makeElement(uint32_t ElementID, SignatureDirection Dir,
                             SignatureComponentType ComponentType,
                             uint32_t BitWidth) {
  SignatureElement Elt;
  Elt.ElementID = ElementID;
  Elt.Direction = Dir;
  Elt.Location = 0;
  Elt.ComponentType = ComponentType;
  Elt.ComponentCount = 1;
  Elt.BitWidth = BitWidth;
  return Elt;
}

TEST(StageStorageTest,
     NativeStagePipelineRetainsReflectionAndExecutesVertices) {
  struct NativeStorage {
    std::vector<uint8_t> Signature;
    std::array<cpu::BoundResourceRange, 1> Ranges{
        cpu::BoundResourceRange{2, 3, 1, 2, cpu::BoundResourceClass::Buffer,
                                cpu::BoundResourceNamespace::SRV}};
    unsigned *Retired;
  };
  unsigned Retired = 0;
  {
    EntrySignature Sig;
    Sig.Elements = {makeElement(0, SignatureDirection::Output,
                                SignatureComponentType::UInt, 32)};
    auto Storage = std::make_unique<NativeStorage>();
    Storage->Signature = serializeSignature(Sig);
    Storage->Retired = &Retired;
    auto Signature = ArrayRef<uint8_t>(Storage->Signature);
    cpu::ResourceInfoView Info;
    Info.ReservedResourceHeapSize = 3;
    Info.BoundRanges = Storage->Ranges;
    auto Entry = +[](const cpu::FemeVertexArgs *Args) {
      const auto &Element = Args->OutputLayout->Elements[0];
      auto *Source =
          static_cast<const uint32_t *>(Args->Resources->ResourceHeap[2].Data);
      auto *Output = static_cast<uint8_t *>(Args->Outputs);
      for (uint32_t I = 0; I < Args->InvocationCount; ++I) {
        uint32_t Value = Source[Args->Invocations[I].VertexID] + 11;
        std::memcpy(Output + Element.DataOffset + I * Element.InvocationStride,
                    &Value, sizeof(Value));
      }
    };
    auto Stage = std::make_shared<cpu::ExecutableStage>(
        cpu::ExecutableStage::StorageOwner(
            Storage.release(),
            [](void *Context) {
              auto *Storage = static_cast<NativeStorage *>(Context);
              ++*Storage->Retired;
              delete Storage;
            }),
        reinterpret_cast<void *>(Entry), ShaderStage::Vertex, Info, 4,
        std::array<uint32_t, 3>{1, 1, 1}, cpu::GroupSharedRequirements{}, 0,
        Signature);
    GraphicsPipeline Pipeline(Stage, nullptr, PrimitiveTopology::PointList,
                              RasterState{}, DepthState{}, BlendMode::Replace,
                              1, {});
    Stage.reset();
    EXPECT_EQ(Retired, 0u);
    auto Parsed = getStageSignature(Pipeline.getVertexStage());
    ASSERT_THAT_EXPECTED(Parsed, Succeeded());
    auto Output = buildStageStorage(*Parsed, SignatureDirection::Output, 3);
    ASSERT_THAT_EXPECTED(Output, Succeeded());
    auto Layout = Output->layout();
    uint32_t Source[] = {50, 70, 90};
    cpu::FemeDescriptor Descriptor{};
    Descriptor.Data = Source;
    Descriptor.SizeInBytes = sizeof(Source);
    Descriptor.Kind = uint32_t(cpu::ResourceKind::Raw);
    cpu::BoundResourceBinding Binding{
        2, 3, {&Descriptor, 1}, cpu::BoundResourceNamespace::SRV};
    cpu::FemeVertexInvocation Invocations[3]{};
    Invocations[1].VertexID = 2;
    Invocations[2].VertexID = 1;
    cpu::VertexResources Resources;
    Resources.BoundResources = {&Binding, 1};
    Resources.OutputLayout = &Layout;
    Resources.Outputs = Output->Data.data();
    Resources.Invocations = Invocations;
    auto Prepared = cpu::PreparedVertexBatch::create(
        Pipeline.getVertexStage().getResourceInfo(), Resources);
    ASSERT_THAT_ERROR(Pipeline.getVertexStage().invokeVertices(Prepared),
                      Succeeded());
    EXPECT_EQ(Output->readRaw(0, 0, 0), 61u);
    EXPECT_EQ(Output->readRaw(0, 0, 1), 101u);
    EXPECT_EQ(Output->readRaw(0, 0, 2), 81u);
    EXPECT_EQ(Retired, 0u);
  }
  EXPECT_EQ(Retired, 1u);
}

// A 16-bit `Float` element is accepted -- and, per the widened-storage
// design, reads/writes as an ordinary 32-bit slot: `readRaw`/`writeRaw`
// (and their `readFloat`/`writeFloat` wrappers) require no special-casing
// at all, since the compiled wrapper is responsible for the actual
// `half`<->`float` conversion at its own load/store boundary, not this
// storage layer.
TEST(StageStorageTest, AcceptsWidenedHalfFloatElement) {
  EntrySignature Sig;
  Sig.Elements = {makeElement(0, SignatureDirection::Output,
                              SignatureComponentType::Float,
                              /*BitWidth=*/16)};

  Expected<StageStorage> Storage = buildStageStorage(
      Sig, SignatureDirection::Output, /*InvocationCount=*/2);
  ASSERT_THAT_EXPECTED(Storage, Succeeded());

  Storage->writeFloat(0, 0, /*Invocation=*/0, 0.125f);
  Storage->writeFloat(0, 0, /*Invocation=*/1, 0.25f);
  EXPECT_FLOAT_EQ(Storage->readFloat(0, 0, /*Invocation=*/0), 0.125f);
  EXPECT_FLOAT_EQ(Storage->readFloat(0, 0, /*Invocation=*/1), 0.25f);
}

// A 16-bit element that is *not* `Float`-typed has no widened-storage
// interpretation (there is no analogous "widen a 16-bit int/bool into a
// real 32-bit value" story -- unlike a `half`, a 16-bit integer's own raw
// bits are its whole value, and FeMe's `SignatureComponentType` has no
// such 16-bit-integer shape today regardless), so it is still rejected
// exactly like any other unimplemented width.
TEST(StageStorageTest, RejectsNonFloat16BitElement) {
  EntrySignature Sig;
  Sig.Elements = {makeElement(0, SignatureDirection::Output,
                              SignatureComponentType::SInt,
                              /*BitWidth=*/16)};

  Expected<StageStorage> Storage = buildStageStorage(
      Sig, SignatureDirection::Output, /*InvocationCount=*/1);
  EXPECT_THAT_EXPECTED(Storage, Failed());
}

// A genuinely unsupported width (neither the ordinary 32-bit case nor the
// 16-bit-widened-`Float` exception) is still rejected.
TEST(StageStorageTest, RejectsUnsupportedBitWidth) {
  EntrySignature Sig;
  Sig.Elements = {makeElement(0, SignatureDirection::Output,
                              SignatureComponentType::Float,
                              /*BitWidth=*/64)};

  Expected<StageStorage> Storage = buildStageStorage(
      Sig, SignatureDirection::Output, /*InvocationCount=*/1);
  EXPECT_THAT_EXPECTED(Storage, Failed());
}

} // namespace
