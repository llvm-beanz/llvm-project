//===- StageLinkTest.cpp - Tests for the cross-stage attribute linker -----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Covers `feme::graphics::linkStageElements`/`copyLinkedElements` on their
// own, independently of any compiled stage: the roadmap H4 replacement for
// the hand-built shared `FemeStageLayout` roadmap G5/R34 documented as a
// stand-in for a real cross-stage attribute linker.
//
//===----------------------------------------------------------------------===//

#include "feme/Graphics/StageLink.h"

#include "feme/Core/Signature.h"
#include "feme/Graphics/StageStorage.h"
#include "llvm/Testing/Support/Error.h"
#include "gtest/gtest.h"

using namespace feme;
using namespace feme::graphics;
using namespace llvm;

namespace {

SignatureElement makeElement(uint32_t ElementID, SignatureDirection Dir,
                             std::optional<uint32_t> Location,
                             uint32_t ComponentCount = 1) {
  SignatureElement Elt;
  Elt.ElementID = ElementID;
  Elt.Direction = Dir;
  Elt.Location = Location;
  Elt.ComponentType = SignatureComponentType::Float;
  Elt.ComponentCount = ComponentCount;
  Elt.BitWidth = 32;
  if (Dir == SignatureDirection::PatchInput ||
      Dir == SignatureDirection::PatchOutput)
    Elt.Frequency = SignatureFrequency::PerPatch;
  return Elt;
}

TEST(StageLinkTest, LinksByLocationNotByElementID) {
  EntrySignature Producer;
  Producer.Elements = {makeElement(7, SignatureDirection::Output, 1),
                       makeElement(9, SignatureDirection::Output, 0)};
  EntrySignature Consumer;
  Consumer.Elements = {makeElement(0, SignatureDirection::Input, 0),
                       makeElement(1, SignatureDirection::Input, 1)};

  Expected<SmallVector<LinkedStageElement, 4>> Links = linkStageElements(
      Producer, SignatureDirection::Output, Consumer, SignatureDirection::Input,
      "producer output -> consumer input");
  ASSERT_THAT_EXPECTED(Links, Succeeded());
  ASSERT_EQ(Links->size(), 2u);
  // Location 0 is producer element 9, consumer element 0.
  EXPECT_EQ((*Links)[0].SourceElementID, 9u);
  EXPECT_EQ((*Links)[0].DestElementID, 0u);
  // Location 1 is producer element 7, consumer element 1.
  EXPECT_EQ((*Links)[1].SourceElementID, 7u);
  EXPECT_EQ((*Links)[1].DestElementID, 1u);
}

// (Roadmap L94(h)) SPIR-V's `Component` decoration lets several loose
// varyings share one `Location`, each in its own disjoint sub-range of
// components (e.g. two `vec2`s at `Location=0`, one at `Component=0` and
// the other at `Component=2`). Before this fix, `findProducer` matched
// only by `Location`/`Index`, so it always found whichever same-`Location`
// producer element happened to come first, ignoring `Component` entirely
// -- silently linking the wrong pair of elements whenever more than one
// producer element shared a consumer's `Location`.
TEST(StageLinkTest, LinksByLocationAndComponentWhenBothArePacked) {
  EntrySignature Producer;
  SignatureElement LowHalf =
      makeElement(9, SignatureDirection::Output, 0, /*ComponentCount=*/2);
  SignatureElement HighHalf =
      makeElement(7, SignatureDirection::Output, 0, /*ComponentCount=*/2);
  HighHalf.FirstComponent = 2;
  Producer.Elements = {LowHalf, HighHalf};

  EntrySignature Consumer;
  SignatureElement ConsumerLow =
      makeElement(0, SignatureDirection::Input, 0, /*ComponentCount=*/2);
  SignatureElement ConsumerHigh =
      makeElement(1, SignatureDirection::Input, 0, /*ComponentCount=*/2);
  ConsumerHigh.FirstComponent = 2;
  Consumer.Elements = {ConsumerLow, ConsumerHigh};

  Expected<SmallVector<LinkedStageElement, 4>> Links = linkStageElements(
      Producer, SignatureDirection::Output, Consumer, SignatureDirection::Input,
      "producer output -> consumer input");
  ASSERT_THAT_EXPECTED(Links, Succeeded());
  ASSERT_EQ(Links->size(), 2u);
  // Component 0's consumer (element 0) must link against component 0's
  // producer (element 9), not component 2's (element 7).
  EXPECT_EQ((*Links)[0].SourceElementID, 9u);
  EXPECT_EQ((*Links)[0].DestElementID, 0u);
  // Component 2's consumer (element 1) must link against component 2's
  // producer (element 7).
  EXPECT_EQ((*Links)[1].SourceElementID, 7u);
  EXPECT_EQ((*Links)[1].DestElementID, 1u);
}

TEST(StageLinkTest, LinksSystemValuesBySystemValue) {
  EntrySignature Producer;
  SignatureElement Factor =
      makeElement(3, SignatureDirection::PatchOutput, std::nullopt);
  Factor.SystemValue = SignatureSystemValue::TessFactorEdge;
  Factor.RowCount = 4;
  Producer.Elements = {Factor};

  EntrySignature Consumer;
  SignatureElement ConsumedFactor =
      makeElement(0, SignatureDirection::PatchInput, std::nullopt);
  ConsumedFactor.SystemValue = SignatureSystemValue::TessFactorEdge;
  ConsumedFactor.RowCount = 4;
  Consumer.Elements = {ConsumedFactor};

  Expected<SmallVector<LinkedStageElement, 4>> Links = linkStageElements(
      Producer, SignatureDirection::PatchOutput, Consumer,
      SignatureDirection::PatchInput, "patch constants -> domain");
  ASSERT_THAT_EXPECTED(Links, Succeeded());
  ASSERT_EQ(Links->size(), 1u);
  EXPECT_EQ((*Links)[0].SourceElementID, 3u);
  EXPECT_EQ((*Links)[0].DestElementID, 0u);
  EXPECT_EQ((*Links)[0].RowCount, 4u);
}

// A DXBC-converted hull shader whose fork phase indexes its edge factors
// declares them as one arrayed `SV_TessFactor`, while its domain shader
// declares one element per factor (and vice versa); each consumer row must
// read the producer row with its own semantic index.
TEST(StageLinkTest, LinksSplitAndArrayedSemanticSystemValuesByIndex) {
  auto factor = [](uint32_t ID, SignatureDirection Dir, uint32_t Index,
                   uint32_t Rows) {
    SignatureElement Elt = makeElement(ID, Dir, std::nullopt);
    Elt.SystemValue = SignatureSystemValue::TessFactorEdge;
    Elt.SemanticName = "SV_TessFactor";
    Elt.SemanticIndex = Index;
    Elt.RowCount = Rows;
    return Elt;
  };
  EntrySignature Arrayed;
  Arrayed.Elements = {factor(0, SignatureDirection::PatchOutput, 0, 4)};
  EntrySignature Split;
  for (uint32_t I = 0; I != 4; ++I)
    Split.Elements.push_back(
        factor(I + 1, SignatureDirection::PatchInput, 3 - I, 1));

  Expected<SmallVector<LinkedStageElement, 4>> Links = linkStageElements(
      Arrayed, SignatureDirection::PatchOutput, Split,
      SignatureDirection::PatchInput, "patch constants -> domain");
  ASSERT_THAT_EXPECTED(Links, Succeeded());
  Expected<StageStorage> From = buildStageStorage(
      Arrayed, SignatureDirection::PatchOutput, /*InvocationCount=*/1);
  ASSERT_THAT_EXPECTED(From, Succeeded());
  for (uint32_t Row = 0; Row != 4; ++Row)
    From->writeFloat(0, 0, 0, 10.0f + Row, Row);
  Expected<StageStorage> To =
      buildStageStorage(Split, SignatureDirection::PatchInput, 1,
                        /*AllInputSystemValuesAreStorageBacked=*/true);
  ASSERT_THAT_EXPECTED(To, Succeeded());
  copyLinkedElements(*From, *To, *Links, /*InvocationCount=*/1, {});
  for (uint32_t I = 0; I != 4; ++I)
    EXPECT_FLOAT_EQ(To->readFloat(I + 1, 0, 0), 13.0f - I);

  // The reverse: split producer elements feeding one arrayed consumer.
  EntrySignature SplitOut;
  for (uint32_t I = 0; I != 4; ++I)
    SplitOut.Elements.push_back(
        factor(I, SignatureDirection::PatchOutput, 3 - I, 1));
  EntrySignature ArrayedIn;
  ArrayedIn.Elements = {factor(0, SignatureDirection::PatchInput, 0, 4)};
  Links = linkStageElements(SplitOut, SignatureDirection::PatchOutput,
                            ArrayedIn, SignatureDirection::PatchInput,
                            "patch constants -> domain");
  ASSERT_THAT_EXPECTED(Links, Succeeded());
  From = buildStageStorage(SplitOut, SignatureDirection::PatchOutput, 1);
  ASSERT_THAT_EXPECTED(From, Succeeded());
  for (uint32_t I = 0; I != 4; ++I)
    From->writeFloat(I, 0, 0, 20.0f + I);
  To = buildStageStorage(ArrayedIn, SignatureDirection::PatchInput, 1,
                         /*AllInputSystemValuesAreStorageBacked=*/true);
  ASSERT_THAT_EXPECTED(To, Succeeded());
  copyLinkedElements(*From, *To, *Links, /*InvocationCount=*/1, {});
  for (uint32_t Row = 0; Row != 4; ++Row)
    EXPECT_FLOAT_EQ(To->readFloat(0, 0, 0, Row), 23.0f - Row);
}

TEST(StageLinkTest, RejectsAConsumerInputWithNoProducer) {
  EntrySignature Producer;
  Producer.Elements = {makeElement(0, SignatureDirection::Output, 0)};
  EntrySignature Consumer;
  Consumer.Elements = {makeElement(0, SignatureDirection::Input, 4)};

  Expected<SmallVector<LinkedStageElement, 4>> Links = linkStageElements(
      Producer, SignatureDirection::Output, Consumer, SignatureDirection::Input,
      "producer output -> consumer input");
  ASSERT_THAT_ERROR(Links.takeError(), Failed());
}

// (Roadmap L238) A system-value consumer element (e.g. `SV_Position`)
// with no matching producer is legal per the Vulkan spec -- "Any input
// value that does not have a matching output value is undefined" -- so,
// unlike the ordinary `Location`-addressed case just above
// (`RejectsAConsumerInputWithNoProducer`), `linkStageElements` must not
// fail here. Instead it must record a `HasProducer=false` link so
// `copyLinkedElements` (see `WritesZeroForAProducerlessSystemValueLink`
// below) knows to synthesize a value rather than dereference a
// nonexistent producer.
TEST(StageLinkTest, AcceptsAProducerlessSystemValueConsumer) {
  EntrySignature Producer;
  Producer.Elements = {}; // No stage-IO globals at all (roadmap H4h/L238
                          // `EmptyVertexSource`'s own real shape).
  EntrySignature Consumer;
  SignatureElement ConsumedPosition =
      makeElement(0, SignatureDirection::Input, std::nullopt,
                  /*ComponentCount=*/4);
  ConsumedPosition.SystemValue = SignatureSystemValue::Position;
  Consumer.Elements = {ConsumedPosition};

  Expected<SmallVector<LinkedStageElement, 4>> Links = linkStageElements(
      Producer, SignatureDirection::Output, Consumer, SignatureDirection::Input,
      "vertex stage output -> hull stage input");
  ASSERT_THAT_EXPECTED(Links, Succeeded());
  ASSERT_EQ(Links->size(), 1u);
  EXPECT_EQ((*Links)[0].DestElementID, 0u);
  EXPECT_FALSE((*Links)[0].HasProducer);
}

// End-to-end companion to the above: confirms `copyLinkedElements` writes
// a deterministic zero into the destination for a `HasProducer=false`
// link instead of reading from a (nonexistent) producer invocation.
TEST(StageLinkTest, WritesZeroForAProducerlessSystemValueLink) {
  EntrySignature Producer;
  Producer.Elements = {};
  EntrySignature Consumer;
  SignatureElement ConsumedPosition =
      makeElement(0, SignatureDirection::Input, std::nullopt,
                  /*ComponentCount=*/4);
  ConsumedPosition.SystemValue = SignatureSystemValue::Position;
  Consumer.Elements = {ConsumedPosition};

  Expected<SmallVector<LinkedStageElement, 4>> Links = linkStageElements(
      Producer, SignatureDirection::Output, Consumer, SignatureDirection::Input,
      "vertex stage output -> hull stage input");
  ASSERT_THAT_EXPECTED(Links, Succeeded());

  Expected<StageStorage> From = buildStageStorage(
      Producer, SignatureDirection::Output, /*InvocationCount=*/1);
  ASSERT_THAT_EXPECTED(From, Succeeded());
  Expected<StageStorage> To = buildStageStorage(
      Consumer, SignatureDirection::Input, /*InvocationCount=*/1);
  ASSERT_THAT_EXPECTED(To, Succeeded());
  // Poison the destination first so a real write is distinguishable from
  // an accidental no-op leaving stale data behind.
  for (uint32_t C = 0; C != 4; ++C)
    To->writeFloat(0, C, 0, 123.0f);

  copyLinkedElements(*From, *To, *Links, /*InvocationCount=*/1, {});
  for (uint32_t C = 0; C != 4; ++C)
    EXPECT_FLOAT_EQ(To->readFloat(0, C, 0), 0.0f);
}

TEST(StageLinkTest, RejectsAComponentCountMismatch) {
  EntrySignature Producer;
  Producer.Elements = {
      makeElement(0, SignatureDirection::Output, 0, /*ComponentCount=*/2)};
  EntrySignature Consumer;
  Consumer.Elements = {
      makeElement(0, SignatureDirection::Input, 0, /*ComponentCount=*/4)};

  Expected<SmallVector<LinkedStageElement, 4>> Links = linkStageElements(
      Producer, SignatureDirection::Output, Consumer, SignatureDirection::Input,
      "producer output -> consumer input");
  ASSERT_THAT_ERROR(Links.takeError(), Failed());
}

// (Roadmap L94(i)) `VK_KHR_maintenance4` explicitly permits a consumer to
// declare *fewer* vector components than its producer: the consumer reads
// only its own leading components, the producer's trailing ones are
// dropped. This is the mirror image of `RejectsAComponentCountMismatch`
// above (which still rejects the consumer wanting *more* than the
// producer provides): a `vec3` output feeding a `vec2` input must link
// successfully, reading only the first two of the producer's three
// components.
TEST(StageLinkTest, AcceptsAConsumerNarrowerThanItsProducer) {
  EntrySignature Producer;
  Producer.Elements = {
      makeElement(0, SignatureDirection::Output, 0, /*ComponentCount=*/3)};
  EntrySignature Consumer;
  Consumer.Elements = {
      makeElement(0, SignatureDirection::Input, 0, /*ComponentCount=*/2)};

  Expected<SmallVector<LinkedStageElement, 4>> Links = linkStageElements(
      Producer, SignatureDirection::Output, Consumer, SignatureDirection::Input,
      "producer output -> consumer input");
  ASSERT_THAT_EXPECTED(Links, Succeeded());
  ASSERT_EQ(Links->size(), 1u);
  EXPECT_EQ((*Links)[0].ComponentCount, 2u);
}

// (Roadmap H9b) A genuine `RowCount` mismatch -- neither side's own
// dimension is a per-vertex array's own extent -- must still be rejected;
// this row's own `effectiveRowCount` fold only applies when
// `RowCountIsVertexArray` is actually set.
TEST(StageLinkTest, RejectsARowCountMismatchWhenNeitherSideIsAVertexArray) {
  EntrySignature Producer;
  SignatureElement ProducerElt =
      makeElement(0, SignatureDirection::Output, 0, /*ComponentCount=*/4);
  ProducerElt.RowCount = 3;
  Producer.Elements = {ProducerElt};
  EntrySignature Consumer;
  SignatureElement ConsumerElt =
      makeElement(0, SignatureDirection::Input, 0, /*ComponentCount=*/4);
  ConsumerElt.RowCount = 2;
  Consumer.Elements = {ConsumerElt};

  Expected<SmallVector<LinkedStageElement, 4>> Links = linkStageElements(
      Producer, SignatureDirection::Output, Consumer, SignatureDirection::Input,
      "producer output -> consumer input");
  ASSERT_THAT_ERROR(Links.takeError(), Failed());
}

// (Roadmap H9b/L94(h)) A geometry (or hull/domain) entry's own plain
// per-vertex-arrayed varying input -- `layout(location=0) in vec4
// in_color[];` -- must still link successfully against the vertex
// stage's own plain, unarrayed `vec4` output at the same location: the
// two describe the same single-vertex attribute, linked once per
// assembled primitive's own vertex (`feme::graphics::executeDraws`'s own
// per-vertex expansion into separate producer invocations, not a
// same-invocation multi-row copy). `CanonicalizeStage.cpp`'s
// `addElements` (L94(h)) peels the per-vertex array dimension off before
// computing `RowCount`, so this consumer element's own `RowCount` is
// already the real, single-vertex shape (1) here, matching the
// producer's -- `RowCountIsVertexArray` alone must not additionally
// block (or otherwise affect) an ordinary link like this one.
TEST(StageLinkTest,
     LinksAGeometryPerVertexArrayInputAgainstAnUnarrayedProducer) {
  EntrySignature Producer;
  Producer.Elements = {
      makeElement(6, SignatureDirection::Output, 0, /*ComponentCount=*/4)};

  EntrySignature Consumer;
  SignatureElement GeomInColor =
      makeElement(0, SignatureDirection::Input, 0, /*ComponentCount=*/4);
  GeomInColor.RowCount = 1;
  GeomInColor.RowCountIsVertexArray = true;
  Consumer.Elements = {GeomInColor};

  Expected<SmallVector<LinkedStageElement, 4>> Links = linkStageElements(
      Producer, SignatureDirection::Output, Consumer, SignatureDirection::Input,
      "vertex/domain stage output -> geometry stage input");
  ASSERT_THAT_EXPECTED(Links, Succeeded());
  ASSERT_EQ(Links->size(), 1u);
  EXPECT_EQ((*Links)[0].SourceElementID, 6u);
  EXPECT_EQ((*Links)[0].DestElementID, 0u);
  EXPECT_EQ((*Links)[0].RowCount, 1u);
}

// (Roadmap L94(h)) The case `LinksAGeometryPerVertexArrayInputAgainstAn
// UnarrayedProducer` above could not previously represent: a geometry
// entry's own per-vertex-arrayed input that is *also* a genuine,
// independently-meaningful array within each vertex (SPIR-V's own
// consecutive-`Location` array packing, e.g. `layout(location=1) in
// float loose[3];`, one of `dEQP-VK.pipeline.pipeline_library.
// interface_matching.shader_layout_component_matching.*.
// multiple_locations.*`'s own shapes). Before L94(h)'s peeling fix, this
// consumer's own real 3-row array extent was folded together with the
// outer per-vertex dimension into one combined `RowCount` (here, 3 times
// however many vertices the per-vertex array itself spanned), which then
// disagreed with the producer's own genuine, unfolded `RowCount == 3` --
// a `vkQueueSubmit`-time "disagree on component/row count or type".
// After the fix, both sides' `RowCount` already agree (3), with no
// folding needed on this function's part at all.
TEST(StageLinkTest,
     LinksAGeometryPerVertexArrayInputWithAGenuineArrayExtent) {
  EntrySignature Producer;
  SignatureElement VertexOutLoose =
      makeElement(6, SignatureDirection::Output, 1, /*ComponentCount=*/1);
  VertexOutLoose.RowCount = 3;
  Producer.Elements = {VertexOutLoose};

  EntrySignature Consumer;
  SignatureElement GeomInLoose =
      makeElement(0, SignatureDirection::Input, 1, /*ComponentCount=*/1);
  GeomInLoose.RowCount = 3;
  GeomInLoose.RowCountIsVertexArray = true;
  Consumer.Elements = {GeomInLoose};

  Expected<SmallVector<LinkedStageElement, 4>> Links = linkStageElements(
      Producer, SignatureDirection::Output, Consumer, SignatureDirection::Input,
      "vertex/domain stage output -> geometry stage input");
  ASSERT_THAT_EXPECTED(Links, Succeeded());
  ASSERT_EQ(Links->size(), 1u);
  EXPECT_EQ((*Links)[0].RowCount, 3u);
}

// End-to-end companion to the above: confirms `copyLinkedElements` (given
// the already-real `RowCount == 1` a per-vertex-arrayed consumer element
// now carries directly) actually copies the right scalars for each of a
// triangle's 3 vertices, each sourced from its own separate vertex-stage
// invocation via `SourceInvocations` -- exactly `feme::graphics::
// executeDraws`'s own geometry-input expansion (one storage "invocation"
// per (primitive, vertex-in-primitive) pair, not a `Row`-indexed walk
// within one).
TEST(StageLinkTest, CopiesLinkedGeometryPerVertexArrayInput) {
  EntrySignature Producer;
  Producer.Elements = {
      makeElement(0, SignatureDirection::Output, 0, /*ComponentCount=*/1)};

  EntrySignature Consumer;
  SignatureElement GeomInColor =
      makeElement(0, SignatureDirection::Input, 0, /*ComponentCount=*/1);
  GeomInColor.RowCount = 1;
  GeomInColor.RowCountIsVertexArray = true;
  Consumer.Elements = {GeomInColor};

  Expected<SmallVector<LinkedStageElement, 4>> Links = linkStageElements(
      Producer, SignatureDirection::Output, Consumer, SignatureDirection::Input,
      "vertex/domain stage output -> geometry stage input");
  ASSERT_THAT_EXPECTED(Links, Succeeded());

  // 3 real vertex-shader invocations (one triangle's worth).
  Expected<StageStorage> From = buildStageStorage(
      Producer, SignatureDirection::Output, /*InvocationCount=*/3);
  ASSERT_THAT_EXPECTED(From, Succeeded());
  for (uint32_t V = 0; V != 3; ++V)
    From->writeFloat(0, 0, V, static_cast<float>(V) + 10.0f);

  // 3 expanded "invocations" (one per vertex-in-primitive slot), matching
  // `Executor.cpp`'s own `RowCount * GeomVerticesPerPrimitive`-sized
  // `GSInput` storage for a single triangle primitive.
  Expected<StageStorage> To = buildStageStorage(
      Consumer, SignatureDirection::Input, /*InvocationCount=*/3);
  ASSERT_THAT_EXPECTED(To, Succeeded());
  std::vector<uint32_t> SourceInvocations = {0, 1, 2};
  copyLinkedElements(*From, *To, *Links, /*InvocationCount=*/3,
                     SourceInvocations);
  EXPECT_FLOAT_EQ(To->readFloat(0, 0, 0), 10.0f);
  EXPECT_FLOAT_EQ(To->readFloat(0, 0, 1), 11.0f);
  EXPECT_FLOAT_EQ(To->readFloat(0, 0, 2), 12.0f);
}


TEST(StageLinkTest, HonorsAConsumerFilter) {
  EntrySignature Producer;
  Producer.Elements = {makeElement(0, SignatureDirection::Output, 0),
                       makeElement(1, SignatureDirection::Output, 1)};
  EntrySignature Consumer;
  SignatureElement FromPatch = makeElement(5, SignatureDirection::Input, 1);
  FromPatch.FromInputPatch = true;
  Consumer.Elements = {makeElement(4, SignatureDirection::Input, 0), FromPatch};

  Expected<SmallVector<LinkedStageElement, 4>> Links = linkStageElements(
      Producer, SignatureDirection::Output, Consumer, SignatureDirection::Input,
      "producer output -> input patch",
      [](const SignatureElement &Elt) { return Elt.FromInputPatch; });
  ASSERT_THAT_EXPECTED(Links, Succeeded());
  ASSERT_EQ(Links->size(), 1u);
  EXPECT_EQ((*Links)[0].DestElementID, 5u);
  EXPECT_EQ((*Links)[0].SourceElementID, 1u);
}

TEST(StageLinkTest, CopiesLinkedElementsRemappingInvocations) {
  EntrySignature Producer;
  Producer.Elements = {makeElement(9, SignatureDirection::Output, 0)};
  EntrySignature Consumer;
  Consumer.Elements = {makeElement(0, SignatureDirection::Input, 0)};

  Expected<SmallVector<LinkedStageElement, 4>> Links = linkStageElements(
      Producer, SignatureDirection::Output, Consumer, SignatureDirection::Input,
      "producer output -> consumer input");
  ASSERT_THAT_EXPECTED(Links, Succeeded());

  Expected<StageStorage> From = buildStageStorage(
      Producer, SignatureDirection::Output, /*InvocationCount=*/6);
  ASSERT_THAT_EXPECTED(From, Succeeded());
  Expected<StageStorage> To = buildStageStorage(
      Consumer, SignatureDirection::Input, /*InvocationCount=*/2);
  ASSERT_THAT_EXPECTED(To, Succeeded());
  for (uint32_t I = 0; I != 6; ++I)
    From->writeFloat(9, 0, I, static_cast<float>(I) + 0.5f);

  // The second patch of a 2-control-point patch list: producer invocations
  // 2 and 3, not 0 and 1.
  std::vector<uint32_t> SourceInvocations = {2, 3};
  copyLinkedElements(*From, *To, *Links, /*InvocationCount=*/2,
                     SourceInvocations);
  EXPECT_FLOAT_EQ(To->readFloat(0, 0, 0), 2.5f);
  EXPECT_FLOAT_EQ(To->readFloat(0, 0, 1), 3.5f);
}

// (roadmap H5h) `buildStageStorage` skips allocating storage for any
// system-value *input* by default (it assumes the compiled wrapper always
// sources it from a fixed invocation-record field instead), which is wrong
// for a geometry entry's own `gl_in[]`-shaped input: `gl_in[].gl_Position`
// is read through a genuinely dynamic per-vertex-in-primitive index
// (`GeometryWrapper.cpp`'s `lowerGeometryInputLoad`), so it needs the same
// real storage an ordinary varying gets. Without
// `AllInputSystemValuesAreStorageBacked`, the `PrimitiveID` input element
// below gets no storage at all (`Data.size() == 0`), and
// `copyLinkedElements` writes straight past the empty buffer -- this is
// the exact shape that crashed a real `dEQP-VK.geometry.basic.*` case
// (`vkQueueSubmit` heap corruption via `StageStorage::writeRaw`) until
// this row's fix.
//
// (roadmap H112) This test used to use `Position` as its example, but
// `Position` (along with `ClipDistance`/`CullDistance`/`PointSize`) is now
// itself one of the storage-backed exceptions below -- a hull/domain
// stage's own per-control-point forwarding of these needs real storage
// too, see `IsForwardedPerControlPointInput`'s own comment -- so
// `PrimitiveID` (still never storage-backed regardless of this flag, see
// `BuildStageStorageStillSkipsGeometryInvocationRecordSystemValues` below)
// is used here instead to keep testing the same "no exception applies"
// default-skip behavior.
TEST(StageLinkTest, BuildStageStorageSkipsSystemValueInputStorageByDefault) {
  EntrySignature Sig;
  SignatureElement PrimitiveIDIn = makeElement(
      0, SignatureDirection::Input, std::nullopt, /*ComponentCount=*/1);
  PrimitiveIDIn.SystemValue = SignatureSystemValue::PrimitiveID;
  Sig.Elements = {PrimitiveIDIn};

  Expected<StageStorage> Storage =
      buildStageStorage(Sig, SignatureDirection::Input, /*InvocationCount=*/4);
  ASSERT_THAT_EXPECTED(Storage, Succeeded());
  EXPECT_EQ(Storage->Data.size(), 0u);
}

// (roadmap H112) `Position`/`PointSize` inputs (like `ClipDistance`/
// `CullDistance` already did) are now storage-backed unconditionally --
// see `IsForwardedPerControlPointInput`'s own comment in
// `StageStorage.cpp` -- because a hull/domain stage's own wrapper reads
// its per-control-point `Position` input from this same storage, not an
// invocation record (unlike the fragment stage's own `gl_FragCoord`,
// which never goes through this path regardless).
TEST(StageLinkTest, BuildStageStorageAllocatesForwardedPositionInputStorage) {
  EntrySignature Sig;
  SignatureElement PositionIn = makeElement(0, SignatureDirection::Input,
                                            std::nullopt, /*ComponentCount=*/4);
  PositionIn.SystemValue = SignatureSystemValue::Position;
  Sig.Elements = {PositionIn};

  Expected<StageStorage> Storage =
      buildStageStorage(Sig, SignatureDirection::Input, /*InvocationCount=*/4);
  ASSERT_THAT_EXPECTED(Storage, Succeeded());
  EXPECT_GT(Storage->Data.size(), 0u);
}

TEST(StageLinkTest,
     BuildStageStorageAllocatesGeometryInputSystemValueStorageWhenRequested) {
  EntrySignature Sig;
  SignatureElement PositionIn = makeElement(0, SignatureDirection::Input,
                                            std::nullopt, /*ComponentCount=*/4);
  PositionIn.SystemValue = SignatureSystemValue::Position;
  Sig.Elements = {PositionIn};

  Expected<StageStorage> Storage =
      buildStageStorage(Sig, SignatureDirection::Input, /*InvocationCount=*/4,
                        /*AllInputSystemValuesAreStorageBacked=*/true);
  ASSERT_THAT_EXPECTED(Storage, Succeeded());
  EXPECT_GT(Storage->Data.size(), 0u);
}

TEST(StageLinkTest,
     BuildStageStorageStillSkipsGeometryInvocationRecordSystemValues) {
  // `PrimitiveID`/`InvocationID` remain sourced from
  // `FemeGeometryInvocation` even for a geometry entry's own input
  // signature, so they must still get no storage regardless of the new
  // flag.
  EntrySignature Sig;
  SignatureElement PrimitiveIDIn =
      makeElement(0, SignatureDirection::Input, std::nullopt);
  PrimitiveIDIn.SystemValue = SignatureSystemValue::PrimitiveID;
  SignatureElement InvocationIDIn =
      makeElement(1, SignatureDirection::Input, std::nullopt);
  InvocationIDIn.SystemValue = SignatureSystemValue::InvocationID;
  Sig.Elements = {PrimitiveIDIn, InvocationIDIn};

  Expected<StageStorage> Storage =
      buildStageStorage(Sig, SignatureDirection::Input, /*InvocationCount=*/4,
                        /*AllInputSystemValuesAreStorageBacked=*/true);
  ASSERT_THAT_EXPECTED(Storage, Succeeded());
  EXPECT_EQ(Storage->Data.size(), 0u);
}

// End-to-end regression test for the crash itself: links a vertex-stage
// `Position` output into a geometry-stage-shaped `gl_in[]` `Position` input
// (`AllInputSystemValuesAreStorageBacked=true`) and confirms
// `copyLinkedElements` writes/reads it correctly rather than writing past
// an unallocated (zero-size) `Data` buffer.
TEST(StageLinkTest, CopiesLinkedGeometryInputSystemValue) {
  EntrySignature Producer;
  SignatureElement PositionOut = makeElement(
      0, SignatureDirection::Output, std::nullopt, /*ComponentCount=*/4);
  PositionOut.SystemValue = SignatureSystemValue::Position;
  Producer.Elements = {PositionOut};

  EntrySignature Consumer;
  SignatureElement PositionIn = makeElement(0, SignatureDirection::Input,
                                            std::nullopt, /*ComponentCount=*/4);
  PositionIn.SystemValue = SignatureSystemValue::Position;
  Consumer.Elements = {PositionIn};

  Expected<SmallVector<LinkedStageElement, 4>> Links = linkStageElements(
      Producer, SignatureDirection::Output, Consumer, SignatureDirection::Input,
      "vertex stage output -> geometry stage input");
  ASSERT_THAT_EXPECTED(Links, Succeeded());
  ASSERT_EQ(Links->size(), 1u);

  Expected<StageStorage> From = buildStageStorage(
      Producer, SignatureDirection::Output, /*InvocationCount=*/3);
  ASSERT_THAT_EXPECTED(From, Succeeded());
  Expected<StageStorage> To = buildStageStorage(
      Consumer, SignatureDirection::Input, /*InvocationCount=*/3,
      /*AllInputSystemValuesAreStorageBacked=*/true);
  ASSERT_THAT_EXPECTED(To, Succeeded());
  ASSERT_GT(To->Data.size(), 0u);

  for (uint32_t I = 0; I != 3; ++I)
    for (uint32_t C = 0; C != 4; ++C)
      From->writeFloat(0, C, I, static_cast<float>(I * 4 + C));

  copyLinkedElements(*From, *To, *Links, /*InvocationCount=*/3, {});
  for (uint32_t I = 0; I != 3; ++I)
    for (uint32_t C = 0; C != 4; ++C)
      EXPECT_FLOAT_EQ(To->readFloat(0, C, I), static_cast<float>(I * 4 + C));
}

// (Roadmap L344) `copyLinkedPatchFrequencyElements` end-to-end: `From`
// mimics `HullWrapper.cpp`'s diagonal write pattern for a `patch`-frequency
// array indexed per-invocation (`in_te_data0[gl_InvocationID] = value`) --
// each of 3 producer invocations only ever wrote its own `Row == Invocation`
// slot, leaving every other row within its own per-invocation copy as zero.
// Gathering that diagonal should recover the full 3-element array and
// replicate it identically into every one of `To`'s destination invocation
// slots, regardless of which row is later read back from.
TEST(StageLinkTest, GathersPatchFrequencyDiagonalAndReplicatesToEveryDest) {
  EntrySignature Producer;
  SignatureElement PatchArrayOut =
      makeElement(0, SignatureDirection::Output, 0, /*ComponentCount=*/1);
  PatchArrayOut.RowCount = 3;
  PatchArrayOut.Frequency = SignatureFrequency::PerPatch;
  Producer.Elements = {PatchArrayOut};

  EntrySignature Consumer;
  SignatureElement PatchArrayIn =
      makeElement(0, SignatureDirection::Input, 0, /*ComponentCount=*/1);
  PatchArrayIn.RowCount = 3;
  PatchArrayIn.Frequency = SignatureFrequency::PerPatch;
  Consumer.Elements = {PatchArrayIn};

  Expected<SmallVector<LinkedStageElement, 4>> Links = linkStageElements(
      Producer, SignatureDirection::Output, Consumer, SignatureDirection::Input,
      "hull stage output -> patch-constant stage input");
  ASSERT_THAT_EXPECTED(Links, Succeeded());
  ASSERT_EQ(Links->size(), 1u);

  // 3 real Hull control-point invocations, each with its own full-sized
  // (3-row) per-invocation copy, but only ever writing its own diagonal row.
  Expected<StageStorage> From = buildStageStorage(
      Producer, SignatureDirection::Output, /*InvocationCount=*/3);
  ASSERT_THAT_EXPECTED(From, Succeeded());
  for (uint32_t Invocation = 0; Invocation != 3; ++Invocation)
    From->writeFloat(0, 0, Invocation, static_cast<float>(Invocation) + 1.0f,
                     /*Row=*/Invocation);

  // The patch-constant phase only ever reads invocation-slot 0 (there is
  // exactly one logical patch-constant invocation), but allocate 2
  // destination slots to confirm the gathered array is replicated, not
  // just written once.
  Expected<StageStorage> To = buildStageStorage(
      Consumer, SignatureDirection::Input, /*InvocationCount=*/2);
  ASSERT_THAT_EXPECTED(To, Succeeded());

  copyLinkedPatchFrequencyElements(*From, *To, *Links,
                                   /*SourceInvocationCount=*/3,
                                   /*DestInvocationCount=*/2);
  for (uint32_t Dest = 0; Dest != 2; ++Dest)
    for (uint32_t Row = 0; Row != 3; ++Row)
      EXPECT_FLOAT_EQ(To->readFloat(0, 0, Dest, Row),
                      static_cast<float>(Row) + 1.0f)
          << "Dest=" << Dest << " Row=" << Row;
}

// (Roadmap L345) Same diagonal-gather shape as
// `GathersPatchFrequencyDiagonalAndReplicatesToEveryDest` above, but for a
// matrix-typed `patch`-frequency array element (e.g. `mat4x3
// in_te_data0[OUTPUT_PATCH_SIZE]`), where `Link.RowCount` (12) is a
// multiple of `SourceInvocationCount` (3), not equal to it: each producing
// invocation's own diagonal "slot" spans a contiguous block of 4 rows (one
// per matrix column), not a single row. Confirms
// `copyLinkedPatchFrequencyElements` identifies each row's real producing
// invocation by `Row / RowsPerInvocation`.
TEST(StageLinkTest, GathersPatchFrequencyDiagonalBlockForAMatrixArray) {
  EntrySignature Producer;
  SignatureElement PatchArrayOut =
      makeElement(0, SignatureDirection::Output, 0, /*ComponentCount=*/3);
  PatchArrayOut.RowCount = 12;
  PatchArrayOut.Frequency = SignatureFrequency::PerPatch;
  Producer.Elements = {PatchArrayOut};

  EntrySignature Consumer;
  SignatureElement PatchArrayIn =
      makeElement(0, SignatureDirection::Input, 0, /*ComponentCount=*/3);
  PatchArrayIn.RowCount = 12;
  PatchArrayIn.Frequency = SignatureFrequency::PerPatch;
  Consumer.Elements = {PatchArrayIn};

  Expected<SmallVector<LinkedStageElement, 4>> Links = linkStageElements(
      Producer, SignatureDirection::Output, Consumer, SignatureDirection::Input,
      "hull stage output -> patch-constant stage input");
  ASSERT_THAT_EXPECTED(Links, Succeeded());
  ASSERT_EQ(Links->size(), 1u);

  // 3 real Hull control-point invocations, each with its own full-sized
  // (12-row) per-invocation copy, but only ever writing its own 4-row
  // (one matrix's worth of columns) diagonal block.
  Expected<StageStorage> From = buildStageStorage(
      Producer, SignatureDirection::Output, /*InvocationCount=*/3);
  ASSERT_THAT_EXPECTED(From, Succeeded());
  for (uint32_t Invocation = 0; Invocation != 3; ++Invocation)
    for (uint32_t Col = 0; Col != 4; ++Col)
      for (uint32_t C = 0; C != 3; ++C)
        From->writeFloat(0, C, Invocation,
                         static_cast<float>(Invocation * 100 + Col * 10 + C),
                         /*Row=*/Invocation * 4 + Col);

  Expected<StageStorage> To = buildStageStorage(
      Consumer, SignatureDirection::Input, /*InvocationCount=*/2);
  ASSERT_THAT_EXPECTED(To, Succeeded());

  copyLinkedPatchFrequencyElements(*From, *To, *Links,
                                   /*SourceInvocationCount=*/3,
                                   /*DestInvocationCount=*/2);
  for (uint32_t Dest = 0; Dest != 2; ++Dest)
    for (uint32_t Invocation = 0; Invocation != 3; ++Invocation)
      for (uint32_t Col = 0; Col != 4; ++Col)
        for (uint32_t C = 0; C != 3; ++C)
          EXPECT_FLOAT_EQ(
              To->readFloat(0, C, Dest, Invocation * 4 + Col),
              static_cast<float>(Invocation * 100 + Col * 10 + C))
              << "Dest=" << Dest << " Invocation=" << Invocation
              << " Col=" << Col << " C=" << C;
}

} // namespace
