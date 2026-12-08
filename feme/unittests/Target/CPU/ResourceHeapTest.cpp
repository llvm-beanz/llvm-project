//===- ResourceHeapTest.cpp - Tests for materializeResourceHeap ----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Target/CPU/ResourceHeap.h"

#include "llvm/Testing/Support/Error.h"
#include "gtest/gtest.h"

using namespace feme::cpu;
using namespace llvm;

namespace {

FemeDescriptor makeDescriptor(void *Data) {
  FemeDescriptor Desc{};
  Desc.Data = Data;
  Desc.SizeInBytes = 4;
  Desc.Kind = static_cast<uint32_t>(ResourceKind::Raw);
  Desc.Flags = FEME_DESCRIPTOR_UAV;
  return Desc;
}

FemeImageDescriptor makeImageDescriptor(void *Data) {
  FemeImageDescriptor Desc{};
  Desc.Data = Data;
  Desc.SizeInBytes = 64;
  Desc.Dimension = static_cast<uint32_t>(ImageDimension::Texture2D);
  Desc.Format = static_cast<uint32_t>(ResourceFormat::R8G8B8A8_UNORM);
  Desc.Width = 4;
  Desc.Height = 4;
  Desc.Depth = 1;
  Desc.MipLevels = 1;
  Desc.ArrayLayers = 1;
  Desc.PlaneCount = 1;
  Desc.SampleCount = 1;
  Desc.Flags = FEME_IMAGE_SAMPLED;
  return Desc;
}

FemeSamplerDescriptor makeSamplerDescriptor() {
  FemeSamplerDescriptor Desc{};
  Desc.MinFilter = static_cast<uint32_t>(SamplerFilter::Linear);
  Desc.MagFilter = static_cast<uint32_t>(SamplerFilter::Linear);
  Desc.MipFilter = static_cast<uint32_t>(SamplerFilter::Linear);
  Desc.AddressU = static_cast<uint32_t>(SamplerAddressMode::Repeat);
  Desc.AddressV = static_cast<uint32_t>(SamplerAddressMode::Repeat);
  Desc.AddressW = static_cast<uint32_t>(SamplerAddressMode::Repeat);
  Desc.MaxLod = 1000.0f;
  return Desc;
}

TEST(ResourceHeapTest, NoReservedPrefixIsExactlyTheDynamicHeap) {
  ResourceInfo Info;
  int Dummy = 0;
  std::vector<FemeDescriptor> Dynamic = {makeDescriptor(&Dummy)};

  std::vector<FemeDescriptor> Heap =
      materializeResourceHeap(Info, /*Bindings=*/{}, Dynamic);
  ASSERT_EQ(Heap.size(), 1u);
  EXPECT_EQ(Heap[0].Data, &Dummy);
}

TEST(ResourceHeapTest, UnboundedExtentsAreOwnedAndKeepDynamicIndicesStable) {
  ResourceInfo Info;
  Info.ReservedResourceHeapSize = 2;
  Info.ReservedImageHeapSize = 2;
  Info.ReservedSamplerHeapSize = 2;
  Info.BoundRanges = {
      {3, 7, UINT32_MAX, 0, BoundResourceClass::Buffer,
       BoundResourceNamespace::SRV},
      {1, 0, 2, 0, BoundResourceClass::Buffer, BoundResourceNamespace::CBV},
      {4, 9, UINT32_MAX, 0, BoundResourceClass::Image,
       BoundResourceNamespace::SRV},
      {3, 7, UINT32_MAX, 0, BoundResourceClass::Buffer,
       BoundResourceNamespace::UAV},
      {5, 2, UINT32_MAX, 0, BoundResourceClass::Sampler},
      {1, 1, 2, 0, BoundResourceClass::Image, BoundResourceNamespace::SRV},
      {8, 0, UINT32_MAX, 0, BoundResourceClass::Buffer,
       BoundResourceNamespace::SRV},
      {1, 2, 2, 0, BoundResourceClass::Sampler}};
  int A = 1, B = 2, C = 3, D = 4, E = 5, F = 6, G = 7, H = 8;
  std::vector<FemeDescriptor> Read = {makeDescriptor(&A), makeDescriptor(&B)};
  std::vector<FemeDescriptor> Write = {makeDescriptor(&C)};
  std::vector<FemeDescriptor> Constant = {makeDescriptor(&D)};
  std::vector<FemeDescriptor> Dynamic = {makeDescriptor(&E)};
  std::vector<FemeImageDescriptor> Images = {makeImageDescriptor(&F),
                                             makeImageDescriptor(&G)};
  std::vector<FemeImageDescriptor> FixedImages = {makeImageDescriptor(&H)};
  std::vector<FemeImageDescriptor> DynamicImages = {makeImageDescriptor(&E)};
  auto Sampler = makeSamplerDescriptor();
  Sampler.MaxLod = 20;
  std::vector<FemeSamplerDescriptor> Samplers = {Sampler, Sampler};
  Samplers[1].MaxLod = 21;
  Sampler.MaxLod = 10;
  std::vector<FemeSamplerDescriptor> FixedSamplers = {Sampler};
  Sampler.MaxLod = 55;
  std::vector<FemeSamplerDescriptor> DynamicSamplers = {Sampler};
  std::vector<BoundResourceBinding> Buffers = {
      {3, 7, Write, BoundResourceNamespace::UAV},
      {1, 0, Constant, BoundResourceNamespace::CBV},
      {3, 7, Read, BoundResourceNamespace::SRV}};
  std::vector<BoundImageBinding> ImageBindings = {
      {4, 9, Images, BoundResourceNamespace::SRV},
      {1, 1, FixedImages, BoundResourceNamespace::SRV}};
  std::vector<BoundSamplerBinding> SamplerBindings = {{5, 2, Samplers},
                                                      {1, 2, FixedSamplers}};
  DispatchResources Resources;
  Resources.BoundResources = Buffers;
  Resources.ResourceHeap = Dynamic;
  Resources.BoundImages = ImageBindings;
  Resources.ImageHeap = DynamicImages;
  Resources.BoundSamplers = SamplerBindings;
  Resources.SamplerHeap = DynamicSamplers;
  auto Prepared = PreparedDispatch::createChecked(Info, Resources, {1, 1, 1});
  ASSERT_THAT_EXPECTED(Prepared, Succeeded());
  auto Args = Prepared->argsFor({0, 0, 0}, {});
  ASSERT_EQ(Args.Resources.ResourceHeapCount, 6u);
  EXPECT_EQ(Args.Resources.ResourceHeap[0].Data, &D);
  EXPECT_EQ(Args.Resources.ResourceHeap[1].Data, nullptr);
  EXPECT_EQ(Args.Resources.ResourceHeap[2].Data, &E);
  EXPECT_EQ(Args.Resources.ResourceHeap[3].Data, &A);
  EXPECT_EQ(Args.Resources.ResourceHeap[4].Data, &B);
  EXPECT_EQ(Args.Resources.ResourceHeap[5].Data, &C);
  ASSERT_EQ(Args.Resources.ImageHeapCount, 5u);
  EXPECT_EQ(Args.Resources.ImageHeap[0].Data, &H);
  EXPECT_EQ(Args.Resources.ImageHeap[1].Data, nullptr);
  EXPECT_EQ(Args.Resources.ImageHeap[2].Data, &E);
  EXPECT_EQ(Args.Resources.ImageHeap[3].Data, &F);
  EXPECT_EQ(Args.Resources.ImageHeap[4].Data, &G);
  ASSERT_EQ(Args.Resources.SamplerHeapCount, 5u);
  EXPECT_EQ(Args.Resources.SamplerHeap[0].MaxLod, 10);
  EXPECT_EQ(Args.Resources.SamplerHeap[1].MaxLod, 0);
  EXPECT_EQ(Args.Resources.SamplerHeap[2].MaxLod, 55);
  EXPECT_EQ(Args.Resources.SamplerHeap[3].MaxLod, 20);
  EXPECT_EQ(Args.Resources.SamplerHeap[4].MaxLod, 21);
  auto Ranges = Prepared->getBoundResourceRanges();
  ASSERT_EQ(Ranges.size(), 8u);
  EXPECT_EQ(Args.BoundRanges, Ranges.data());
  EXPECT_EQ(Args.BoundRangeCount, Ranges.size());
  const uint32_t Bases[] = {3, 0, 3, 5, 3, 0, 6, 0};
  const uint32_t Counts[] = {2, 2, 2, 1, 2, 2, 0, 2};
  for (size_t I = 0; I != Ranges.size(); ++I) {
    EXPECT_EQ(Ranges[I].HeapBase, Bases[I]);
    EXPECT_EQ(Ranges[I].DescriptorCount, Counts[I]);
  }

  auto OwnedCopy = *Prepared;
  auto CopyArgs = OwnedCopy.argsFor({0, 0, 0}, {});
  EXPECT_NE(CopyArgs.Resources.ResourceHeap, Args.Resources.ResourceHeap);
  EXPECT_NE(CopyArgs.Resources.ImageHeap, Args.Resources.ImageHeap);
  EXPECT_NE(CopyArgs.Resources.SamplerHeap, Args.Resources.SamplerHeap);
  EXPECT_NE(CopyArgs.BoundRanges, Args.BoundRanges);
  std::array<FemeDescriptor, 7> BorrowedBuffers{};
  std::array<FemeImageDescriptor, 6> BorrowedImages{};
  std::array<FemeSamplerDescriptor, 6> BorrowedSamplers{};
  std::array<PreparedBoundResourceRange, 9> BorrowedRanges{};
  BorrowedBuffers.back().Data = &A;
  BorrowedImages.back().Data = &B;
  BorrowedSamplers.back().MaxLod = 777;
  BorrowedRanges.back() = {777, 888};
  DispatchStorage Storage{BorrowedBuffers, BorrowedImages, BorrowedSamplers,
                          BorrowedRanges};
  auto Borrowed = PreparedDispatch::createBorrowedChecked(Info, Resources,
                                                          {1, 1, 1}, Storage);
  ASSERT_THAT_EXPECTED(Borrowed, Succeeded());
  auto BorrowedCopy = *Borrowed;
  auto BorrowedArgs = Borrowed->argsFor({0, 0, 0}, {});
  EXPECT_EQ(BorrowedArgs.Resources.ResourceHeap, BorrowedBuffers.data());
  EXPECT_EQ(BorrowedArgs.Resources.ImageHeap, BorrowedImages.data());
  EXPECT_EQ(BorrowedArgs.Resources.SamplerHeap, BorrowedSamplers.data());
  EXPECT_EQ(BorrowedArgs.BoundRanges, BorrowedRanges.data());
  ASSERT_EQ(BorrowedArgs.Resources.ResourceHeapCount, 6u);
  ASSERT_EQ(BorrowedArgs.Resources.ImageHeapCount, 5u);
  ASSERT_EQ(BorrowedArgs.Resources.SamplerHeapCount, 5u);
  ASSERT_EQ(BorrowedArgs.BoundRangeCount, 8u);
  for (size_t I = 0; I != 6; ++I)
    EXPECT_EQ(BorrowedBuffers[I].Data, Args.Resources.ResourceHeap[I].Data);
  for (size_t I = 0; I != 5; ++I) {
    EXPECT_EQ(BorrowedImages[I].Data, Args.Resources.ImageHeap[I].Data);
    EXPECT_EQ(BorrowedSamplers[I].MaxLod, Args.Resources.SamplerHeap[I].MaxLod);
  }
  for (size_t I = 0; I != Ranges.size(); ++I) {
    EXPECT_EQ(BorrowedRanges[I].HeapBase, Bases[I]);
    EXPECT_EQ(BorrowedRanges[I].DescriptorCount, Counts[I]);
  }

  Read[0].Data = &H;
  Buffers[2].Descriptors = ArrayRef(Read).take_front(1);
  Buffers[0].Descriptors = Read;
  auto Resized = PreparedDispatch::createChecked(Info, Resources, {1, 1, 1});
  ASSERT_THAT_EXPECTED(Resized, Succeeded());
  EXPECT_EQ(Resized->getBoundResourceRanges()[0].DescriptorCount, 1u);
  EXPECT_EQ(Resized->getBoundResourceRanges()[3].HeapBase, 4u);
  EXPECT_EQ(Resized->getBoundResourceRanges()[3].DescriptorCount, 2u);
  EXPECT_EQ(Prepared->getBoundResourceRanges()[3].HeapBase, 5u);
  EXPECT_EQ(Args.Resources.ResourceHeap[3].Data, &A);
  EXPECT_EQ(materializeResourceHeap(Info, Buffers, Dynamic).size(), 6u);
  EXPECT_EQ(materializeImageHeap(Info, ImageBindings, DynamicImages).size(),
            5u);
  EXPECT_EQ(
      materializeSamplerHeap(Info, SamplerBindings, DynamicSamplers).size(),
      5u);
  auto Refreshed = PreparedDispatch::createBorrowedChecked(Info, Resources,
                                                           {1, 1, 1}, Storage);
  ASSERT_THAT_EXPECTED(Refreshed, Succeeded());
  EXPECT_EQ(BorrowedCopy.getBoundResourceRanges()[3].HeapBase, 4u);
  EXPECT_EQ(BorrowedBuffers[3].Data, &H);
  EXPECT_EQ(CopyArgs.Resources.ResourceHeap[3].Data, &A);
  EXPECT_EQ(OwnedCopy.getBoundResourceRanges()[3].HeapBase, 5u);
  Resources.BoundResources = {};
  Resources.BoundImages = {};
  Resources.BoundSamplers = {};
  auto Cleared = PreparedDispatch::createBorrowedChecked(Info, Resources,
                                                         {2, 1, 1}, Storage);
  ASSERT_THAT_EXPECTED(Cleared, Succeeded());
  auto ClearedArgs = Cleared->argsFor({1, 0, 0}, {});
  EXPECT_EQ(ClearedArgs.Resources.ResourceHeapCount, 3u);
  EXPECT_EQ(ClearedArgs.Resources.ImageHeapCount, 3u);
  EXPECT_EQ(ClearedArgs.Resources.SamplerHeapCount, 3u);
  EXPECT_EQ(ClearedArgs.GroupID[0], 1u);
  EXPECT_EQ(ClearedArgs.GroupCount[0], 2u);
  EXPECT_EQ(BorrowedBuffers[0].Data, nullptr);
  EXPECT_EQ(BorrowedImages[0].Data, nullptr);
  EXPECT_EQ(BorrowedSamplers[0].MaxLod, 0);
  EXPECT_EQ(BorrowedBuffers[2].Data, &E);
  EXPECT_EQ(BorrowedImages[2].Data, &E);
  EXPECT_EQ(BorrowedSamplers[2].MaxLod, 55);
  EXPECT_EQ(BorrowedRanges[0].DescriptorCount, 0u);
  EXPECT_EQ(BorrowedBuffers.back().Data, &A);
  EXPECT_EQ(BorrowedImages.back().Data, &B);
  EXPECT_EQ(BorrowedSamplers.back().MaxLod, 777);
  EXPECT_EQ(BorrowedRanges.back().HeapBase, 777u);
  EXPECT_EQ(BorrowedRanges.back().DescriptorCount, 888u);
}

TEST(ResourceHeapTest, BorrowedPreparationRejectsShortStorageBeforeWrites) {
  ResourceInfo Info;
  Info.ReservedResourceHeapSize = Info.ReservedImageHeapSize =
      Info.ReservedSamplerHeapSize = 1;
  Info.BoundRanges = {{0, 0, UINT32_MAX, 0, BoundResourceClass::Buffer,
                       BoundResourceNamespace::SRV}};
  int Value = 0;
  auto Descriptor = makeDescriptor(&Value);
  BoundResourceBinding Binding{0, 0, ArrayRef(&Descriptor, 1),
                               BoundResourceNamespace::SRV};
  DispatchResources Resources;
  Resources.BoundResources = ArrayRef(&Binding, 1);
  FemeDescriptor Buffers[] = {Descriptor, Descriptor};
  FemeImageDescriptor Images[] = {makeImageDescriptor(&Value)};
  FemeSamplerDescriptor Samplers[] = {makeSamplerDescriptor()};
  PreparedBoundResourceRange Ranges[] = {{777, 888}};
  DispatchStorage Storage{Buffers, Images, Samplers, Ranges};
  for (unsigned I = 0; I != 4; ++I) {
    auto Short = Storage;
    switch (I) {
    case 0:
      Short.ResourceHeap = Short.ResourceHeap.take_front(1);
      break;
    case 1:
      Short.ImageHeap = {};
      break;
    case 2:
      Short.SamplerHeap = {};
      break;
    case 3:
      Short.BoundRanges = {};
      break;
    }
    EXPECT_THAT_EXPECTED(
        PreparedDispatch::createBorrowedChecked(Info, Resources, {1, 1, 1},
                                                Short),
        FailedWithMessage(testing::HasSubstr("borrowed dispatch storage")));
    EXPECT_EQ(Buffers[0].Data, &Value);
    EXPECT_EQ(Buffers[1].Data, &Value);
    EXPECT_EQ(Images[0].Data, &Value);
    EXPECT_EQ(Samplers[0].MaxLod, 1000);
    EXPECT_EQ(Ranges[0].HeapBase, 777u);
    EXPECT_EQ(Ranges[0].DescriptorCount, 888u);
  }
}

TEST(ResourceHeapTest, CheckedPreparationRejectsOverflowBeforeReadingInputs) {
  if (sizeof(size_t) <= sizeof(uint32_t))
    GTEST_SKIP() << "requires descriptor counts wider than uint32";
  ResourceInfo Info;
  DispatchResources Resources;
  FemeDescriptor Buffer{};
  FemeImageDescriptor Image{};
  FemeSamplerDescriptor Sampler{};
  uint8_t Byte = 0;
  size_t Oversized = uint64_t(UINT32_MAX) + 1;
  Resources.ResourceHeap = ArrayRef(&Buffer, Oversized);
  EXPECT_THAT_EXPECTED(
      PreparedDispatch::createChecked(Info, Resources, {1, 1, 1}),
      FailedWithMessage(testing::HasSubstr("physical descriptor heap")));
  Resources.ResourceHeap = ArrayRef(&Buffer, SIZE_MAX);
  EXPECT_THAT_EXPECTED(
      PreparedDispatch::createChecked(Info, Resources, {1, 1, 1}),
      FailedWithMessage(testing::HasSubstr("physical descriptor heap")));
  Resources.ResourceHeap = {};
  Resources.ImageHeap = ArrayRef(&Image, Oversized);
  EXPECT_THAT_EXPECTED(
      PreparedDispatch::createChecked(Info, Resources, {1, 1, 1}),
      FailedWithMessage(testing::HasSubstr("physical descriptor heap")));
  Resources.ImageHeap = {};
  Resources.SamplerHeap = ArrayRef(&Sampler, Oversized);
  EXPECT_THAT_EXPECTED(
      PreparedDispatch::createChecked(Info, Resources, {1, 1, 1}),
      FailedWithMessage(testing::HasSubstr("physical descriptor heap")));
  Resources.SamplerHeap = {};
  Resources.RootConstants = ArrayRef(&Byte, Oversized);
  EXPECT_THAT_EXPECTED(
      PreparedDispatch::createChecked(Info, Resources, {1, 1, 1}),
      FailedWithMessage(testing::HasSubstr("root constant block")));
  Resources.RootConstants = {};
  Info.BoundRanges = {{0, 0, UINT32_MAX, 0, BoundResourceClass::Buffer,
                       BoundResourceNamespace::SRV},
                      {0, 0, UINT32_MAX, 0, BoundResourceClass::Buffer,
                       BoundResourceNamespace::UAV}};
  ArrayRef<FemeDescriptor> Half(&Buffer, uint64_t(UINT32_MAX) / 2 + 1);
  const BoundResourceBinding Bindings[] = {
      {0, 0, Half, BoundResourceNamespace::SRV},
      {0, 0, Half, BoundResourceNamespace::UAV}};
  Resources.BoundResources = Bindings;
  EXPECT_THAT_EXPECTED(
      PreparedDispatch::createChecked(Info, Resources, {1, 1, 1}),
      FailedWithMessage(testing::HasSubstr("physical descriptor heap")));
}

TEST(ResourceHeapTest, CheckedPreparationRejectsInvalidRangeAndBindingExtents) {
  ResourceInfo Info;
  Info.ReservedResourceHeapSize = 1;
  Info.BoundRanges = {{0, 0, 2, 0}};
  DispatchResources Resources;
  EXPECT_THAT_EXPECTED(
      PreparedDispatch::createChecked(Info, Resources, {1, 1, 1}),
      FailedWithMessage(testing::HasSubstr("reserved heap prefix")));
  Info.ReservedResourceHeapSize = 0;
  Info.BoundRanges = {{0, UINT32_MAX, UINT32_MAX, 0, BoundResourceClass::Buffer,
                       BoundResourceNamespace::SRV}};
  FemeDescriptor Descriptors[2]{};
  const BoundResourceBinding Binding{0, UINT32_MAX, Descriptors,
                                     BoundResourceNamespace::SRV};
  Resources.BoundResources = ArrayRef(&Binding, 1);
  EXPECT_THAT_EXPECTED(
      PreparedDispatch::createChecked(Info, Resources, {1, 1, 1}),
      FailedWithMessage(testing::HasSubstr("register namespace")));
  Info.BoundRanges = {{0, 0, UINT32_MAX, 0, BoundResourceClass::Buffer,
                       BoundResourceNamespace::SRV},
                      {0, 0, UINT32_MAX, 0, BoundResourceClass::Buffer,
                       BoundResourceNamespace::UAV}};
  const BoundResourceBinding Ambiguous{0, 0, Descriptors};
  Resources.BoundResources = ArrayRef(&Ambiguous, 1);
  EXPECT_THAT_EXPECTED(
      PreparedDispatch::createChecked(Info, Resources, {1, 1, 1}),
      FailedWithMessage(testing::HasSubstr("ambiguous buffer binding")));
  Info.BoundRanges = {{0, 0, UINT32_MAX, 0, BoundResourceClass::Sampler}};
  Resources.BoundResources = {};
  FemeSamplerDescriptor Sampler{};
  const BoundSamplerBinding Duplicates[] = {{0, 0, ArrayRef(&Sampler, 1)},
                                            {0, 0, ArrayRef(&Sampler, 1)}};
  Resources.BoundSamplers = Duplicates;
  EXPECT_THAT_EXPECTED(
      PreparedDispatch::createChecked(Info, Resources, {1, 1, 1}),
      FailedWithMessage(testing::HasSubstr("ambiguous unbounded descriptor")));
}

TEST(ResourceHeapTest, FillsMatchedRangeAndAppendsDynamicHeap) {
  ResourceInfo Info;
  Info.ReservedResourceHeapSize = 4;
  Info.BoundRanges = {BoundResourceRange{/*Space=*/0, /*BaseRegister=*/0,
                                         /*RangeSize=*/4, /*HeapBase=*/0}};

  int Bound0 = 1, Bound1 = 2, Dyn0 = 3;
  BoundResourceBinding Binding;
  Binding.Space = 0;
  Binding.BaseRegister = 0;
  std::vector<FemeDescriptor> BoundDescs = {makeDescriptor(&Bound0),
                                            makeDescriptor(&Bound1)};
  Binding.Descriptors = BoundDescs;

  std::vector<FemeDescriptor> Dynamic = {makeDescriptor(&Dyn0)};

  std::vector<FemeDescriptor> Heap =
      materializeResourceHeap(Info, {Binding}, Dynamic);
  ASSERT_EQ(Heap.size(), 5u); // 4 reserved + 1 dynamic.
  EXPECT_EQ(Heap[0].Data, &Bound0);
  EXPECT_EQ(Heap[1].Data, &Bound1);
  // Slots 2 and 3 of the range were never supplied: left as the zero
  // descriptor (see "Descriptor heaps" in feme/docs/FeMeCPUDesign.md).
  EXPECT_EQ(Heap[2].Data, nullptr);
  EXPECT_EQ(Heap[2].Kind, static_cast<uint32_t>(ResourceKind::None));
  EXPECT_EQ(Heap[3].Data, nullptr);
  EXPECT_EQ(Heap[4].Data, &Dyn0);
}

TEST(ResourceHeapTest, UnboundRangeIsEntirelyZeroDescriptors) {
  ResourceInfo Info;
  Info.ReservedResourceHeapSize = 2;
  Info.BoundRanges = {BoundResourceRange{0, 0, 2, 0}};

  std::vector<FemeDescriptor> Heap =
      materializeResourceHeap(Info, /*Bindings=*/{}, /*DynamicHeap=*/{});
  ASSERT_EQ(Heap.size(), 2u);
  EXPECT_EQ(Heap[0].Kind, static_cast<uint32_t>(ResourceKind::None));
  EXPECT_EQ(Heap[1].Kind, static_cast<uint32_t>(ResourceKind::None));
}

TEST(ResourceHeapTest, MultipleRangesFillTheirOwnHeapBase) {
  ResourceInfo Info;
  Info.ReservedResourceHeapSize = 3;
  Info.BoundRanges = {
      BoundResourceRange{0, 0, 1, 0},
      BoundResourceRange{0, 1, 2, 1},
  };

  int A = 1, B = 2;
  BoundResourceBinding BindingA, BindingB;
  BindingA.Space = 0;
  BindingA.BaseRegister = 0;
  std::vector<FemeDescriptor> ADescs = {makeDescriptor(&A)};
  BindingA.Descriptors = ADescs;

  BindingB.Space = 0;
  BindingB.BaseRegister = 1;
  std::vector<FemeDescriptor> BDescs = {makeDescriptor(&B)};
  BindingB.Descriptors = BDescs;

  std::vector<FemeDescriptor> Heap =
      materializeResourceHeap(Info, {BindingA, BindingB}, /*DynamicHeap=*/{});
  ASSERT_EQ(Heap.size(), 3u);
  EXPECT_EQ(Heap[0].Data, &A);
  EXPECT_EQ(Heap[1].Data, &B);
  EXPECT_EQ(Heap[2].Kind, static_cast<uint32_t>(ResourceKind::None));
}

TEST(ResourceHeapTest, QualifiedNamespacesFillDistinctArrayRanges) {
  ResourceInfo Info;
  Info.ReservedResourceHeapSize = 5;
  Info.BoundRanges = {
      {7, 3, 2, 0, BoundResourceClass::Buffer, BoundResourceNamespace::SRV},
      {7, 3, 2, 2, BoundResourceClass::Buffer, BoundResourceNamespace::UAV},
      {7, 3, 1, 4, BoundResourceClass::Buffer, BoundResourceNamespace::CBV}};
  int A = 1, B = 2, C = 3, D = 4;
  std::vector<FemeDescriptor> Read = {makeDescriptor(&A), makeDescriptor(&B)};
  std::vector<FemeDescriptor> Write = {makeDescriptor(&C)};
  std::vector<FemeDescriptor> Constant = {makeDescriptor(&D)};
  BoundResourceBinding SRV{7, 3, Read, BoundResourceNamespace::SRV};
  BoundResourceBinding UAV{7, 3, Write, BoundResourceNamespace::UAV};
  BoundResourceBinding CBV{7, 3, Constant, BoundResourceNamespace::CBV};
  auto Heap = materializeResourceHeap(Info, {CBV, UAV, SRV}, {});
  ASSERT_EQ(Heap.size(), 5u);
  EXPECT_EQ(Heap[0].Data, &A);
  EXPECT_EQ(Heap[1].Data, &B);
  EXPECT_EQ(Heap[2].Data, &C);
  EXPECT_EQ(Heap[3].Data, nullptr);
  EXPECT_EQ(Heap[4].Data, &D);
  EXPECT_THAT_ERROR(validateBoundResourceBindings(Info, {{7, 3, Read}}),
                    Failed());
  EXPECT_THAT_ERROR(validateBoundResourceBindings(Info, {SRV, SRV}), Failed());
  EXPECT_THAT_ERROR(validateBoundResourceBindings(
                        Info, {{7, 4, Read, BoundResourceNamespace::SRV}}),
                    Failed());
  EXPECT_THAT_ERROR(
      validateBoundResourceBindings(
          Info, {{7, 3, Read, static_cast<BoundResourceNamespace>(4)}}),
      Failed());
}

TEST(ResourceHeapTest, UnqualifiedBindingInfersOnlyAnUnambiguousNamespace) {
  ResourceInfo Info;
  Info.ReservedResourceHeapSize = 1;
  Info.BoundRanges = {
      {7, 3, 1, 0, BoundResourceClass::Buffer, BoundResourceNamespace::UAV}};
  int A = 1;
  std::vector<FemeDescriptor> Descs = {makeDescriptor(&A)};
  auto Heap = materializeResourceHeap(Info, {{7, 3, Descs}}, {});
  ASSERT_EQ(Heap.size(), 1u);
  EXPECT_EQ(Heap[0].Data, &A);
}

TEST(ResourceHeapTest, QualifiedImageNamespacesFillDistinctArrayRanges) {
  ResourceInfo Info;
  Info.ReservedImageHeapSize = 4;
  Info.BoundRanges = {
      {7, 3, 2, 0, BoundResourceClass::Image, BoundResourceNamespace::SRV},
      {7, 3, 2, 2, BoundResourceClass::Image, BoundResourceNamespace::UAV}};
  int A = 1, B = 2, C = 3;
  std::vector<FemeImageDescriptor> Read = {makeImageDescriptor(&A),
                                           makeImageDescriptor(&B)};
  std::vector<FemeImageDescriptor> Write = {makeImageDescriptor(&C)};
  BoundImageBinding SRV{7, 3, Read, BoundResourceNamespace::SRV};
  BoundImageBinding UAV{7, 3, Write, BoundResourceNamespace::UAV};
  auto Heap = materializeImageHeap(Info, {UAV, SRV}, {});
  ASSERT_EQ(Heap.size(), 4u);
  EXPECT_EQ(Heap[0].Data, &A);
  EXPECT_EQ(Heap[1].Data, &B);
  EXPECT_EQ(Heap[2].Data, &C);
  EXPECT_EQ(Heap[3].Data, nullptr);
  EXPECT_THAT_ERROR(validateBoundImageBindings(Info, {{7, 3, Read}}), Failed());
  EXPECT_THAT_ERROR(validateBoundImageBindings(Info, {SRV, SRV}), Failed());
  EXPECT_THAT_ERROR(validateBoundImageBindings(
                        Info, {{7, 4, Read, BoundResourceNamespace::SRV}}),
                    Failed());
  EXPECT_THAT_ERROR(validateBoundImageBindings(
                        Info, {{7, 3, Read, BoundResourceNamespace::CBV}}),
                    Failed());
}

TEST(ResourceHeapTest, UnqualifiedImageBindingInfersUnambiguousNamespace) {
  ResourceInfo Info;
  Info.ReservedImageHeapSize = 1;
  Info.BoundRanges = {
      {7, 3, 1, 0, BoundResourceClass::Image, BoundResourceNamespace::SRV},
      {7, 3, 1, 0, BoundResourceClass::Buffer, BoundResourceNamespace::UAV}};
  int A = 1;
  std::vector<FemeImageDescriptor> Descs = {makeImageDescriptor(&A)};
  auto Heap = materializeImageHeap(Info, {{7, 3, Descs}}, {});
  ASSERT_EQ(Heap.size(), 1u);
  EXPECT_EQ(Heap[0].Data, &A);
}

TEST(ResourceHeapTest, ImageAndSamplerRangesFillTheirOwnHeaps) {
  // The three heaps are numbered independently, so a class-`Image` range at
  // heap base 0 and a class-`Sampler` range at heap base 0 must land in
  // different arrays, and neither may disturb the buffer heap.
  ResourceInfo Info;
  Info.ReservedResourceHeapSize = 1;
  Info.ReservedImageHeapSize = 1;
  Info.ReservedSamplerHeapSize = 1;
  Info.BoundRanges = {
      BoundResourceRange{0, 0, 1, 0, BoundResourceClass::Buffer},
      BoundResourceRange{0, 1, 1, 0, BoundResourceClass::Image},
      BoundResourceRange{0, 2, 1, 0, BoundResourceClass::Sampler},
  };

  int Buf = 0, Texels = 0;
  std::vector<FemeDescriptor> BufDescs = {makeDescriptor(&Buf)};
  BoundResourceBinding BufBinding{0, 0, BufDescs};
  std::vector<FemeImageDescriptor> ImgDescs = {makeImageDescriptor(&Texels)};
  BoundImageBinding ImgBinding{0, 1, ImgDescs};
  std::vector<FemeSamplerDescriptor> SampDescs = {makeSamplerDescriptor()};
  BoundSamplerBinding SampBinding{0, 2, SampDescs};

  std::vector<FemeDescriptor> Buffers =
      materializeResourceHeap(Info, {BufBinding}, /*DynamicHeap=*/{});
  std::vector<FemeImageDescriptor> Images =
      materializeImageHeap(Info, {ImgBinding}, /*DynamicHeap=*/{});
  std::vector<FemeSamplerDescriptor> Samplers =
      materializeSamplerHeap(Info, {SampBinding}, /*DynamicHeap=*/{});

  ASSERT_EQ(Buffers.size(), 1u);
  EXPECT_EQ(Buffers[0].Data, &Buf);
  ASSERT_EQ(Images.size(), 1u);
  EXPECT_EQ(Images[0].Data, &Texels);
  ASSERT_EQ(Samplers.size(), 1u);
  EXPECT_EQ(Samplers[0].MagFilter,
            static_cast<uint32_t>(SamplerFilter::Linear));
}

TEST(ResourceHeapTest, UnboundImageRangeIsAZeroedImageDescriptor) {
  ResourceInfo Info;
  Info.ReservedImageHeapSize = 1;
  Info.BoundRanges = {
      BoundResourceRange{0, 0, 1, 0, BoundResourceClass::Image}};

  std::vector<FemeImageDescriptor> Images =
      materializeImageHeap(Info, /*Bindings=*/{}, /*DynamicHeap=*/{});
  ASSERT_EQ(Images.size(), 1u);
  EXPECT_EQ(Images[0].Data, nullptr);
  EXPECT_EQ(Images[0].SizeInBytes, 0u);
}

TEST(ResourceHeapTest, DynamicImageHeapFollowsTheReservedPrefix) {
  // A DXIL-sourced (bindless) shader reserves no image prefix at all, so
  // its caller-provided heap is the whole image heap; a mixed shader's
  // dynamic heap starts after the bound prefix.
  ResourceInfo Info;
  Info.ReservedImageHeapSize = 1;
  Info.BoundRanges = {
      BoundResourceRange{0, 0, 1, 0, BoundResourceClass::Image}};

  int Bound = 0, Dynamic = 0;
  std::vector<FemeImageDescriptor> BoundDescs = {makeImageDescriptor(&Bound)};
  BoundImageBinding Binding{0, 0, BoundDescs};
  std::vector<FemeImageDescriptor> DynamicHeap = {
      makeImageDescriptor(&Dynamic)};

  std::vector<FemeImageDescriptor> Images =
      materializeImageHeap(Info, {Binding}, DynamicHeap);
  ASSERT_EQ(Images.size(), 2u);
  EXPECT_EQ(Images[0].Data, &Bound);
  EXPECT_EQ(Images[1].Data, &Dynamic);
}

TEST(ResourceHeapTest, BufferHeapIgnoresImageAndSamplerRanges) {
  // A range of another class must not consume a buffer heap slot, even when
  // its (space, register) identity happens to match a buffer binding's.
  ResourceInfo Info;
  Info.ReservedResourceHeapSize = 1;
  Info.BoundRanges = {
      BoundResourceRange{0, 0, 1, 0, BoundResourceClass::Image},
      BoundResourceRange{0, 1, 1, 0, BoundResourceClass::Buffer},
  };

  int Buf = 0;
  std::vector<FemeDescriptor> Descs = {makeDescriptor(&Buf)};
  BoundResourceBinding Wrong{0, 0, Descs};

  std::vector<FemeDescriptor> Heap =
      materializeResourceHeap(Info, {Wrong}, /*DynamicHeap=*/{});
  ASSERT_EQ(Heap.size(), 1u);
  EXPECT_EQ(Heap[0].Kind, static_cast<uint32_t>(ResourceKind::None));
}

namespace {
// Records every `FemeDispatchArgs::GroupID` `runDispatch` calls it with,
// and (for the second test below) whether the resource heap it saw inside
// the call matches expectations -- captured eagerly inside the callback,
// since `Args->ResourceHeap` points into `runDispatch`'s own local,
// materialized heap and is not valid once the call returns.
std::vector<std::array<uint32_t, 3>> *RecordedGroupIDs = nullptr;
const void *ExpectedFirstDescriptorData = nullptr;
bool SawExpectedResourceHeap = false;

void recordingEntryFn(const FemeDispatchArgs *Args) {
  RecordedGroupIDs->push_back(
      {Args->GroupID[0], Args->GroupID[1], Args->GroupID[2]});
  SawExpectedResourceHeap =
      Args->Resources.ResourceHeapCount == 1 &&
      Args->Resources.ResourceHeap[0].Data == ExpectedFirstDescriptorData;
}
} // namespace

TEST(RunDispatchTest, CallsEntryOncePerGroupInXYZOrder) {
  std::vector<std::array<uint32_t, 3>> GroupIDs;
  RecordedGroupIDs = &GroupIDs;

  ResourceInfo Info;
  DispatchResources Resources;
  runDispatch(recordingEntryFn, Info, Resources, {2, 2, 1});

  EXPECT_EQ(GroupIDs, (std::vector<std::array<uint32_t, 3>>{
                          {0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {1, 1, 0}}));
}

TEST(RunDispatchTest, PassesTheMaterializedHeapToTheEntryPoint) {
  std::vector<std::array<uint32_t, 3>> GroupIDs;
  RecordedGroupIDs = &GroupIDs;

  int Dummy = 0;
  std::vector<FemeDescriptor> Dynamic = {makeDescriptor(&Dummy)};
  ExpectedFirstDescriptorData = &Dummy;
  SawExpectedResourceHeap = false;

  ResourceInfo Info;
  DispatchResources Resources;
  Resources.ResourceHeap = Dynamic;
  runDispatch(recordingEntryFn, Info, Resources, {1, 1, 1});

  EXPECT_TRUE(SawExpectedResourceHeap);
}

// Roadmap milestone R21's `PreparedDispatch`/`invokeGroup`: covers the two
// directly at the granularity `feme::cpu::CompiledStage::invokeGroup` (and,
// through it, a worker-pool `JITEngine::dispatch`) actually calls them at,
// rather than only indirectly through `runDispatch`'s own group loop above.
TEST(PreparedDispatchTest, ArgsForFillsInTheRequestedGroupIDAndGroupCount) {
  ResourceInfo Info;
  DispatchResources Resources;
  PreparedDispatch Prepared =
      PreparedDispatch::create(Info, Resources, {2, 3, 1});

  FemeDispatchArgs Args = Prepared.argsFor({1, 2, 0}, /*GroupShared=*/{});
  EXPECT_EQ(Args.GroupID[0], 1u);
  EXPECT_EQ(Args.GroupID[1], 2u);
  EXPECT_EQ(Args.GroupID[2], 0u);
  EXPECT_EQ(Args.GroupCount[0], 2u);
  EXPECT_EQ(Args.GroupCount[1], 3u);
  EXPECT_EQ(Args.GroupCount[2], 1u);
}

TEST(PreparedDispatchTest, ArgsForCarriesTheMaterializedHeapAndGroupShared) {
  int Dummy = 0;
  std::vector<FemeDescriptor> Dynamic = {makeDescriptor(&Dummy)};

  ResourceInfo Info;
  DispatchResources Resources;
  Resources.ResourceHeap = Dynamic;
  PreparedDispatch Prepared =
      PreparedDispatch::create(Info, Resources, {1, 1, 1});

  std::vector<uint8_t> GroupShared(4, 0);
  FemeDispatchArgs Args = Prepared.argsFor({0, 0, 0}, GroupShared);
  ASSERT_EQ(Args.Resources.ResourceHeapCount, 1u);
  EXPECT_EQ(Args.Resources.ResourceHeap[0].Data, &Dummy);
  EXPECT_EQ(Args.GroupShared, GroupShared.data());
}

// Roadmap R29: `FemeShaderResources` folded into `FemeDispatchArgs`, with its
// own image heap and a `FemeSamplerDescriptor`-typed sampler heap.
TEST(PreparedDispatchTest, ArgsForCarriesTheImageAndSamplerHeaps) {
  int ImageStorage = 0;
  std::vector<FemeImageDescriptor> Images = {
      makeImageDescriptor(&ImageStorage)};
  std::vector<FemeSamplerDescriptor> Samplers = {makeSamplerDescriptor()};

  ResourceInfo Info;
  DispatchResources Resources;
  Resources.ImageHeap = Images;
  Resources.SamplerHeap = Samplers;
  PreparedDispatch Prepared =
      PreparedDispatch::create(Info, Resources, {1, 1, 1});

  FemeDispatchArgs Args = Prepared.argsFor({0, 0, 0}, /*GroupShared=*/{});
  ASSERT_EQ(Args.Resources.ImageHeapCount, 1u);
  EXPECT_EQ(Args.Resources.ImageHeap[0].Data, &ImageStorage);
  ASSERT_EQ(Args.Resources.SamplerHeapCount, 1u);
  EXPECT_EQ(Args.Resources.SamplerHeap[0].AddressU,
            static_cast<uint32_t>(SamplerAddressMode::Repeat));
}

TEST(InvokeGroupTest, CallsEntryOnceWithTheRequestedGroupID) {
  std::vector<std::array<uint32_t, 3>> GroupIDs;
  RecordedGroupIDs = &GroupIDs;

  ResourceInfo Info;
  DispatchResources Resources;
  PreparedDispatch Prepared =
      PreparedDispatch::create(Info, Resources, {2, 1, 1});

  invokeGroup(recordingEntryFn, Prepared, {1, 0, 0}, /*GroupShared=*/{});

  EXPECT_EQ(GroupIDs, (std::vector<std::array<uint32_t, 3>>{{1, 0, 0}}));
}

TEST(PreparedVertexBatchTest, ArgsExposeCallerOwnedStageStorage) {
  ResourceInfo Info;
  FemeStageLayout Layout{};
  std::vector<float> Inputs(2, 0.0f);
  std::vector<float> Outputs(2, 0.0f);
  FemeVertexInvocation Invocations[2] = {};

  VertexResources Resources;
  Resources.InputLayout = &Layout;
  Resources.Inputs = Inputs.data();
  Resources.OutputLayout = &Layout;
  Resources.Outputs = Outputs.data();
  Resources.Invocations = Invocations;
  PreparedVertexBatch Prepared = PreparedVertexBatch::create(Info, Resources);

  FemeVertexArgs Args = Prepared.args();
  EXPECT_EQ(Args.AbiVersion, StageArgsAbiVersion);
  EXPECT_EQ(Args.InvocationCount, 2u);
  EXPECT_EQ(Args.InputLayout, &Layout);
  EXPECT_EQ(Args.Inputs, Inputs.data());
  EXPECT_EQ(Args.Outputs, Outputs.data());
  EXPECT_EQ(Args.Invocations, Invocations);
}

// Roadmap R29: the vertex batch's shared `FemeShaderResources` gains an image
// heap and a `FemeSamplerDescriptor`-typed sampler heap, same as compute.
TEST(PreparedVertexBatchTest, ArgsExposeImageAndSamplerHeaps) {
  ResourceInfo Info;
  FemeStageLayout Layout{};
  std::vector<float> Inputs(2, 0.0f);
  std::vector<float> Outputs(2, 0.0f);
  FemeVertexInvocation Invocations[2] = {};
  int ImageStorage = 0;
  std::vector<FemeImageDescriptor> Images = {
      makeImageDescriptor(&ImageStorage)};
  std::vector<FemeSamplerDescriptor> Samplers = {makeSamplerDescriptor()};

  VertexResources Resources;
  Resources.InputLayout = &Layout;
  Resources.Inputs = Inputs.data();
  Resources.OutputLayout = &Layout;
  Resources.Outputs = Outputs.data();
  Resources.Invocations = Invocations;
  Resources.ImageHeap = Images;
  Resources.SamplerHeap = Samplers;
  PreparedVertexBatch Prepared = PreparedVertexBatch::create(Info, Resources);

  FemeVertexArgs Args = Prepared.args();
  ASSERT_EQ(Args.Resources->ImageHeapCount, 1u);
  EXPECT_EQ(Args.Resources->ImageHeap[0].Data, &ImageStorage);
  ASSERT_EQ(Args.Resources->SamplerHeapCount, 1u);
  EXPECT_EQ(Args.Resources->SamplerHeap[0].MinFilter,
            static_cast<uint32_t>(SamplerFilter::Linear));
}

TEST(PreparedFragmentBatchTest, ArgsExposeCallerOwnedStageStorage) {
  ResourceInfo Info;
  FemeStageLayout Layout{};
  std::vector<float> Inputs(4, 0.0f);
  std::vector<float> Outputs(4, 0.0f);
  FemeFragmentInvocation Invocation{};
  FemeFragmentResult Result{};

  FragmentResources Resources;
  Resources.InputLayout = &Layout;
  Resources.Inputs = Inputs.data();
  Resources.OutputLayout = &Layout;
  Resources.Outputs = Outputs.data();
  Resources.Invocations = ArrayRef<FemeFragmentInvocation>(&Invocation, 1);
  Resources.Results = MutableArrayRef<FemeFragmentResult>(&Result, 1);
  PreparedFragmentBatch Prepared =
      PreparedFragmentBatch::create(Info, Resources);

  FemeFragmentArgs Args = Prepared.args();
  EXPECT_EQ(Args.AbiVersion, StageArgsAbiVersion);
  EXPECT_EQ(Args.QuadCount, 1u);
  EXPECT_EQ(Args.InputLayout, &Layout);
  EXPECT_EQ(Args.Inputs, Inputs.data());
  EXPECT_EQ(Args.Outputs, Outputs.data());
  EXPECT_EQ(Args.Invocations, &Invocation);
  EXPECT_EQ(Args.Results, &Result);
}

// (Roadmap H6p) `MeshResources::DrawID` (SPIR-V's `DrawIndex` builtin,
// `gl_DrawID`) threads through `PreparedMeshBatch::create`/`args()`
// exactly like every other plain scalar field (`GroupCount`,
// `MaxOutputVertices`, ...) -- confirms the host-side half of the
// `FemeMeshArgs::Reserved32` -> `DrawID` repurposing.
TEST(PreparedMeshBatchTest, ArgsCarriesTheRequestedDrawID) {
  ResourceInfo Info;
  MeshResources Resources;
  Resources.GroupCount = {4, 1, 1};
  Resources.DrawID = 7;
  PreparedMeshBatch Prepared = PreparedMeshBatch::create(Info, Resources);

  FemeMeshArgs Args = Prepared.args();
  EXPECT_EQ(Args.GroupCount[0], 4u);
  EXPECT_EQ(Args.DrawID, 7u);
}

// A `MeshResources` left default-initialized (mirroring a direct
// `vkCmdDrawMeshTasksEXT` draw, which never sets `MeshDrawCommand::DrawID`
// explicitly) reports `gl_DrawID == 0`, matching the spec's own "0 for a
// direct, non-multi-draw-indirect draw command" meaning.
TEST(PreparedMeshBatchTest, ArgsDefaultsDrawIDToZero) {
  ResourceInfo Info;
  MeshResources Resources;
  PreparedMeshBatch Prepared = PreparedMeshBatch::create(Info, Resources);

  FemeMeshArgs Args = Prepared.args();
  EXPECT_EQ(Args.DrawID, 0u);
}

// (Roadmap H6s) `TaskResources::MeshGroupCount` (the address a task
// entry's own compiled `EmitMeshTasksEXT` call writes its requested mesh
// dispatch's 3D group count through, see `RuntimeABI.h`'s own comment on
// `FemeTaskArgs::MeshGroupCount`) threads through `PreparedTaskBatch::args`
// unchanged -- this is the host-ABI half of the wiring
// `TaskPayloadWrapperTest.LowersEmitMeshTasks` covers at the CPU-lowering
// phase, and `Executor::executeDraws`'s own read-back relies on this
// pointer being the exact address it originally passed in.
TEST(PreparedTaskBatchTest, ArgsCarriesTheMeshGroupCountPointer) {
  ResourceInfo Info;
  uint32_t MeshGroupCount[3] = {0, 0, 0};
  TaskResources Resources;
  Resources.GroupCount = {2, 1, 1};
  Resources.MeshGroupCount = MeshGroupCount;
  PreparedTaskBatch Prepared = PreparedTaskBatch::create(Info, Resources);

  FemeTaskArgs Args = Prepared.args();
  EXPECT_EQ(Args.GroupCount[0], 2u);
  EXPECT_EQ(Args.MeshGroupCount, MeshGroupCount);
}

// (Roadmap H6t) `TaskResources::DrawID` (SPIR-V's `DrawIndex` builtin,
// `gl_DrawID`) threads through `PreparedTaskBatch::args` unchanged --
// mirrors `PreparedMeshBatchTest.ArgsCarriesTheRequestedDrawID`'s own
// coverage of the same builtin on the mesh-stage side exactly.
TEST(PreparedTaskBatchTest, ArgsCarriesTheRequestedDrawID) {
  ResourceInfo Info;
  TaskResources Resources;
  Resources.GroupCount = {4, 1, 1};
  Resources.DrawID = 7;
  PreparedTaskBatch Prepared = PreparedTaskBatch::create(Info, Resources);

  FemeTaskArgs Args = Prepared.args();
  EXPECT_EQ(Args.GroupCount[0], 4u);
  EXPECT_EQ(Args.DrawID, 7u);
}

// A `TaskResources` left default-initialized (mirroring a direct
// `vkCmdDrawMeshTasksEXT` draw with no task shader at all, which never
// sets `MeshDrawCommand::DrawID` explicitly) reports `gl_DrawID == 0`,
// matching the spec's own "0 for a direct, non-multi-draw-indirect draw
// command" meaning -- mirrors `PreparedMeshBatchTest.
// ArgsDefaultsDrawIDToZero`'s own coverage exactly.
TEST(PreparedTaskBatchTest, ArgsDefaultsDrawIDToZero) {
  ResourceInfo Info;
  TaskResources Resources;
  PreparedTaskBatch Prepared = PreparedTaskBatch::create(Info, Resources);

  FemeTaskArgs Args = Prepared.args();
  EXPECT_EQ(Args.DrawID, 0u);
}

} // namespace
