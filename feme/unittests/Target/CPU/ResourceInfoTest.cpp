//===- ResourceInfoTest.cpp - Tests for feme::cpu::ResourceInfo ----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Target/CPU/ResourceInfo.h"

#include "llvm/AsmParser/Parser.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Testing/Support/Error.h"
#include "gtest/gtest.h"

using namespace feme::cpu;
using namespace llvm;

namespace {

std::unique_ptr<Module> parseIR(LLVMContext &Ctx, StringRef Assembly) {
  SMDiagnostic Err;
  std::unique_ptr<Module> M = parseAssemblyString(Assembly, Err, Ctx);
  if (!M)
    Err.print("ResourceInfoTest", errs());
  return M;
}

TEST(ResourceInfoTest, FromModuleReadsMetadata) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    !feme.cpu.resources = !{!0}
    !0 = !{!"main", i32 0, i1 false, i32 0, i32 0, i32 0, i32 3, i32 5}
  )");
  ASSERT_TRUE(M);

  std::optional<ResourceInfo> Info = ResourceInfo::fromModule(*M, "main");
  ASSERT_TRUE(Info);
  EXPECT_EQ(Info->EntryName, "main");
  EXPECT_EQ(Info->RootConstantSize, 0u);
  EXPECT_FALSE(Info->UsesSamplerHeap);
  EXPECT_EQ(Info->RootConstantSpace, 0u);
  EXPECT_EQ(Info->RootConstantRegister, 0u);
  EXPECT_EQ(Info->RootConstantMinOffset, 0u);
  EXPECT_EQ(Info->StaticHeapIndices, (std::vector<uint32_t>{3, 5}));
}

TEST(ResourceInfoTest, FromModuleReadsRootConstantBinding) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    !feme.cpu.resources = !{!0}
    !0 = !{!"main", i32 32, i1 false, i32 1, i32 2, i32 0}
  )");
  ASSERT_TRUE(M);

  std::optional<ResourceInfo> Info = ResourceInfo::fromModule(*M, "main");
  ASSERT_TRUE(Info);
  EXPECT_EQ(Info->RootConstantSize, 32u);
  EXPECT_EQ(Info->RootConstantSpace, 1u);
  EXPECT_EQ(Info->RootConstantRegister, 2u);
}

TEST(ResourceInfoTest, FromModuleReadsRootConstantMinOffset) {
  // Roadmap H6u: a SPIR-V push-constant block shared by multiple stages,
  // each declaring a nonzero leading `layout(offset=N)`, reflects a
  // `RootConstantMinOffset` above 0 -- see
  // `feme::cpu::ResourceInfo::RootConstantMinOffset`'s own comment.
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    !feme.cpu.resources = !{!0}
    !0 = !{!"main", i32 20, i1 false, i32 0, i32 0, i32 12}
  )");
  ASSERT_TRUE(M);

  std::optional<ResourceInfo> Info = ResourceInfo::fromModule(*M, "main");
  ASSERT_TRUE(Info);
  EXPECT_EQ(Info->RootConstantSize, 20u);
  EXPECT_EQ(Info->RootConstantMinOffset, 12u);
}

TEST(ResourceInfoTest, FromModuleMissingEntryIsNullopt) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    !feme.cpu.resources = !{!0}
    !0 = !{!"other", i32 0, i1 false}
  )");
  ASSERT_TRUE(M);
  EXPECT_FALSE(ResourceInfo::fromModule(*M, "main").has_value());
}

TEST(ResourceInfoTest, FromModuleNoMetadataIsNullopt) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, "");
  ASSERT_TRUE(M);
  EXPECT_FALSE(ResourceInfo::fromModule(*M, "main").has_value());
}

TEST(ResourceInfoTest, ArtifactSymbolName) {
  EXPECT_EQ(getArtifactSymbolName("main"), "feme_cpu_info_main");
}

TEST(ResourceInfoTest, GetDeclaredGroupSizeReadsNumThreadsAttribute) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 { ret void }
    attributes #0 = { "hlsl.numthreads"="8,2,1" }
  )");
  ASSERT_TRUE(M);
  EXPECT_EQ(getDeclaredGroupSize(*M->getFunction("main")),
            (std::array<uint32_t, 3>{8, 2, 1}));
}

TEST(ResourceInfoTest, GetDeclaredGroupSizeDefaultsToOnesWithoutAttribute) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() { ret void }
  )");
  ASSERT_TRUE(M);
  EXPECT_EQ(getDeclaredGroupSize(*M->getFunction("main")),
            (std::array<uint32_t, 3>{1, 1, 1}));
}

TEST(ResourceInfoTest, GetDeclaredGroupSizeDefaultsToOnesWhenMalformed) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @main() #0 { ret void }
    attributes #0 = { "hlsl.numthreads"="8,2" }
  )");
  ASSERT_TRUE(M);
  EXPECT_EQ(getDeclaredGroupSize(*M->getFunction("main")),
            (std::array<uint32_t, 3>{1, 1, 1}));
}

TEST(ResourceInfoTest, SerializeParseRoundTrips) {
  StageArtifactInfo Info;
  Info.WaveSize = 8;
  Info.GroupSize[0] = 64;
  Info.GroupSize[1] = 1;
  Info.GroupSize[2] = 1;
  Info.RootConstantSize = 16;
  Info.RootConstantSpace = 1;
  Info.RootConstantRegister = 3;
  Info.RootConstantMinOffset = 4;
  Info.Flags = FEME_CPU_ARTIFACT_USES_SAMPLER_HEAP;
  Info.StaticHeapIndices = {2, 7, 9};

  std::vector<uint8_t> Bytes = serializeArtifact(Info);
  Expected<StageArtifactInfo> Parsed = parseArtifact(Bytes);
  ASSERT_THAT_EXPECTED(Parsed, Succeeded());
  EXPECT_EQ(Parsed->WaveSize, 8u);
  EXPECT_EQ(Parsed->GroupSize[0], 64u);
  EXPECT_EQ(Parsed->GroupSize[1], 1u);
  EXPECT_EQ(Parsed->GroupSize[2], 1u);
  EXPECT_EQ(Parsed->RootConstantSize, 16u);
  EXPECT_EQ(Parsed->RootConstantSpace, 1u);
  EXPECT_EQ(Parsed->RootConstantRegister, 3u);
  EXPECT_EQ(Parsed->RootConstantMinOffset, 4u);
  EXPECT_EQ(Parsed->Flags,
            static_cast<uint32_t>(FEME_CPU_ARTIFACT_USES_SAMPLER_HEAP));
  EXPECT_EQ(Parsed->StaticHeapIndices, (std::vector<uint32_t>{2, 7, 9}));
}

TEST(ResourceInfoTest, ParseRejectsTooShort) {
  std::vector<uint8_t> Bytes = {1, 2, 3};
  Expected<StageArtifactInfo> Parsed = parseArtifact(Bytes);
  EXPECT_THAT_EXPECTED(std::move(Parsed), Failed());
}

TEST(ResourceInfoTest, ParseRejectsWrongVersion) {
  StageArtifactInfo Info;
  std::vector<uint8_t> Bytes = serializeArtifact(Info);
  // Corrupt the version field (the first little-endian uint32_t).
  Bytes[0] = 0xFF;
  Expected<StageArtifactInfo> Parsed = parseArtifact(Bytes);
  EXPECT_THAT_ERROR(
      Parsed.takeError(),
      Failed<StringError>(testing::Property(
          &StringError::getMessage, testing::HasSubstr("ABI version"))));
}

TEST(ResourceInfoTest, ParseRejectsInconsistentHeapIndexCount) {
  StageArtifactInfo Info;
  Info.StaticHeapIndices = {1, 2, 3};
  std::vector<uint8_t> Bytes = serializeArtifact(Info);
  Bytes.pop_back(); // Truncate one heap index short.
  Bytes.pop_back();
  Bytes.pop_back();
  Bytes.pop_back();
  Expected<StageArtifactInfo> Parsed = parseArtifact(Bytes);
  EXPECT_THAT_EXPECTED(std::move(Parsed), Failed());
}

TEST(ResourceInfoTest, EmitAndReadArtifactGlobalRoundTrips) {
  LLVMContext Ctx;
  Module M("M", Ctx);
  StageArtifactInfo Info;
  Info.WaveSize = 4;
  Info.RootConstantSize = 8;
  Info.StaticHeapIndices = {0, 1};

  GlobalVariable *GV = emitArtifactGlobal(M, "main", Info);
  ASSERT_TRUE(GV);
  EXPECT_EQ(GV->getName(), "feme_cpu_info_main");

  std::optional<StageArtifactInfo> RoundTripped = readArtifactGlobal(M, "main");
  ASSERT_TRUE(RoundTripped);
  EXPECT_EQ(RoundTripped->WaveSize, 4u);
  EXPECT_EQ(RoundTripped->RootConstantSize, 8u);
  EXPECT_EQ(RoundTripped->StaticHeapIndices, (std::vector<uint32_t>{0, 1}));
}

TEST(ResourceInfoTest, ReadArtifactGlobalMissingIsNullopt) {
  LLVMContext Ctx;
  Module M("M", Ctx);
  EXPECT_FALSE(readArtifactGlobal(M, "main").has_value());
}

TEST(ResourceInfoTest, FromResourceInfoCarriesFieldsOver) {
  ResourceInfo RI;
  RI.EntryName = "main";
  RI.RootConstantSize = 32;
  RI.RootConstantSpace = 2;
  RI.RootConstantRegister = 5;
  RI.RootConstantMinOffset = 8;
  RI.UsesSamplerHeap = true;
  RI.StaticHeapIndices = {4};

  StageArtifactInfo Artifact = StageArtifactInfo::fromResourceInfo(RI);
  EXPECT_EQ(Artifact.RootConstantSize, 32u);
  EXPECT_EQ(Artifact.RootConstantSpace, 2u);
  EXPECT_EQ(Artifact.RootConstantRegister, 5u);
  EXPECT_EQ(Artifact.RootConstantMinOffset, 8u);
  EXPECT_EQ(Artifact.Flags,
            static_cast<uint32_t>(FEME_CPU_ARTIFACT_USES_SAMPLER_HEAP));
  EXPECT_EQ(Artifact.StaticHeapIndices, (std::vector<uint32_t>{4}));
  // Execution-shape fields aren't sourced from ResourceInfo yet.
  EXPECT_EQ(Artifact.WaveSize, 0u);
}

TEST(ResourceInfoTest, FromModuleMergesBoundResourceMetadata) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    !feme.cpu.resources = !{!0}
    !feme.cpu.bound_resources = !{!1}
    !0 = !{!"main", i32 0, i1 false, i32 0, i32 0, i32 0, i32 3, i32 5}
    !1 = !{!"main", i32 8, i32 0, i32 0, i32 0, i32 0, i32 8, i32 0, i32 0}
  )");
  ASSERT_TRUE(M);

  std::optional<ResourceInfo> Info = ResourceInfo::fromModule(*M, "main");
  ASSERT_TRUE(Info);
  EXPECT_EQ(Info->ReservedResourceHeapSize, 8u);
  ASSERT_EQ(Info->BoundRanges.size(), 1u);
  EXPECT_EQ(Info->BoundRanges[0].Space, 0u);
  EXPECT_EQ(Info->BoundRanges[0].BaseRegister, 0u);
  EXPECT_EQ(Info->BoundRanges[0].RangeSize, 8u);
  EXPECT_EQ(Info->BoundRanges[0].HeapBase, 0u);
}

TEST(ResourceInfoTest, ReadsVersionedNamespacesAndLegacyEntriesTogether) {
  LLVMContext Ctx;
  auto M = parseIR(Ctx, R"(
    !feme.cpu.resources = !{!0, !1}
    !feme.cpu.bound_resources = !{!2}
    !feme.cpu.bound_resources.v2 = !{!3}
    !0 = !{!"legacy", i32 0, i1 false, i32 0, i32 0, i32 0}
    !1 = !{!"main", i32 0, i1 false, i32 0, i32 0, i32 0}
    !2 = !{!"legacy", i32 1, i32 0, i32 0,
           i32 7, i32 3, i32 1, i32 0, i32 0}
    !3 = !{!"main", i32 3, i32 0, i32 0,
           i32 7, i32 3, i32 1, i32 0, i32 0, i32 1,
           i32 7, i32 3, i32 1, i32 1, i32 0, i32 2,
           i32 7, i32 3, i32 1, i32 2, i32 0, i32 3}
  )");
  ASSERT_TRUE(M);
  auto Legacy = ResourceInfo::fromModule(*M, "legacy");
  auto Info = ResourceInfo::fromModule(*M, "main");
  ASSERT_TRUE(Legacy);
  ASSERT_TRUE(Info);
  ASSERT_EQ(Legacy->BoundRanges.size(), 1u);
  EXPECT_EQ(Legacy->BoundRanges[0].Namespace,
            BoundResourceNamespace::Unspecified);
  ASSERT_EQ(Info->BoundRanges.size(), 3u);
  EXPECT_EQ(Info->BoundRanges[0].Namespace, BoundResourceNamespace::SRV);
  EXPECT_EQ(Info->BoundRanges[1].Namespace, BoundResourceNamespace::UAV);
  EXPECT_EQ(Info->BoundRanges[2].Namespace, BoundResourceNamespace::CBV);
  auto Artifact = StageArtifactInfo::fromResourceInfo(*Info);
  auto Parsed = parseArtifact(serializeArtifact(Artifact));
  ASSERT_THAT_EXPECTED(Parsed, Succeeded());
  ASSERT_EQ(Parsed->BoundRanges.size(), 3u);
  EXPECT_EQ(Parsed->BoundRanges[0].Namespace, BoundResourceNamespace::SRV);
  EXPECT_EQ(Parsed->BoundRanges[1].Namespace, BoundResourceNamespace::UAV);
  EXPECT_EQ(Parsed->BoundRanges[2].Namespace, BoundResourceNamespace::CBV);
}

TEST(ResourceInfoTest, RejectsInvalidNamespacesAndPreviousArtifactVersion) {
  StageArtifactInfo Info;
  Info.BoundRanges = {{0, 0, 1, 0, BoundResourceClass::Buffer,
                       static_cast<BoundResourceNamespace>(4)}};
  EXPECT_THAT_EXPECTED(parseArtifact(serializeArtifact(Info)), Failed());
  Info.BoundRanges[0].Namespace = BoundResourceNamespace::CBV;
  Info.BoundRanges[0].Class = BoundResourceClass::Image;
  EXPECT_THAT_EXPECTED(parseArtifact(serializeArtifact(Info)), Failed());
  Info.BoundRanges[0].Namespace = BoundResourceNamespace::SRV;
  Info.BoundRanges[0].Class = BoundResourceClass::Sampler;
  EXPECT_THAT_EXPECTED(parseArtifact(serializeArtifact(Info)), Failed());
  auto Bytes = serializeArtifact(StageArtifactInfo{});
  for (uint8_t Version : {8, 9, 10, 11}) {
    Bytes[0] = Version;
    EXPECT_THAT_EXPECTED(parseArtifact(Bytes), Failed());
  }
}

TEST(ResourceInfoTest, QualifiedImageRangesRoundTripThroughArtifact) {
  StageArtifactInfo Info;
  Info.ReservedImageHeapSize = 5;
  Info.BoundRanges = {
      {7, 3, 2, 0, BoundResourceClass::Image, BoundResourceNamespace::SRV},
      {7, 3, 3, 2, BoundResourceClass::Image, BoundResourceNamespace::UAV}};
  auto Parsed = parseArtifact(serializeArtifact(Info));
  ASSERT_THAT_EXPECTED(Parsed, Succeeded());
  ASSERT_EQ(Parsed->BoundRanges.size(), 2u);
  EXPECT_EQ(Parsed->ReservedImageHeapSize, 5u);
  EXPECT_EQ(Parsed->BoundRanges[0].Namespace, BoundResourceNamespace::SRV);
  EXPECT_EQ(Parsed->BoundRanges[1].Namespace, BoundResourceNamespace::UAV);
  EXPECT_EQ(Parsed->BoundRanges[1].HeapBase, 2u);
}

TEST(ResourceInfoTest, UnreadExplicitContractOverridesUseBasedReflection) {
  LLVMContext C;
  for (bool HasUsage : {false, true}) {
    auto M = parseIR(C, R"(
      define void @main() !feme.cpu.rootconstantbinding !0 { ret void }
      !0 = !{i32 7, i32 3, i32 32}
      !feme.cpu.resources = !{!1}
      !1 = !{!"main", i32 0, i1 true, i32 0, i32 0, i32 8, i32 5}
    )");
    ASSERT_TRUE(M);
    if (!HasUsage)
      M->eraseNamedMetadata(M->getNamedMetadata("feme.cpu.resources"));
    auto Info = ResourceInfo::fromModule(*M, "main");
    ASSERT_TRUE(Info);
    EXPECT_EQ(Info->EntryName, "main");
    EXPECT_EQ(Info->RootConstantSize, 32u);
    EXPECT_EQ(Info->RootConstantSpace, 7u);
    EXPECT_EQ(Info->RootConstantRegister, 3u);
    EXPECT_EQ(Info->RootConstantMinOffset, 0u);
    EXPECT_EQ(Info->UsesSamplerHeap, HasUsage);
    EXPECT_EQ(Info->StaticHeapIndices,
              HasUsage ? std::vector<uint32_t>{5} : std::vector<uint32_t>{});
  }
}

TEST(ResourceInfoTest, FromModuleWithoutBoundResourcesLeavesThemEmpty) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    !feme.cpu.resources = !{!0}
    !0 = !{!"main", i32 0, i1 false, i32 0, i32 0, i32 0}
  )");
  ASSERT_TRUE(M);

  std::optional<ResourceInfo> Info = ResourceInfo::fromModule(*M, "main");
  ASSERT_TRUE(Info);
  EXPECT_EQ(Info->ReservedResourceHeapSize, 0u);
  EXPECT_TRUE(Info->BoundRanges.empty());
}

TEST(ResourceInfoTest, ArtifactAbiVersionIsTwentyOne) {
  EXPECT_EQ(ArtifactAbiVersion, 21u);
}

TEST(ResourceInfoTest, FromModuleReadsImageAndSamplerHeapPrefixes) {
  // Roadmap R30's SPIR-V completion: a bound sampled image and sampler are
  // assigned slots in the image and sampler heaps, which have their own
  // reserved prefixes and their own slot numbering -- so heap base 0 shows
  // up once per class without ambiguity.
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    !feme.cpu.resources = !{!0}
    !feme.cpu.bound_resources = !{!1}
    !0 = !{!"main", i32 0, i1 true, i32 0, i32 0, i32 0}
    !1 = !{!"main", i32 0, i32 1, i32 1,
           i32 0, i32 0, i32 1, i32 0, i32 1,
           i32 0, i32 1, i32 1, i32 0, i32 2}
  )");
  ASSERT_TRUE(M);

  std::optional<ResourceInfo> Info = ResourceInfo::fromModule(*M, "main");
  ASSERT_TRUE(Info);
  EXPECT_TRUE(Info->UsesSamplerHeap);
  EXPECT_EQ(Info->ReservedResourceHeapSize, 0u);
  EXPECT_EQ(Info->ReservedImageHeapSize, 1u);
  EXPECT_EQ(Info->ReservedSamplerHeapSize, 1u);
  ASSERT_EQ(Info->BoundRanges.size(), 2u);
  EXPECT_EQ(Info->BoundRanges[0].Class, BoundResourceClass::Image);
  EXPECT_EQ(Info->BoundRanges[0].HeapBase, 0u);
  EXPECT_EQ(Info->BoundRanges[1].Class, BoundResourceClass::Sampler);
  EXPECT_EQ(Info->BoundRanges[1].BaseRegister, 1u);
  EXPECT_EQ(Info->BoundRanges[1].HeapBase, 0u);
}

TEST(ResourceInfoTest, SerializeParseRoundTripsResourceClasses) {
  StageArtifactInfo Info;
  Info.ReservedResourceHeapSize = 2;
  Info.ReservedImageHeapSize = 3;
  Info.ReservedSamplerHeapSize = 1;
  Info.BoundRanges = {
      BoundResourceRange{0, 0, 2, 0, BoundResourceClass::Buffer},
      BoundResourceRange{0, 1, 3, 0, BoundResourceClass::Image},
      BoundResourceRange{0, 2, 1, 0, BoundResourceClass::Sampler},
  };

  Expected<StageArtifactInfo> Parsed = parseArtifact(serializeArtifact(Info));
  ASSERT_THAT_EXPECTED(Parsed, Succeeded());
  EXPECT_EQ(Parsed->ReservedImageHeapSize, 3u);
  EXPECT_EQ(Parsed->ReservedSamplerHeapSize, 1u);
  ASSERT_EQ(Parsed->BoundRanges.size(), 3u);
  EXPECT_EQ(Parsed->BoundRanges[0].Class, BoundResourceClass::Buffer);
  EXPECT_EQ(Parsed->BoundRanges[1].Class, BoundResourceClass::Image);
  EXPECT_EQ(Parsed->BoundRanges[2].Class, BoundResourceClass::Sampler);
}

TEST(ResourceInfoTest, ParseRejectsUnknownResourceClass) {
  StageArtifactInfo Info;
  Info.BoundRanges = {BoundResourceRange{0, 0, 1, 0}};
  std::vector<uint8_t> Bytes = serializeArtifact(Info);
  // The class is the fifth field of the sole bound range, which is
  // itself followed only by the four-byte signature length.
  Bytes[Bytes.size() - sizeof(uint32_t) * 3] = 7;
  EXPECT_THAT_EXPECTED(parseArtifact(Bytes), Failed());
}

TEST(ResourceInfoTest, SerializeParseRoundTripsBoundRanges) {
  StageArtifactInfo Info;
  Info.ReservedResourceHeapSize = 12;
  Info.BoundRanges = {
      BoundResourceRange{0, 0, 4, 0},
      BoundResourceRange{0, 4, 8, 4},
  };

  std::vector<uint8_t> Bytes = serializeArtifact(Info);
  Expected<StageArtifactInfo> Parsed = parseArtifact(Bytes);
  ASSERT_THAT_EXPECTED(Parsed, Succeeded());
  EXPECT_EQ(Parsed->ReservedResourceHeapSize, 12u);
  ASSERT_EQ(Parsed->BoundRanges.size(), 2u);
  EXPECT_EQ(Parsed->BoundRanges[0].RangeSize, 4u);
  EXPECT_EQ(Parsed->BoundRanges[1].BaseRegister, 4u);
  EXPECT_EQ(Parsed->BoundRanges[1].HeapBase, 4u);
}

TEST(ResourceInfoTest, ParseRejectsInconsistentBoundRangeCount) {
  StageArtifactInfo Info;
  Info.BoundRanges = {BoundResourceRange{0, 0, 4, 0}};
  std::vector<uint8_t> Bytes = serializeArtifact(Info);
  Bytes.pop_back(); // Truncate one bound-range field short.
  Expected<StageArtifactInfo> Parsed = parseArtifact(Bytes);
  EXPECT_THAT_EXPECTED(std::move(Parsed), Failed());
}

TEST(ResourceInfoTest, FromResourceInfoCarriesBoundRangesOver) {
  ResourceInfo RI;
  RI.EntryName = "main";
  RI.ReservedResourceHeapSize = 4;
  RI.BoundRanges = {BoundResourceRange{0, 0, 4, 0}};

  StageArtifactInfo Artifact = StageArtifactInfo::fromResourceInfo(RI);
  EXPECT_EQ(Artifact.ReservedResourceHeapSize, 4u);
  ASSERT_EQ(Artifact.BoundRanges.size(), 1u);
  EXPECT_EQ(Artifact.BoundRanges[0].RangeSize, 4u);
}

TEST(ResourceInfoTest, DefaultStageArtifactInfoIsTaggedCompute) {
  StageArtifactInfo Info;
  EXPECT_EQ(Info.Stage, feme::ShaderStage::Compute);
}

TEST(ResourceInfoTest, SerializeParseRoundTripsStageAndSignature) {
  StageArtifactInfo Info;
  Info.Stage = feme::ShaderStage::Fragment;
  Info.Signature = {1, 2, 3, 4, 5};

  std::vector<uint8_t> Bytes = serializeArtifact(Info);
  Expected<StageArtifactInfo> Parsed = parseArtifact(Bytes);
  ASSERT_THAT_EXPECTED(Parsed, Succeeded());
  EXPECT_EQ(Parsed->Stage, feme::ShaderStage::Fragment);
  EXPECT_EQ(Parsed->Signature, (std::vector<uint8_t>{1, 2, 3, 4, 5}));
}

TEST(ResourceInfoTest, ParseRejectsUnknownStage) {
  StageArtifactInfo Info;
  std::vector<uint8_t> Bytes = serializeArtifact(Info);
  // The `Stage` field is the second little-endian uint32_t, right after the
  // version.
  Bytes[4] = 0xFF;
  Bytes[5] = 0xFF;
  Bytes[6] = 0xFF;
  Bytes[7] = 0xFF;
  Expected<StageArtifactInfo> Parsed = parseArtifact(Bytes);
  EXPECT_THAT_ERROR(
      Parsed.takeError(),
      Failed<StringError>(testing::Property(
          &StringError::getMessage, testing::HasSubstr("shader stage"))));
}

TEST(ResourceInfoTest, ParseRejectsInconsistentSignatureLength) {
  StageArtifactInfo Info;
  Info.Signature = {1, 2, 3, 4};
  std::vector<uint8_t> Bytes = serializeArtifact(Info);
  Bytes.pop_back(); // Truncate the signature one byte short.
  Expected<StageArtifactInfo> Parsed = parseArtifact(Bytes);
  EXPECT_THAT_EXPECTED(std::move(Parsed), Failed());
}

TEST(ResourceInfoTest, ComputeSideEffectFlagsFindsDiscardDemoteHelper) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @discards(i1 %c) {
      call void @feme.stage.discard(i1 %c)
      ret void
    }
    define void @demotes(i1 %c) {
      call void @feme.stage.demote(i1 %c)
      ret void
    }
    define void @checksHelper() {
      %h = call i1 @feme.stage.is_helper()
      ret void
    }
    define void @plain() {
      ret void
    }
    declare void @feme.stage.discard(i1)
    declare void @feme.stage.demote(i1)
    declare i1 @feme.stage.is_helper()
  )");
  ASSERT_TRUE(M);

  EXPECT_EQ(computeSideEffectFlags(*M->getFunction("discards")),
            static_cast<uint32_t>(FEME_CPU_ARTIFACT_USES_DISCARD));
  EXPECT_EQ(computeSideEffectFlags(*M->getFunction("demotes")),
            static_cast<uint32_t>(FEME_CPU_ARTIFACT_USES_DEMOTE));
  EXPECT_EQ(computeSideEffectFlags(*M->getFunction("checksHelper")),
            static_cast<uint32_t>(FEME_CPU_ARTIFACT_USES_HELPER));
  EXPECT_EQ(computeSideEffectFlags(*M->getFunction("plain")), 0u);
}

TEST(ResourceInfoTest, ComputeSideEffectFlagsReadsEarlyFragmentTestsAttribute) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @declaresEarly() #0 {
      ret void
    }
    define void @plain() {
      ret void
    }
    attributes #0 = { "feme.fragment.early_fragment_tests" }
  )");
  ASSERT_TRUE(M);

  EXPECT_EQ(computeSideEffectFlags(*M->getFunction("declaresEarly")),
            static_cast<uint32_t>(FEME_CPU_ARTIFACT_USES_EARLY_FRAGMENT_TESTS));
  EXPECT_EQ(computeSideEffectFlags(*M->getFunction("plain")), 0u);
}

TEST(ResourceInfoTest, ComputeSideEffectFlagsIgnoresLocalAllocaStores) {
  LLVMContext Ctx;
  // A store through a pointer derived from a local `alloca` -- directly,
  // and through a `getelementptr`/`bitcast` chain on top of one -- is an
  // ordinary local-variable write (a scratch/spill slot), not an
  // observable resource write, so none of these should set the new flag.
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @directAlloca(i32 %v) {
      %p = alloca i32
      store i32 %v, ptr %p
      ret void
    }
    define void @gepOfAlloca(i32 %v) {
      %p = alloca [4 x i32]
      %gep = getelementptr [4 x i32], ptr %p, i32 0, i32 2
      store i32 %v, ptr %gep
      ret void
    }
    define void @bitcastOfAlloca(i64 %v) {
      %p = alloca i32
      store i64 %v, ptr %p
      ret void
    }
  )");
  ASSERT_TRUE(M);

  EXPECT_EQ(computeSideEffectFlags(*M->getFunction("directAlloca")), 0u);
  EXPECT_EQ(computeSideEffectFlags(*M->getFunction("gepOfAlloca")), 0u);
  EXPECT_EQ(computeSideEffectFlags(*M->getFunction("bitcastOfAlloca")), 0u);
}

TEST(ResourceInfoTest, ComputeSideEffectFlagsFindsResourceStoresAndAtomics) {
  LLVMContext Ctx;
  // A store or atomic through a pointer that does *not* trace back to a
  // local `alloca` -- a function argument (standing in for a bound
  // resource/descriptor pointer, as a real SSBO/image store's pointer
  // would be at the point this scan runs, see `computeSideEffectFlags`'s
  // own comment) or a global -- is an observable memory side effect, and
  // must set `FEME_CPU_ARTIFACT_USES_MEMORY_SIDE_EFFECTS`.
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    @g = global i32 0

    define void @storesThroughArgument(ptr %res, i32 %v) {
      store i32 %v, ptr %res
      ret void
    }
    define void @storesThroughGepOfArgument(ptr %res, i32 %v) {
      %gep = getelementptr i32, ptr %res, i32 1
      store i32 %v, ptr %gep
      ret void
    }
    define void @storesThroughGlobal(i32 %v) {
      store i32 %v, ptr @g
      ret void
    }
    define i32 @atomicRmwThroughArgument(ptr %res, i32 %v) {
      %old = atomicrmw add ptr %res, i32 %v seq_cst
      ret i32 %old
    }
    define { i32, i1 } @atomicCmpXchgThroughArgument(ptr %res, i32 %cmp, i32 %new) {
      %r = cmpxchg ptr %res, i32 %cmp, i32 %new seq_cst seq_cst
      ret { i32, i1 } %r
    }
  )");
  ASSERT_TRUE(M);

  for (StringRef Name : {"storesThroughArgument", "storesThroughGepOfArgument",
                         "storesThroughGlobal", "atomicRmwThroughArgument",
                         "atomicCmpXchgThroughArgument"})
    EXPECT_EQ(computeSideEffectFlags(*M->getFunction(Name)),
              static_cast<uint32_t>(FEME_CPU_ARTIFACT_USES_MEMORY_SIDE_EFFECTS))
        << Name;
}

TEST(ResourceInfoTest, ComputeSideEffectFlagsFindsRaisedDXILResourceWrites) {
  LLVMContext Ctx;
  std::unique_ptr<Module> M = parseIR(Ctx, R"(
    define void @storesRaw(target("dx.RawBuffer", i32, 1, 0) %h, i32 %v) {
      call void @llvm.dx.resource.store.rawbuffer.tdx.RawBuffer_i32_1_0t.i32(
          target("dx.RawBuffer", i32, 1, 0) %h, i32 0, i32 0, i32 %v)
      ret void
    }
    declare void @llvm.dx.resource.store.rawbuffer.tdx.RawBuffer_i32_1_0t.i32(
        target("dx.RawBuffer", i32, 1, 0), i32, i32, i32)
  )");
  ASSERT_TRUE(M);
  EXPECT_EQ(computeSideEffectFlags(*M->getFunction("storesRaw")),
            static_cast<uint32_t>(FEME_CPU_ARTIFACT_USES_MEMORY_SIDE_EFFECTS));
}

} // namespace
