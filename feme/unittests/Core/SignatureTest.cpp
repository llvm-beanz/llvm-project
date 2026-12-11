//===- SignatureTest.cpp - Tests for feme's signature reflection model --===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Core/Signature.h"
#include "feme/Core/SignatureView.h"

#include "llvm/Support/Endian.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Testing/Support/Error.h"
#include "gtest/gtest.h"

#include <array>

using namespace feme;
using namespace llvm;

namespace {

/// A signature element that satisfies every `verifySignature` rule, so each
/// negative test only needs to override the one field it means to violate.
SignatureElement validInputElement(uint32_t ElementID) {
  SignatureElement Elt;
  Elt.ElementID = ElementID;
  Elt.Direction = SignatureDirection::Input;
  Elt.Location = 0;
  Elt.SemanticName = "TEXCOORD";
  Elt.SemanticIndex = 0;
  Elt.SystemValue = SignatureSystemValue::None;
  Elt.ComponentType = SignatureComponentType::Float;
  Elt.BitWidth = 32;
  Elt.FirstComponent = 0;
  Elt.ComponentCount = 4;
  Elt.RowCount = 1;
  Elt.Interpolation = SignatureInterpolationMode::Perspective;
  Elt.Frequency = SignatureFrequency::PerVertex;
  Elt.Stream = 0;
  return Elt;
}

TEST(SignatureTest, VerifyAcceptsAnEmptySignature) {
  EntrySignature Sig;
  EXPECT_TRUE(verifySignature(Sig));
}

TEST(SignatureTest, VerifyAcceptsAValidSignature) {
  EntrySignature Sig;
  Sig.Elements.push_back(validInputElement(0));
  SignatureElement Output = validInputElement(1);
  Output.Direction = SignatureDirection::Output;
  Output.SystemValue = SignatureSystemValue::Position;
  Output.Location = std::nullopt;
  Sig.Elements.push_back(Output);
  EXPECT_TRUE(verifySignature(Sig));
}

TEST(SignatureTest, VerifyRejectsDuplicateElementIDs) {
  EntrySignature Sig;
  Sig.Elements.push_back(validInputElement(0));
  Sig.Elements.push_back(validInputElement(0));
  std::string Errs;
  raw_string_ostream OS(Errs);
  EXPECT_FALSE(verifySignature(Sig, &OS));
  EXPECT_NE(Errs.find("duplicate element ID"), std::string::npos);
}

TEST(SignatureTest, VerifyRejectsOutOfRangeFirstComponent) {
  EntrySignature Sig;
  SignatureElement Elt = validInputElement(0);
  Elt.FirstComponent = 4;
  Sig.Elements.push_back(Elt);
  EXPECT_FALSE(verifySignature(Sig));
}

TEST(SignatureTest, VerifyRejectsZeroComponentCount) {
  EntrySignature Sig;
  SignatureElement Elt = validInputElement(0);
  Elt.ComponentCount = 0;
  Sig.Elements.push_back(Elt);
  EXPECT_FALSE(verifySignature(Sig));
}

TEST(SignatureTest, VerifyRejectsComponentRangeExceedingARegister) {
  EntrySignature Sig;
  SignatureElement Elt = validInputElement(0);
  Elt.FirstComponent = 2;
  Elt.ComponentCount = 4;
  Sig.Elements.push_back(Elt);
  EXPECT_FALSE(verifySignature(Sig));
}

TEST(SignatureTest, VerifyRejectsZeroRowCount) {
  EntrySignature Sig;
  SignatureElement Elt = validInputElement(0);
  Elt.RowCount = 0;
  Sig.Elements.push_back(Elt);
  EXPECT_FALSE(verifySignature(Sig));
}

TEST(SignatureTest, VerifyRejectsInvalidBitWidth) {
  EntrySignature Sig;
  SignatureElement Elt = validInputElement(0);
  Elt.BitWidth = 24;
  Sig.Elements.push_back(Elt);
  std::string Errs;
  raw_string_ostream OS(Errs);
  EXPECT_FALSE(verifySignature(Sig, &OS));
  EXPECT_NE(Errs.find("bit width"), std::string::npos);
}

TEST(SignatureTest, VerifyAcceptsEveryValidBitWidth) {
  for (uint32_t Width : {8u, 16u, 32u, 64u}) {
    EntrySignature Sig;
    SignatureElement Elt = validInputElement(0);
    Elt.BitWidth = Width;
    Sig.Elements.push_back(Elt);
    EXPECT_TRUE(verifySignature(Sig)) << "width " << Width;
  }
}

TEST(SignatureTest, VerifyRejectsSemanticIndexWithoutAName) {
  EntrySignature Sig;
  SignatureElement Elt = validInputElement(0);
  Elt.SemanticName.clear();
  Elt.SemanticIndex = 1;
  Sig.Elements.push_back(Elt);
  EXPECT_FALSE(verifySignature(Sig));
}

TEST(SignatureTest, VerifyAcceptsNoSemanticNameWithZeroIndex) {
  EntrySignature Sig;
  SignatureElement Elt = validInputElement(0);
  Elt.SemanticName.clear();
  Elt.SemanticIndex = 0;
  Sig.Elements.push_back(Elt);
  EXPECT_TRUE(verifySignature(Sig));
}

TEST(SignatureTest, VerifyRejectsPatchDirectionWithoutPerPatchFrequency) {
  EntrySignature Sig;
  SignatureElement Elt = validInputElement(0);
  Elt.Direction = SignatureDirection::PatchInput;
  Elt.Frequency = SignatureFrequency::PerVertex;
  Sig.Elements.push_back(Elt);
  EXPECT_FALSE(verifySignature(Sig));
}

TEST(SignatureTest, VerifyRejectsPerPatchFrequencyOnANonPatchElement) {
  EntrySignature Sig;
  SignatureElement Elt = validInputElement(0);
  Elt.Direction = SignatureDirection::Input;
  Elt.Frequency = SignatureFrequency::PerPatch;
  Sig.Elements.push_back(Elt);
  EXPECT_FALSE(verifySignature(Sig));
}

TEST(SignatureTest, VerifyAcceptsPatchDirectionWithPerPatchFrequency) {
  EntrySignature Sig;
  SignatureElement Elt = validInputElement(0);
  Elt.Direction = SignatureDirection::PatchOutput;
  Elt.Frequency = SignatureFrequency::PerPatch;
  Sig.Elements.push_back(Elt);
  EXPECT_TRUE(verifySignature(Sig));
}

TEST(SignatureTest, VerifyAcceptsAnOutputElementWithTransformFeedbackCapture) {
  EntrySignature Sig;
  SignatureElement Elt = validInputElement(0);
  Elt.Direction = SignatureDirection::Output;
  Elt.XfbBuffer = 0;
  Elt.XfbOffset = 0;
  Elt.XfbStride = 16;
  Sig.Elements.push_back(Elt);
  EXPECT_TRUE(verifySignature(Sig));
}

TEST(SignatureTest,
    VerifyRejectsTransformFeedbackOffsetWithoutABuffer) {
  EntrySignature Sig;
  SignatureElement Elt = validInputElement(0);
  Elt.Direction = SignatureDirection::Output;
  Elt.XfbOffset = 4;
  Sig.Elements.push_back(Elt);
  EXPECT_FALSE(verifySignature(Sig));
}

TEST(SignatureTest,
    VerifyRejectsTransformFeedbackStrideWithoutABuffer) {
  EntrySignature Sig;
  SignatureElement Elt = validInputElement(0);
  Elt.Direction = SignatureDirection::Output;
  Elt.XfbStride = 16;
  Sig.Elements.push_back(Elt);
  EXPECT_FALSE(verifySignature(Sig));
}

TEST(SignatureTest, VerifyRejectsTransformFeedbackBufferOnANonOutputElement) {
  EntrySignature Sig;
  SignatureElement Elt = validInputElement(0);
  Elt.Direction = SignatureDirection::Input;
  Elt.XfbBuffer = 0;
  Sig.Elements.push_back(Elt);
  EXPECT_FALSE(verifySignature(Sig));
}

TEST(SignatureTest, VerifyAcceptsTessellationAndDomainSystemValues) {
  EntrySignature Sig;
  // A quad domain's 4 outer tessellation factors, one per-patch element with
  // RowCount == 4 (see SignatureSystemValue::TessFactorEdge's own comment).
  SignatureElement EdgeFactors = validInputElement(0);
  EdgeFactors.Direction = SignatureDirection::PatchOutput;
  EdgeFactors.Frequency = SignatureFrequency::PerPatch;
  EdgeFactors.SystemValue = SignatureSystemValue::TessFactorEdge;
  EdgeFactors.RowCount = 4;
  Sig.Elements.push_back(EdgeFactors);

  SignatureElement InsideFactors = validInputElement(1);
  InsideFactors.Direction = SignatureDirection::PatchOutput;
  InsideFactors.Frequency = SignatureFrequency::PerPatch;
  InsideFactors.SystemValue = SignatureSystemValue::TessFactorInside;
  InsideFactors.RowCount = 2;
  Sig.Elements.push_back(InsideFactors);

  // The domain stage's own generated-coordinate input.
  SignatureElement Domain = validInputElement(2);
  Domain.SystemValue = SignatureSystemValue::DomainLocation;
  Domain.ComponentCount = 3;
  Sig.Elements.push_back(Domain);

  SignatureElement ControlPointID = validInputElement(3);
  ControlPointID.SystemValue = SignatureSystemValue::OutputControlPointID;
  ControlPointID.ComponentType = SignatureComponentType::UInt;
  Sig.Elements.push_back(ControlPointID);

  EXPECT_TRUE(verifySignature(Sig));
}

TEST(SignatureTest, VerifyReportsEveryViolationNotJustTheFirst) {
  EntrySignature Sig;
  SignatureElement Elt = validInputElement(0);
  Elt.BitWidth = 24;
  Elt.RowCount = 0;
  Sig.Elements.push_back(Elt);
  std::string Errs;
  raw_string_ostream OS(Errs);
  EXPECT_FALSE(verifySignature(Sig, &OS));
  EXPECT_NE(Errs.find("bit width"), std::string::npos);
  EXPECT_NE(Errs.find("row count"), std::string::npos);
}

/// A signature exercising every field this model has, so the round trip
/// test below is not vacuous for any of them.
EntrySignature makeRichSignature() {
  EntrySignature Sig;

  SignatureElement Position = validInputElement(0);
  Position.Direction = SignatureDirection::Output;
  Position.Location = std::nullopt;
  Position.SemanticName = "SV_Position";
  Position.SystemValue = SignatureSystemValue::Position;
  Position.ComponentType = SignatureComponentType::Float;
  Position.BitWidth = 32;
  Position.ComponentCount = 4;
  Position.Interpolation = SignatureInterpolationMode::Flat;
  Sig.Elements.push_back(Position);

  SignatureElement Varying = validInputElement(1);
  Varying.Direction = SignatureDirection::Input;
  Varying.Location = 3;
  Varying.SemanticName = "TEXCOORD";
  Varying.SemanticIndex = 2;
  Varying.ComponentType = SignatureComponentType::SInt;
  Varying.BitWidth = 16;
  Varying.FirstComponent = 1;
  Varying.ComponentCount = 2;
  Varying.RowCount = 3;
  Varying.Interpolation = SignatureInterpolationMode::NoPerspectiveSample;
  Varying.Frequency = SignatureFrequency::PerSample;
  // (Roadmap H5f) Exercises `RowCountIsVertexArray`'s round trip.
  Varying.RowCountIsVertexArray = true;
  Sig.Elements.push_back(Varying);

  SignatureElement Patch = validInputElement(2);
  Patch.Direction = SignatureDirection::PatchOutput;
  Patch.Location = std::nullopt;
  Patch.SemanticName.clear();
  Patch.SemanticIndex = 0;
  Patch.ComponentType = SignatureComponentType::Bool;
  Patch.BitWidth = 8;
  Patch.Frequency = SignatureFrequency::PerPatch;
  Patch.Stream = 0;
  Sig.Elements.push_back(Patch);

  SignatureElement NoName = validInputElement(3);
  NoName.SemanticName.clear();
  NoName.ComponentType = SignatureComponentType::UInt;
  NoName.BitWidth = 64;
  Sig.Elements.push_back(NoName);

  SignatureElement InputPatch = validInputElement(4);
  InputPatch.FromInputPatch = true;
  Sig.Elements.push_back(InputPatch);

  // (Roadmap L82) Exercises `CapturedSelfIndex`'s round trip: a
  // cross-barrier-capture global input read back with "this lane's own"
  // addressing rather than control-point 0's.
  SignatureElement Captured = validInputElement(6);
  Captured.CapturedSelfIndex = true;
  Sig.Elements.push_back(Captured);

  // (Roadmap H21a) Exercises `XfbBuffer`/`XfbOffset`/`XfbStride`'s round
  // trip: an ordinary vertex-shader output captured to transform-feedback
  // buffer 1 at byte offset 16, in a buffer whose vertices are 32 bytes
  // apart.
  SignatureElement XfbCaptured = validInputElement(5);
  XfbCaptured.Direction = SignatureDirection::Output;
  XfbCaptured.SemanticName = "TEXCOORD";
  XfbCaptured.SemanticIndex = 1;
  XfbCaptured.XfbBuffer = 1;
  XfbCaptured.XfbOffset = 16;
  XfbCaptured.XfbStride = 32;
  XfbCaptured.RowCount = 4;
  XfbCaptured.XfbInstanceRows = 2;
  XfbCaptured.XfbInstanceStride = 48;
  Sig.Elements.push_back(XfbCaptured);

  return Sig;
}

TEST(SignatureTest, SerializeParseRoundTrips) {
  EntrySignature Sig = makeRichSignature();
  ASSERT_TRUE(verifySignature(Sig));

  std::vector<uint8_t> Bytes = serializeSignature(Sig);
  Expected<EntrySignature> Parsed = parseSignature(Bytes);
  ASSERT_THAT_EXPECTED(Parsed, Succeeded());
  ASSERT_EQ(Parsed->Elements.size(), Sig.Elements.size());
  std::vector<SignatureElementView> Scratch(Sig.Elements.size());
  ArrayRef<SignatureElementView> Borrowed;
  ASSERT_TRUE(readSignatureView(Bytes, Scratch, Borrowed));
  ASSERT_EQ(Borrowed.size(), Sig.Elements.size());

  for (size_t I = 0, E = Sig.Elements.size(); I != E; ++I) {
    const SignatureElement &Want = Sig.Elements[I];
    auto Check = [&](const auto &Got) {
      EXPECT_EQ(Got.ElementID, Want.ElementID);
      EXPECT_EQ(Got.Direction, Want.Direction);
      EXPECT_EQ(Got.Location, Want.Location);
      EXPECT_EQ(Got.Index, Want.Index);
      EXPECT_EQ(Got.SemanticName, Want.SemanticName);
      EXPECT_EQ(Got.SemanticIndex, Want.SemanticIndex);
      EXPECT_EQ(Got.SystemValue, Want.SystemValue);
      EXPECT_EQ(Got.ComponentType, Want.ComponentType);
      EXPECT_EQ(Got.BitWidth, Want.BitWidth);
      EXPECT_EQ(Got.FirstComponent, Want.FirstComponent);
      EXPECT_EQ(Got.ComponentCount, Want.ComponentCount);
      EXPECT_EQ(Got.RowCount, Want.RowCount);
      EXPECT_EQ(Got.Interpolation, Want.Interpolation);
      EXPECT_EQ(Got.Frequency, Want.Frequency);
      EXPECT_EQ(Got.Stream, Want.Stream);
      EXPECT_EQ(Got.FromInputPatch, Want.FromInputPatch);
      EXPECT_EQ(Got.RowCountIsVertexArray, Want.RowCountIsVertexArray);
      EXPECT_EQ(Got.XfbBuffer, Want.XfbBuffer);
      EXPECT_EQ(Got.XfbOffset, Want.XfbOffset);
      EXPECT_EQ(Got.XfbStride, Want.XfbStride);
      EXPECT_EQ(Got.XfbBufferArrayStride, Want.XfbBufferArrayStride);
      EXPECT_EQ(Got.XfbInstanceRows, Want.XfbInstanceRows);
      EXPECT_EQ(Got.XfbInstanceStride, Want.XfbInstanceStride);
      EXPECT_EQ(Got.CapturedSelfIndex, Want.CapturedSelfIndex);
    };
    Check(Parsed->Elements[I]);
    Check(Borrowed[I]);
  }
}

TEST(SignatureTest, SerializeParseRoundTripsAnEmptySignature) {
  EntrySignature Sig;
  std::vector<uint8_t> Bytes = serializeSignature(Sig);
  Expected<EntrySignature> Parsed = parseSignature(Bytes);
  ASSERT_THAT_EXPECTED(Parsed, Succeeded());
  EXPECT_TRUE(Parsed->Elements.empty());
}

TEST(SignatureTest, VerifyRejectsInconsistentXfbInstanceLayout) {
  EntrySignature Sig = makeRichSignature();
  SignatureElement &Elt = Sig.Elements.back();
  ASSERT_TRUE(verifySignature(Sig));
  Elt.XfbInstanceStride = 0;
  EXPECT_FALSE(verifySignature(Sig));
  Elt.XfbInstanceStride = 48;
  Elt.XfbInstanceRows = 3;
  EXPECT_FALSE(verifySignature(Sig));
}

TEST(SignatureTest, ParseRejectsTooShort) {
  std::vector<uint8_t> Bytes = {1, 2, 3};
  Expected<EntrySignature> Parsed = parseSignature(Bytes);
  EXPECT_THAT_EXPECTED(std::move(Parsed), Failed());
}

TEST(SignatureTest, ParseRejectsWrongVersion) {
  EntrySignature Sig;
  std::vector<uint8_t> Bytes = serializeSignature(Sig);
  // Corrupt the version field (the first little-endian uint32_t).
  Bytes[0] = 0xFF;
  Expected<EntrySignature> Parsed = parseSignature(Bytes);
  EXPECT_THAT_ERROR(
      Parsed.takeError(),
      Failed<StringError>(testing::Property(
          &StringError::getMessage, testing::HasSubstr("ABI version"))));
}

TEST(SignatureTest, ParseRejectsTruncatedSemanticName) {
  EntrySignature Sig;
  Sig.Elements.push_back(validInputElement(0));
  std::vector<uint8_t> Bytes = serializeSignature(Sig);
  // Truncate the buffer to cut the semantic name short.
  Bytes.resize(Bytes.size() - 4);
  Expected<EntrySignature> Parsed = parseSignature(Bytes);
  EXPECT_THAT_EXPECTED(std::move(Parsed), Failed());
}

TEST(SignatureTest, ParseRejectsTrailingBytes) {
  EntrySignature Sig;
  Sig.Elements.push_back(validInputElement(0));
  std::vector<uint8_t> Bytes = serializeSignature(Sig);
  Bytes.push_back(0);
  Bytes.push_back(0);
  Bytes.push_back(0);
  Bytes.push_back(0);
  Expected<EntrySignature> Parsed = parseSignature(Bytes);
  EXPECT_THAT_EXPECTED(std::move(Parsed), Failed());
}

TEST(SignatureTest, ParseRejectsUnknownSystemValue) {
  EntrySignature Sig;
  Sig.Elements.push_back(validInputElement(0));
  std::vector<uint8_t> Bytes = serializeSignature(Sig);

  // The system value field comes right after the semantic name and index;
  // overwrite it with a value past `NumSystemValues`.
  size_t SysValueOffset =
      2 * sizeof(uint32_t) /* version, element count */ +
      6 * sizeof(uint32_t) /* element ID, direction, has-loc, loc, index,
                              name len */
      + Sig.Elements[0].SemanticName.size() + sizeof(uint32_t) /* sem index */;
  uint32_t Bogus = 0xFFFFFFFFu;
  std::memcpy(Bytes.data() + SysValueOffset, &Bogus, sizeof(Bogus));

  Expected<EntrySignature> Parsed = parseSignature(Bytes);
  EXPECT_THAT_ERROR(Parsed.takeError(), Failed<StringError>(testing::Property(
                                            &StringError::getMessage,
                                            testing::HasSubstr("unknown"))));
}

TEST(SignatureTest, BorrowedNamesAndScratchStayCallerOwned) {
  EntrySignature Sig;
  Sig.Elements.push_back(validInputElement(UINT32_MAX));
  Sig.Elements.push_back(validInputElement(0));
  Sig.Elements[0].SemanticName.assign(300, 'a');
  auto Bytes = serializeSignature(Sig);
  std::array<SignatureElementView, 2> Scratch;
  std::array<uint32_t, 2> IDs;
  ArrayRef<SignatureElementView> Elements;
  ASSERT_TRUE(readSignatureView(Bytes, Scratch, Elements));
  ASSERT_EQ(Elements.data(), Scratch.data());
  ASSERT_EQ(Elements.size(), 2u);
  constexpr size_t NameOffset = 8 + 6 * sizeof(uint32_t);
  EXPECT_EQ(Elements[0].SemanticName.data(),
            reinterpret_cast<const char *>(Bytes.data() + NameOffset));
  EXPECT_EQ(Elements[0].SemanticName, Sig.Elements[0].SemanticName);
  Bytes[NameOffset] = 'b';
  EXPECT_EQ(Elements[0].SemanticName.front(), 'b');
  EXPECT_TRUE(verifySignatureView(Elements, IDs));
  EXPECT_EQ(IDs[0], 0u);
  EXPECT_EQ(IDs[1], UINT32_MAX);
  EXPECT_EQ(Elements[0].ElementID, UINT32_MAX);
}

TEST(SignatureTest, BorrowedScratchRefusalDoesNotPublishOrOverwrite) {
  EntrySignature Sig;
  Sig.Elements.push_back(validInputElement(0));
  Sig.Elements.push_back(validInputElement(1));
  auto Bytes = serializeSignature(Sig);
  std::array<SignatureElementView, 1> Short;
  Short[0].ElementID = 1234;
  ArrayRef<SignatureElementView> Elements(Short);
  SignatureReadFailure Failure;
  EXPECT_FALSE(readSignatureView(Bytes, Short, Elements, &Failure));
  EXPECT_EQ(Failure.Error, SignatureReadError::InsufficientScratch);
  EXPECT_TRUE(Elements.empty());
  EXPECT_EQ(Short[0].ElementID, 1234u);
  std::array<SignatureElementView, 2> Scratch;
  ASSERT_TRUE(readSignatureView(Bytes, Scratch, Elements));
  std::array<uint32_t, 1> IDs;
  EXPECT_FALSE(verifySignatureView(Elements, IDs));
}

TEST(SignatureTest, BorrowedValidationSharesOwnedStructuralRules) {
  auto Sig = makeRichSignature();
  auto Check = [&] {
    auto Bytes = serializeSignature(Sig);
    std::vector<SignatureElementView> Scratch(Sig.Elements.size());
    std::vector<uint32_t> IDs(Sig.Elements.size());
    ArrayRef<SignatureElementView> Elements;
    EXPECT_TRUE(readSignatureView(Bytes, Scratch, Elements));
    EXPECT_EQ(verifySignatureView(Elements, IDs), verifySignature(Sig));
    return verifySignatureView(Elements, IDs);
  };
  EXPECT_TRUE(Check());
  Sig.Elements[1].ElementID = Sig.Elements[0].ElementID;
  EXPECT_FALSE(Check());
  Sig = makeRichSignature();
  Sig.Elements[0].ComponentCount = 0;
  EXPECT_FALSE(Check());
  Sig = makeRichSignature();
  Sig.Elements.back().XfbInstanceRows = 3;
  EXPECT_FALSE(Check());
}

TEST(SignatureTest, BorrowedMalformedFramingIsBounded) {
  EntrySignature Sig;
  Sig.Elements.push_back(validInputElement(0));
  auto Original = serializeSignature(Sig);
  std::array<SignatureElementView, 1> Scratch;
  ArrayRef<SignatureElementView> Elements;
  SignatureReadFailure Failure;
  auto Bytes = Original;
  support::endian::write32le(Bytes.data() + sizeof(uint32_t), UINT32_MAX);
  SignatureReader Header(Bytes);
  EXPECT_FALSE(Header.valid());
  EXPECT_FALSE(readSignatureView(Bytes, Scratch, Elements, &Failure));
  EXPECT_EQ(Failure.Error, SignatureReadError::TruncatedField);
  EXPECT_THAT_EXPECTED(parseSignature(Bytes), Failed());
  Bytes = Original;
  support::endian::write32le(Bytes.data() + 3 * sizeof(uint32_t), UINT32_MAX);
  EXPECT_FALSE(readSignatureView(Bytes, Scratch, Elements, &Failure));
  EXPECT_EQ(Failure.Error, SignatureReadError::UnknownEnum);
  Bytes = Original;
  support::endian::write32le(Bytes.data() + 7 * sizeof(uint32_t), UINT32_MAX);
  EXPECT_FALSE(readSignatureView(Bytes, Scratch, Elements, &Failure));
  EXPECT_EQ(Failure.Error, SignatureReadError::TruncatedName);
  Bytes = Original;
  Bytes.pop_back();
  EXPECT_FALSE(readSignatureView(Bytes, Scratch, Elements, &Failure));
  EXPECT_EQ(Failure.Error, SignatureReadError::TruncatedField);
  Bytes = Original;
  Bytes.push_back(0);
  EXPECT_FALSE(readSignatureView(Bytes, Scratch, Elements, &Failure));
  EXPECT_EQ(Failure.Error, SignatureReadError::TrailingBytes);
}

} // namespace
