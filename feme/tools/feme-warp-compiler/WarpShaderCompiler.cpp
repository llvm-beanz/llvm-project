//===- WarpShaderCompiler.cpp - Raw DDI bytecode to shared CPU JIT
//----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "..\..\utils\windows-adapter-bootstrap\WarpBindingStorage.h"
#include "..\..\utils\windows-adapter-bootstrap\WarpShaderCompilerABI.h"
#include "WarpCompilerInternal.h"
#include "WarpStageOwnership.h"

#include "feme/Core/Context.h"
#include "feme/Core/Module.h"
#include "feme/Dialect/DXSA/IR/DXSA.h"
#include "feme/Direct3D/ComputePlan.h"
#include "feme/Graphics/ImageFixture.h"
#include "feme/Graphics/Pipeline.h"
#include "feme/Image/BCSamplingBridge.h"
#include "feme/Image/BlockGeometry.h"
#include "feme/Image/ViewMaterialization.h"
#include "feme/Import/DXIL/DXILImporter.h"
#include "feme/Target/CPU/CompiledStage.h"
#include "feme/Target/DXSA/BinaryParser.h"
#include "feme/Transforms/DXIL/MetadataRaising.h"
#include "feme/Transforms/DXIL/OpRaising.h"
#include "feme/Transforms/DXIL/RootBindingPlan.h"
#include "feme/Translate/DXSA/DXSATranslator.h"

#include "llvm/ADT/IntrusiveRefCntPtr.h"
#include "llvm/BinaryFormat/DXContainer.h"
#include "llvm/ExecutionEngine/SectionMemoryManager.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IntrinsicsDirectX.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/VCSRevision.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>
#include <optional>
#include <tuple>
#include <type_traits>
#include <utility>

#include <Windows.h>
#include <dxgiformat.h>

namespace {
constexpr std::int32_t InvalidArgument = static_cast<std::int32_t>(0x80070057u);
constexpr std::int32_t CompileFailure = static_cast<std::int32_t>(0x80004005u);
constexpr std::int32_t OutOfMemory = static_cast<std::int32_t>(0x8007000eu);
constexpr std::int32_t Unexpected = static_cast<std::int32_t>(0x8000ffffu);

struct BufferAccessContext {
  const FeMeWarpDispatchDesc *Dispatch = nullptr;
  std::uint32_t Index = 0;
  std::atomic<std::int32_t> *Failure = nullptr;
};

std::int32_t validateBufferAccess(void *Context, std::uint64_t Offset,
                                  std::uint64_t Size, std::uint32_t Flags) {
  auto &Access = *static_cast<BufferAccessContext *>(Context);
  const auto &Dispatch = *Access.Dispatch;
  auto Result = Dispatch.ValidateBufferAccess(
      Dispatch.BufferAccessContext, Access.Index, Offset, Size, Flags);
  return Result > 0 ? Unexpected : Result;
}

void recordBufferAccessFailure(void *Context, std::int32_t Result) {
  auto &Access = *static_cast<BufferAccessContext *>(Context);
  std::int32_t Expected = 0;
  Access.Failure->compare_exchange_strong(Expected, Result);
}

struct ImageAccessContext {
  const FeMeWarpDispatchDesc *Dispatch = nullptr;
  std::uint32_t Index = 0;
  std::atomic<std::int32_t> *Failure = nullptr;
  feme::cpu::FemeImageDescriptor Original{};
  std::array<feme::cpu::FemeImageSubresourceLayout, FeMeWarpMaxImageMipLevels>
      DecodedLayouts{};
  bool BlockCompressed = false;
};

bool prepareBCReadLayout(ImageAccessContext &Access,
                         feme::cpu::FemeImageDescriptor &Image) {
  auto Format = static_cast<feme::cpu::ResourceFormat>(Image.Format);
  auto Target = feme::image::bcSamplingTarget(
      Format, feme::image::BC45Precision::Normalized16);
  bool Volume = Image.Dimension == static_cast<std::uint32_t>(
                                       feme::cpu::ImageDimension::Texture3D);
  constexpr auto Maximum = std::numeric_limits<std::uint64_t>::max();
  std::uint64_t Offset = 0;
  for (unsigned L = 0; L < Image.MipLevels; ++L) {
    auto &Layout = Access.DecodedLayouts[L];
    auto Height = std::max(1u, Image.Height >> L);
    auto Slices = Volume ? std::max(1u, Image.Depth >> L) : Image.ArrayLayers;
    Layout.Offset = Offset;
    Layout.RowPitch =
        std::uint64_t(std::max(1u, Image.Width >> L)) * Target.BytesPerTexel;
    if (Height > Maximum / Layout.RowPitch)
      return false;
    Layout.SlicePitch = Layout.RowPitch * Height;
    if (Slices > (Maximum - Offset) / Layout.SlicePitch)
      return false;
    Offset += Layout.SlicePitch * Slices;
  }
  Access.BlockCompressed = true;
  Image.SizeInBytes = Offset;
  Image.Format = static_cast<std::uint32_t>(Target.Format);
  Image.MipLayouts = Access.DecodedLayouts.data();
  Image.Flags |= feme::cpu::FEME_IMAGE_READ_CALLBACK;
  Image.BorderComponentMask =
      feme::image::compressedFormatBorderComponentMask(Format);
  return true;
}

std::int32_t bcImageReadOffset(const ImageAccessContext &Access,
                               std::uint64_t Offset, std::uint64_t Size,
                               std::uint64_t &SourceOffset,
                               std::uint64_t &BlockTexelOffset) {
  const auto &Original = Access.Original;
  auto Format = static_cast<feme::cpu::ResourceFormat>(Original.Format);
  auto Target = feme::image::bcSamplingTarget(
      Format, feme::image::BC45Precision::Normalized16);
  if (Size != Target.BytesPerTexel)
    return InvalidArgument;
  bool Volume = Original.Dimension == static_cast<std::uint32_t>(
                                          feme::cpu::ImageDimension::Texture3D);
  for (unsigned L = 0; L < Original.MipLevels; ++L) {
    const auto &Destination = Access.DecodedLayouts[L];
    auto Slices =
        Volume ? std::max(1u, Original.Depth >> L) : Original.ArrayLayers;
    if (Offset < Destination.Offset ||
        Offset - Destination.Offset >= Destination.SlicePitch * Slices)
      continue;
    auto Delta = Offset - Destination.Offset;
    auto Slice = Delta / Destination.SlicePitch;
    auto InSlice = Delta % Destination.SlicePitch;
    auto Y = InSlice / Destination.RowPitch;
    auto InRow = InSlice % Destination.RowPitch;
    auto X = InRow / Target.BytesPerTexel;
    auto Width = std::max(1u, Original.Width >> L);
    auto Height = std::max(1u, Original.Height >> L);
    if (X >= Width || Y >= Height || InRow % Target.BytesPerTexel)
      return InvalidArgument;
    const auto &Source = Original.MipLayouts[L];
    SourceOffset = Source.Offset + Slice * Source.SlicePitch +
                   Y / 4 * Source.RowPitch +
                   X / 4 * feme::image::bytesPerBlock(Format);
    BlockTexelOffset = (Y % 4 * 4 + X % 4) * Target.BytesPerTexel;
    return 0;
  }
  return InvalidArgument;
}

std::int32_t validateImageAccess(void *Context, std::uint64_t Offset,
                                 std::uint64_t Size, std::uint32_t Flags) {
  auto &Access = *static_cast<ImageAccessContext *>(Context);
  if (Access.BlockCompressed) {
    if (Flags)
      return InvalidArgument;
    std::uint64_t BlockTexelOffset = 0, SourceOffset = 0;
    if (auto Result = bcImageReadOffset(Access, Offset, Size, SourceOffset,
                                        BlockTexelOffset))
      return Result;
    Offset = SourceOffset;
    Size = feme::image::bytesPerBlock(
        static_cast<feme::cpu::ResourceFormat>(Access.Original.Format));
  }
  const auto &Dispatch = *Access.Dispatch;
  auto Result = Dispatch.ValidateImageAccess(Dispatch.ImageAccessContext,
                                             Access.Index, Offset, Size, Flags);
  return Result > 0 ? Unexpected : Result;
}

std::int32_t readBCImageTexel(void *Context, std::uint64_t Offset,
                              std::uint64_t Size, void *Output) {
  auto &Access = *static_cast<ImageAccessContext *>(Context);
  std::uint64_t SourceOffset = 0, BlockTexelOffset = 0;
  if (auto Result = bcImageReadOffset(Access, Offset, Size, SourceOffset,
                                      BlockTexelOffset))
    return Result;
  alignas(std::uint16_t) std::array<std::uint8_t, 128> Block{};
  feme::image::decodeBCBlock(
      static_cast<feme::cpu::ResourceFormat>(Access.Original.Format),
      static_cast<const std::uint8_t *>(Access.Original.Data) + SourceOffset,
      Block.data(), feme::image::BC3AlphaRounding::Nearest,
      feme::image::BCColorInterpolation::Fixed8,
      feme::image::BC45Precision::Normalized16);
  std::memcpy(Output, Block.data() + BlockTexelOffset, Size);
  return 0;
}

void recordImageAccessFailure(void *Context, std::int32_t Result) {
  auto &Access = *static_cast<ImageAccessContext *>(Context);
  std::int32_t Expected = 0;
  Access.Failure->compare_exchange_strong(Expected, Result);
}

feme::cpu::ResourceFormat typedBufferFormat(std::uint32_t Format) {
  switch (Format) {
  case DXGI_FORMAT_R32_FLOAT:
    return feme::cpu::ResourceFormat::R32_FLOAT;
  case DXGI_FORMAT_R32_UINT:
    return feme::cpu::ResourceFormat::R32_UINT;
  case DXGI_FORMAT_R32_SINT:
    return feme::cpu::ResourceFormat::R32_SINT;
  case DXGI_FORMAT_R32G32_FLOAT:
    return feme::cpu::ResourceFormat::R32G32_FLOAT;
  case DXGI_FORMAT_R32G32_UINT:
    return feme::cpu::ResourceFormat::R32G32_UINT;
  case DXGI_FORMAT_R32G32_SINT:
    return feme::cpu::ResourceFormat::R32G32_SINT;
  case DXGI_FORMAT_R32G32B32A32_FLOAT:
    return feme::cpu::ResourceFormat::R32G32B32A32_FLOAT;
  case DXGI_FORMAT_R32G32B32A32_UINT:
    return feme::cpu::ResourceFormat::R32G32B32A32_UINT;
  case DXGI_FORMAT_R32G32B32A32_SINT:
    return feme::cpu::ResourceFormat::R32G32B32A32_SINT;
  case DXGI_FORMAT_R8_UNORM:
    return feme::cpu::ResourceFormat::R8_UNORM;
  case DXGI_FORMAT_R8_UINT:
    return feme::cpu::ResourceFormat::R8_UINT;
  case DXGI_FORMAT_R8_SINT:
    return feme::cpu::ResourceFormat::R8_SINT;
  case DXGI_FORMAT_R8G8_UINT:
    return feme::cpu::ResourceFormat::R8G8_UINT;
  case DXGI_FORMAT_R8G8_SINT:
    return feme::cpu::ResourceFormat::R8G8_SINT;
  case DXGI_FORMAT_R16G16_UINT:
    return feme::cpu::ResourceFormat::R16G16_UINT;
  case DXGI_FORMAT_R16G16_SINT:
    return feme::cpu::ResourceFormat::R16G16_SINT;
  case DXGI_FORMAT_R16G16_FLOAT:
    return feme::cpu::ResourceFormat::R16G16_FLOAT;
  case DXGI_FORMAT_R16_FLOAT:
    return feme::cpu::ResourceFormat::R16_FLOAT;
  case DXGI_FORMAT_R16_UINT:
    return feme::cpu::ResourceFormat::R16_UINT;
  case DXGI_FORMAT_R16_SINT:
    return feme::cpu::ResourceFormat::R16_SINT;
  case DXGI_FORMAT_R8G8B8A8_UNORM:
    return feme::cpu::ResourceFormat::R8G8B8A8_UNORM;
  case DXGI_FORMAT_R8G8B8A8_UINT:
    return feme::cpu::ResourceFormat::R8G8B8A8_UINT;
  case DXGI_FORMAT_R8G8B8A8_SINT:
    return feme::cpu::ResourceFormat::R8G8B8A8_SINT;
  case DXGI_FORMAT_R16G16B16A16_FLOAT:
    return feme::cpu::ResourceFormat::R16G16B16A16_FLOAT;
  case DXGI_FORMAT_R16G16B16A16_UINT:
    return feme::cpu::ResourceFormat::R16G16B16A16_UINT;
  case DXGI_FORMAT_R16G16B16A16_SINT:
    return feme::cpu::ResourceFormat::R16G16B16A16_SINT;
  default:
    return feme::cpu::ResourceFormat::Unknown;
  }
}

std::uint32_t typedBufferElementSize(feme::cpu::ResourceFormat Format) {
  using feme::cpu::ResourceFormat;
  switch (Format) {
  case ResourceFormat::R8_UNORM:
  case ResourceFormat::R8_UINT:
  case ResourceFormat::R8_SINT:
    return 1;
  case ResourceFormat::R16_FLOAT:
  case ResourceFormat::R16_UINT:
  case ResourceFormat::R16_SINT:
  case ResourceFormat::R8G8_UINT:
  case ResourceFormat::R8G8_SINT:
    return 2;
  case ResourceFormat::R8G8B8A8_UNORM:
  case ResourceFormat::R8G8B8A8_UINT:
  case ResourceFormat::R8G8B8A8_SINT:
  case ResourceFormat::R32_FLOAT:
  case ResourceFormat::R32_UINT:
  case ResourceFormat::R32_SINT:
  case ResourceFormat::R16G16_UINT:
  case ResourceFormat::R16G16_SINT:
  case ResourceFormat::R16G16_FLOAT:
    return 4;
  case ResourceFormat::R32G32_FLOAT:
  case ResourceFormat::R32G32_UINT:
  case ResourceFormat::R32G32_SINT:
  case ResourceFormat::R16G16B16A16_FLOAT:
  case ResourceFormat::R16G16B16A16_UINT:
  case ResourceFormat::R16G16B16A16_SINT:
    return 8;
  case ResourceFormat::R32G32B32A32_FLOAT:
  case ResourceFormat::R32G32B32A32_UINT:
  case ResourceFormat::R32G32B32A32_SINT:
    return 16;
  default:
    return 0;
  }
}

std::uint32_t componentSwizzle(std::uint32_t Mapping) {
  if (Mapping == FeMeWarpDefaultComponentMapping)
    return 0;
  std::uint32_t Swizzle = 0;
  for (unsigned I = 0; I != 4; ++I) {
    auto Source = (Mapping >> (I * 3)) & 7;
    auto Channel =
        Source < 4 ? static_cast<feme::cpu::ImageComponentSwizzle>(Source + 3)
        : Source == 4 ? feme::cpu::ImageComponentSwizzle::Zero
                      : feme::cpu::ImageComponentSwizzle::One;
    Swizzle |= static_cast<std::uint32_t>(Channel) << (I * 8);
  }
  return Swizzle;
}

feme::cpu::ResourceFormat sampledImageFormat(std::uint32_t Format) {
  using F = feme::cpu::ResourceFormat;
  switch (Format) {
  case DXGI_FORMAT_R8G8_UNORM:
    return F::R8G8_UNORM;
  case DXGI_FORMAT_R16_UNORM:
    return F::R16_UNORM;
  case DXGI_FORMAT_R16G16_UNORM:
    return F::R16G16_UNORM;
  case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    return F::R8G8B8A8_UNORM_SRGB;
  case DXGI_FORMAT_BC1_UNORM:
    return F::BC1_RGBA_UNORM;
  case DXGI_FORMAT_BC1_UNORM_SRGB:
    return F::BC1_RGBA_SRGB;
  case DXGI_FORMAT_BC2_UNORM:
    return F::BC2_UNORM;
  case DXGI_FORMAT_BC2_UNORM_SRGB:
    return F::BC2_SRGB;
  case DXGI_FORMAT_BC3_UNORM:
    return F::BC3_UNORM;
  case DXGI_FORMAT_BC3_UNORM_SRGB:
    return F::BC3_SRGB;
  case DXGI_FORMAT_BC4_UNORM:
    return F::BC4_UNORM;
  case DXGI_FORMAT_BC4_SNORM:
    return F::BC4_SNORM;
  case DXGI_FORMAT_BC5_UNORM:
    return F::BC5_UNORM;
  case DXGI_FORMAT_BC5_SNORM:
    return F::BC5_SNORM;
  case DXGI_FORMAT_BC6H_UF16:
    return F::BC6H_UFLOAT;
  case DXGI_FORMAT_BC6H_SF16:
    return F::BC6H_SFLOAT;
  case DXGI_FORMAT_BC7_UNORM:
    return F::BC7_UNORM;
  case DXGI_FORMAT_BC7_UNORM_SRGB:
    return F::BC7_SRGB;
  default:
    return typedBufferFormat(Format);
  }
}

std::optional<feme::cpu::ImageDimension>
imageDimension(FeMeWarpImageDimension Dimension) {
  using D = feme::cpu::ImageDimension;
  switch (Dimension) {
  case FeMeWarpImageDimension::Texture1D:
    return D::Texture1D;
  case FeMeWarpImageDimension::Texture1DArray:
    return D::Texture1DArray;
  case FeMeWarpImageDimension::Texture2D:
    return D::Texture2D;
  case FeMeWarpImageDimension::Texture2DArray:
    return D::Texture2DArray;
  case FeMeWarpImageDimension::Texture2DMS:
    return D::Texture2DMS;
  case FeMeWarpImageDimension::Texture2DMSArray:
    return D::Texture2DMSArray;
  case FeMeWarpImageDimension::Texture3D:
    return D::Texture3D;
  case FeMeWarpImageDimension::TextureCube:
    return D::TextureCube;
  case FeMeWarpImageDimension::TextureCubeArray:
    return D::TextureCubeArray;
  }
  return std::nullopt;
}

bool prepareImage(const FeMeWarpImageBinding &Image,
                  feme::cpu::FemeImageDescriptor &Descriptor,
                  std::array<feme::cpu::FemeImageSubresourceLayout,
                             FeMeWarpMaxImageMipLevels> &Layouts) {
  auto Dimension = imageDimension(Image.Dimension);
  auto Format = sampledImageFormat(Image.Format);
  bool Compressed = feme::cpu::isBCFormat(Format);
  bool SampledOnly = Compressed || Image.Format == DXGI_FORMAT_R8G8_UNORM ||
                     Image.Format == DXGI_FORMAT_R16_UNORM ||
                     Image.Format == DXGI_FORMAT_R16G16_UNORM ||
                     Image.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
  auto ElementSize = SampledOnly ? feme::image::bytesPerBlock(Format)
                                 : typedBufferElementSize(Format);
  auto Block = Compressed ? 4u : 1u;
  bool Multisample =
      Image.Dimension == FeMeWarpImageDimension::Texture2DMS ||
      Image.Dimension == FeMeWarpImageDimension::Texture2DMSArray;
  if (!Dimension || Image.Namespace < 1 || Image.Namespace > 2 ||
      (SampledOnly && Image.Namespace != 1) ||
      (!Image.Data != !Image.SizeInBytes) || Image.PlaneCount != 1 ||
      !Image.SampleCount || Image.SampleCount > 32 ||
      (Image.SampleCount & (Image.SampleCount - 1)) ||
      (!Multisample && Image.SampleCount != 1) ||
      (Multisample && (Image.Namespace != 1 || Compressed)) ||
      !FeMeWarpValidComponentMapping(Image.Shader4ComponentMapping) ||
      (Image.Namespace == 2 &&
       Image.Shader4ComponentMapping != FeMeWarpDefaultComponentMapping))
    return false;
  if (!Image.Data)
    return !Image.Width && !Image.Height && !Image.Depth && !Image.MipLevels &&
           !Image.MipLayoutCount && !Image.MipLayouts &&
           !Image.FirstDepthSlice && (!Image.Format || ElementSize);
  using D = feme::cpu::ImageDimension;
  bool Volume = *Dimension == D::Texture3D;
  bool OneDimensional =
      *Dimension == D::Texture1D || *Dimension == D::Texture1DArray;
  bool Cube = *Dimension == D::TextureCube || *Dimension == D::TextureCubeArray;
  bool Array = *Dimension == D::Texture1DArray ||
               *Dimension == D::Texture2DArray ||
               *Dimension == D::Texture2DMSArray || Cube;
  if (Compressed && (Volume || OneDimensional))
    return false;
  if (!ElementSize || !Image.Width || !Image.Height || !Image.Depth ||
      Image.Width > (Volume ? 2048u : 16384u) ||
      Image.Height > (Volume ? 2048u : 16384u) || Image.Depth > 2048 ||
      (OneDimensional && Image.Height != 1) || (!Volume && Image.Depth != 1) ||
      !Image.ArrayLayers || Image.ArrayLayers > 2048 ||
      (!Array && Image.ArrayLayers != 1) ||
      (Cube && (Image.Namespace != 1 || Image.Width != Image.Height ||
                Image.ArrayLayers % 6)) ||
      (*Dimension == D::TextureCube && Image.ArrayLayers != 6) ||
      (Multisample && Image.MipLevels != 1) || !Image.MipLevels ||
      Image.MipLevels > Layouts.size() ||
      Image.MipLayoutCount != Image.MipLevels || !Image.MipLayouts)
    return false;
  if (Image.FirstDepthSlice &&
      (!Volume || Image.Namespace != 2 || Image.MipLevels != 1 ||
       Image.FirstDepthSlice >= Image.Depth))
    return false;
  unsigned MaxMips = 0;
  for (auto Extent = std::max(Image.Width, std::max(Image.Height, Image.Depth));
       Extent; Extent >>= 1)
    ++MaxMips;
  if (Image.MipLevels > MaxMips)
    return false;
  for (unsigned I = 0; I < Image.MipLevels; ++I) {
    const auto &Layout = Image.MipLayouts[I];
    auto Width = std::max(1u, Image.Width >> I);
    auto Height = (std::max(1u, Image.Height >> I) + Block - 1) / Block;
    auto Slices = Volume ? std::max(1u, Image.Depth >> I) : Image.ArrayLayers;
    std::uint64_t RowBytes = ((std::uint64_t(Width) + Block - 1) / Block) *
                             ElementSize * Image.SampleCount;
    if (Layout.Offset >= Image.SizeInBytes || Layout.RowPitch < RowBytes ||
        Layout.RowPitch > Image.SizeInBytes ||
        Layout.SlicePitch > Image.SizeInBytes)
      return false;
    std::uint64_t Remaining = Image.SizeInBytes - Layout.Offset;
    if (RowBytes > Remaining ||
        (Height > 1 && Layout.RowPitch > (Remaining - RowBytes) / (Height - 1)))
      return false;
    std::uint64_t SliceBytes =
        RowBytes + std::uint64_t(Height - 1) * Layout.RowPitch;
    if (Layout.SlicePitch < SliceBytes ||
        (Slices > 1 &&
         Layout.SlicePitch > (Remaining - SliceBytes) / (Slices - 1)))
      return false;
    Layouts[I] = {Layout.Offset, Layout.RowPitch, Layout.SlicePitch,
                  Multisample ? ElementSize : 0};
  }
  Descriptor.Data = Image.Data;
  Descriptor.SizeInBytes = Image.SizeInBytes;
  Descriptor.Dimension = static_cast<std::uint32_t>(*Dimension);
  Descriptor.Format = static_cast<std::uint32_t>(Format);
  Descriptor.Width = Image.Width;
  Descriptor.Height = Image.Height;
  Descriptor.Depth = Image.Depth;
  Descriptor.FirstDepthSlice = Image.FirstDepthSlice;
  Descriptor.MipLevels = Image.MipLevels;
  Descriptor.ArrayLayers = Image.ArrayLayers;
  Descriptor.PlaneCount = 1;
  Descriptor.SampleCount = Image.SampleCount;
  Descriptor.Flags = Image.Namespace == 1 ? feme::cpu::FEME_IMAGE_SAMPLED
                                          : feme::cpu::FEME_IMAGE_STORAGE;
  if (Image.Namespace == 1) {
    Descriptor.Flags |= feme::cpu::FEME_IMAGE_LOAD_SWIZZLE |
                        feme::cpu::FEME_IMAGE_OOB_FORMAT_DEFAULTS;
    if (!Compressed)
      Descriptor.Flags |= feme::cpu::FEME_IMAGE_D3D_BORDER_CONVERSION;
  } else
    Descriptor.Flags |= feme::cpu::FEME_IMAGE_SATURATE_INTEGER_STORES |
                        feme::cpu::FEME_IMAGE_OOB_FORMAT_DEFAULTS;
  Descriptor.MipLayouts = Layouts.data();
  Descriptor.MipLayoutCount = Image.MipLevels;
  Descriptor.Swizzle = componentSwizzle(Image.Shader4ComponentMapping);
  return true;
}

bool prepareSampler(const FeMeWarpSamplerBinding &Sampler,
                    feme::cpu::FemeSamplerDescriptor &Descriptor) {
  if (!FeMeWarpValidSampler(Sampler))
    return false;
  Descriptor.MinFilter = (Sampler.Filter >> 4) & 1;
  Descriptor.MagFilter = (Sampler.Filter >> 2) & 1;
  Descriptor.MipFilter = Sampler.Filter & 1;
  Descriptor.AddressU = Sampler.AddressU - 1;
  Descriptor.AddressV = Sampler.AddressV - 1;
  Descriptor.AddressW = Sampler.AddressW - 1;
  Descriptor.LodBias = Sampler.MipLODBias;
  Descriptor.MinLod = Sampler.MinLOD;
  Descriptor.MaxLod = Sampler.MaxLOD;
  Descriptor.CompareFunc = Sampler.ComparisonFunc - 1;
  std::copy(std::begin(Sampler.BorderColor), std::end(Sampler.BorderColor),
            Descriptor.BorderColor);
  Descriptor.MaxAnisotropy = Sampler.MaxAnisotropy;
  auto Reduction = (Sampler.Filter >> 7) & 3;
  Descriptor.ReductionMode = Reduction > 1 ? Reduction - 1 : 0;
  Descriptor.Flags =
      (Reduction == 1 ? feme::cpu::FEME_SAMPLER_COMPARE_ENABLE : 0) |
      (Sampler.Filter & 0x40 ? feme::cpu::FEME_SAMPLER_ANISOTROPY_ENABLE : 0);
  return true;
}

template <typename Input>
feme::cpu::BoundResourceNamespace bindingNamespace(const Input &Binding) {
  if constexpr (std::is_same_v<Input, FeMeWarpSamplerBinding>)
    return feme::cpu::BoundResourceNamespace::Unspecified;
  else
    return static_cast<feme::cpu::BoundResourceNamespace>(Binding.Namespace);
}

template <typename Input> auto bindingKey(const Input &Binding) {
  return std::tuple{bindingNamespace(Binding), Binding.Space, Binding.Register};
}

template <typename Input>
std::int32_t buildBindingOrder(llvm::ArrayRef<Input> Inputs,
                               FeMeWarpBindingStorage<std::uint32_t> &Order) {
  if (Order.size() != Inputs.size()) {
    llvm::errs() << "FeMe WARP dispatch: invalid binding index storage\n";
    return InvalidArgument;
  }
  for (unsigned I = 0; I < Inputs.size(); ++I)
    Order[I] = I;
  if (Order.size())
    std::sort(Order.data(), Order.data() + Order.size(),
              [&](unsigned A, unsigned B) {
                return bindingKey(Inputs[A]) < bindingKey(Inputs[B]);
              });
  for (std::size_t I = 1; I < Order.size(); ++I)
    if (bindingKey(Inputs[Order[I - 1]]) == bindingKey(Inputs[Order[I]])) {
      llvm::errs() << "FeMe WARP dispatch: duplicate descriptor binding\n";
      return InvalidArgument;
    }
  return 0;
}

template <typename Input, typename Descriptor, typename Binding>
bool bindRanges(feme::cpu::ResourceInfoView Info,
                feme::cpu::BoundResourceClass Class,
                const FeMeWarpBindingStorage<std::uint32_t> &RangeSizes,
                llvm::ArrayRef<Input> Inputs,
                const FeMeWarpBindingStorage<std::uint32_t> &Order,
                const FeMeWarpBindingStorage<Descriptor> &InputDescriptors,
                FeMeWarpBindingStorage<Descriptor> &Descriptors,
                FeMeWarpBindingStorage<Binding> &Bindings,
                std::uint32_t &BindingCount) {
  std::uint32_t DescriptorCount = 0;
  for (auto [Index, Range] : llvm::enumerate(Info.BoundRanges)) {
    if (Range.Class != Class)
      continue;
    auto Count = RangeSizes[Index];
    if (Count > Descriptors.size() - DescriptorCount ||
        std::uint64_t{Count} > (std::uint64_t{1} << 32) - Range.BaseRegister) {
      llvm::errs()
          << "FeMe WARP dispatch: unsupported descriptor range extent\n";
      return false;
    }
    auto *RangeDescriptors =
        Count ? Descriptors.data() + DescriptorCount : nullptr;
    std::size_t Position = 0;
    if (Order.size()) {
      auto *First = std::lower_bound(
          Order.data(), Order.data() + Order.size(),
          std::tuple{Range.Namespace, Range.Space, Range.BaseRegister},
          [&](unsigned Index, const auto &Key) {
            return bindingKey(Inputs[Index]) < Key;
          });
      Position = First - Order.data();
    }
    for (unsigned I = 0; I < Count; ++I) {
      if (Position == Order.size() ||
          bindingKey(Inputs[Order[Position]]) !=
              std::tuple{Range.Namespace, Range.Space,
                         Range.BaseRegister + I}) {
        llvm::errs()
            << "FeMe WARP dispatch: required descriptor range not bound"
            << " (class=" << static_cast<unsigned>(Class)
            << ", space=" << Range.Space
            << ", register=" << Range.BaseRegister + I << ")\n";
        return false;
      }
      RangeDescriptors[I] = InputDescriptors[Order[Position++]];
    }
    auto &BoundBinding = Bindings[BindingCount++];
    BoundBinding.Space = Range.Space;
    BoundBinding.BaseRegister = Range.BaseRegister;
    BoundBinding.Descriptors = {RangeDescriptors, Count};
    if constexpr (!std::is_same_v<Binding, feme::cpu::BoundSamplerBinding>)
      BoundBinding.Namespace = Range.Namespace;
    DescriptorCount += Count;
  }
  return true;
}

template <typename Input>
std::optional<std::uint32_t> descriptorSourceIndex(
    feme::cpu::ResourceInfoView Info,
    llvm::ArrayRef<feme::cpu::PreparedBoundResourceRange> Extents,
    llvm::ArrayRef<std::uint32_t> Sizes, std::uint32_t Class,
    std::uint32_t HeapIndex, llvm::ArrayRef<Input> Inputs,
    llvm::ArrayRef<std::uint32_t> Order) {
  for (auto [Index, Range] : llvm::enumerate(Info.BoundRanges)) {
    if (static_cast<std::uint32_t>(Range.Class) != Class)
      continue;
    auto Base = Extents.empty() ? Range.HeapBase : Extents[Index].HeapBase;
    if (HeapIndex < Base || HeapIndex - Base >= Sizes[Index])
      continue;
    auto Key = std::tuple{Range.Namespace, Range.Space,
                          Range.BaseRegister + (HeapIndex - Base)};
    auto It = std::lower_bound(
        Order.begin(), Order.end(), Key,
        [&](unsigned I, const auto &K) { return bindingKey(Inputs[I]) < K; });
    if (It != Order.end() && bindingKey(Inputs[*It]) == Key)
      return *It;
    break;
  }
  return std::nullopt;
}

std::int32_t
prepareRangeExtents(feme::cpu::ResourceInfoView Info,
                    llvm::ArrayRef<FeMeWarpRuntimeBindingExtent> Extents,
                    FeMeWarpBindingStorage<std::uint32_t> &Sizes,
                    std::array<std::uint32_t, 3> &Totals) {
  if (Sizes.size() != Info.BoundRanges.size()) {
    llvm::errs() << "FeMe WARP dispatch: invalid range extent storage\n";
    return InvalidArgument;
  }
  auto RangeKey = [](const feme::cpu::BoundResourceRange &Range) {
    auto Namespace = Range.Class == feme::cpu::BoundResourceClass::Sampler
                         ? 4u
                         : static_cast<unsigned>(Range.Namespace);
    return std::tuple{static_cast<unsigned>(Range.Class), Namespace,
                      Range.Space, Range.BaseRegister};
  };
  auto ExtentKey = [](const FeMeWarpRuntimeBindingExtent &Extent) {
    return std::tuple{Extent.Class, Extent.Namespace, Extent.Space,
                      Extent.Register};
  };
  for (const auto &Extent : Extents) {
    if (Extent.Size != sizeof(Extent) || Extent.Class > 2 ||
        !Extent.Namespace || Extent.Namespace > 4 ||
        std::uint64_t{Extent.Count} >
            (std::uint64_t{1} << 32) - Extent.Register ||
        llvm::none_of(Info.BoundRanges, [&](const auto &Range) {
          return Range.RangeSize == UINT32_MAX &&
                 RangeKey(Range) == ExtentKey(Extent);
        })) {
      llvm::errs() << "FeMe WARP dispatch: invalid runtime range extent\n";
      return InvalidArgument;
    }
  }
  for (auto [Index, Range] : llvm::enumerate(Info.BoundRanges)) {
    auto Count = Range.RangeSize;
    if (Count == UINT32_MAX) {
      const FeMeWarpRuntimeBindingExtent *Matched = nullptr;
      for (const auto &Extent : Extents)
        if (RangeKey(Range) == ExtentKey(Extent)) {
          if (Matched) {
            llvm::errs()
                << "FeMe WARP dispatch: duplicate runtime range extent\n";
            return InvalidArgument;
          }
          Matched = &Extent;
        }
      if (!Matched) {
        llvm::errs() << "FeMe WARP dispatch: missing runtime range extent\n";
        return InvalidArgument;
      }
      Count = Matched->Count;
    }
    auto &Total = Totals[static_cast<unsigned>(Range.Class)];
    if (Count > UINT32_MAX - Total) {
      llvm::errs() << "FeMe WARP dispatch: descriptor extent overflow\n";
      return InvalidArgument;
    }
    Total += Count;
    Sizes[Index] = Count;
  }
  return 0;
}

class CompilerMemoryLease {
  FeMeWarpMemoryCallbacks Callbacks;
  void *Token = nullptr;

public:
  CompilerMemoryLease() = default;
  CompilerMemoryLease(const CompilerMemoryLease &) = delete;
  CompilerMemoryLease &operator=(const CompilerMemoryLease &) = delete;
  CompilerMemoryLease(CompilerMemoryLease &&Other)
      : Callbacks(Other.Callbacks), Token(std::exchange(Other.Token, nullptr)) {
  }
  ~CompilerMemoryLease() {
    if (Token)
      Callbacks.Release(Callbacks.Context, Token);
  }
  const FeMeWarpMemoryCallbacks *callbacks() const {
    return Callbacks.Reserve ? &Callbacks : nullptr;
  }
  std::int32_t reserve(const FeMeWarpMemoryCallbacks *Memory,
                       std::uint64_t Bytes) {
    if (!Memory)
      return 0;
    if (Memory->Size != sizeof(*Memory) || !Memory->Reserve ||
        !Memory->Release) {
      llvm::errs() << "FeMe WARP compiler: invalid memory callbacks\n";
      return InvalidArgument;
    }
    Callbacks = *Memory;
    auto Result = Callbacks.Reserve(Callbacks.Context, Bytes, &Token);
    if (Result || !Token) {
      llvm::errs() << "FeMe WARP compiler: memory admission failed\n";
      if (Token)
        Callbacks.Release(Callbacks.Context, std::exchange(Token, nullptr));
      return Result < 0 ? Result : Unexpected;
    }
    return 0;
  }
};

struct StageAllocationState
    : llvm::ThreadSafeRefCountedBase<StageAllocationState> {
  CompilerMemoryLease Charge;
  std::atomic<std::int32_t> JITFailure{0};
  explicit StageAllocationState(CompilerMemoryLease &&Charge)
      : Charge(std::move(Charge)) {}
  void recordJITFailure(std::int32_t Result) {
    std::int32_t Expected = 0;
    JITFailure.compare_exchange_strong(Expected, Result);
  }
};

class StageMemoryMapper final
    : public llvm::SectionMemoryManager::MemoryMapper {
  struct Block {
    CompilerMemoryLease Charge;
    llvm::sys::MemoryBlock Memory;
    Block *Next = nullptr;
    explicit Block(CompilerMemoryLease &&Charge) : Charge(std::move(Charge)) {}
  };
  llvm::IntrusiveRefCntPtr<StageAllocationState> State;
  Block *Blocks = nullptr;

  llvm::sys::MemoryBlock fail(std::error_code &EC, std::int32_t Result,
                              llvm::StringRef Message) {
    llvm::errs() << "FeMe WARP compiler: " << Message << "\n";
    State->recordJITFailure(Result);
    EC = std::make_error_code(std::errc::not_enough_memory);
    return {};
  }

public:
  explicit StageMemoryMapper(
      llvm::IntrusiveRefCntPtr<StageAllocationState> State)
      : State(std::move(State)) {}
  ~StageMemoryMapper() override {
    while (Blocks) {
      auto *Current = std::exchange(Blocks, Blocks->Next);
      if (auto EC = llvm::sys::Memory::releaseMappedMemory(Current->Memory))
        llvm::errs() << "FeMe WARP compiler: JIT cleanup failed; retaining "
                        "allocation charge: "
                     << EC.message() << "\n";
      else {
        CompilerMemoryLease Charge(std::move(Current->Charge));
        delete Current;
      }
    }
  }
  llvm::sys::MemoryBlock
  allocateMappedMemory(llvm::SectionMemoryManager::AllocationPurpose,
                       std::size_t NumBytes,
                       const llvm::sys::MemoryBlock *NearBlock, unsigned Flags,
                       std::error_code &EC) override {
    SYSTEM_INFO Info{};
    GetSystemInfo(&Info);
    std::size_t Granularity = Info.dwAllocationGranularity;
    constexpr auto Maximum = std::numeric_limits<std::size_t>::max();
    if (!NumBytes || !Granularity || NumBytes > Maximum - (Granularity - 1))
      return fail(EC, OutOfMemory, "JIT mapping extent overflow");
    auto Rounded = ((NumBytes + Granularity - 1) / Granularity) * Granularity;
    if (Rounded > Maximum - sizeof(Block))
      return fail(EC, OutOfMemory, "JIT mapping bookkeeping extent overflow");
    CompilerMemoryLease Charge;
    auto Result =
        Charge.reserve(State->Charge.callbacks(), Rounded + sizeof(Block));
    if (Result)
      return fail(EC, Result, "JIT mapped memory admission failed");
    auto Pending =
        std::unique_ptr<Block>(new (std::nothrow) Block(std::move(Charge)));
    if (!Pending)
      return fail(EC, OutOfMemory, "JIT mapping bookkeeping allocation failed");
    Pending->Memory =
        llvm::sys::Memory::allocateMappedMemory(Rounded, NearBlock, Flags, EC);
    if (EC || !Pending->Memory.base())
      return fail(EC, OutOfMemory, "JIT mapped memory allocation failed");
    assert(Pending->Memory.allocatedSize() == Rounded &&
           "Windows JIT mapping exceeded its admitted allocation extent");
    Pending->Next = Blocks;
    Blocks = Pending.release();
    return Blocks->Memory;
  }
  std::error_code protectMappedMemory(const llvm::sys::MemoryBlock &Memory,
                                      unsigned Flags) override {
    auto EC = llvm::sys::Memory::protectMappedMemory(Memory, Flags);
    if (EC)
      llvm::errs() << "FeMe WARP compiler: JIT protection failed: "
                   << EC.message() << "\n";
    return EC;
  }
  std::error_code releaseMappedMemory(llvm::sys::MemoryBlock &Memory) override {
    auto **Link = &Blocks;
    while (*Link && (*Link)->Memory.base() != Memory.base())
      Link = &(*Link)->Next;
    if (!*Link) {
      llvm::errs() << "FeMe WARP compiler: untracked JIT mapping release\n";
      return std::make_error_code(std::errc::invalid_argument);
    }
    if (auto EC = llvm::sys::Memory::releaseMappedMemory(Memory)) {
      llvm::errs() << "FeMe WARP compiler: JIT mapping release failed: "
                   << EC.message() << "\n";
      return EC;
    }
    auto *Retired = *Link;
    *Link = Retired->Next;
    CompilerMemoryLease Charge(std::move(Retired->Charge));
    delete Retired;
    return {};
  }
};

struct StageMemoryMapperOwner {
  CompilerMemoryLease Charge;
  StageMemoryMapper Mapper;
  StageMemoryMapperOwner(CompilerMemoryLease &&Charge,
                         llvm::IntrusiveRefCntPtr<StageAllocationState> State)
      : Charge(std::move(Charge)), Mapper(std::move(State)) {}
};

// Destroy the section manager and its mappings before their mapper and lease.
class StageMemoryManager final : private StageMemoryMapperOwner,
                                 public llvm::SectionMemoryManager {
public:
  StageMemoryManager(CompilerMemoryLease &&Charge,
                     llvm::IntrusiveRefCntPtr<StageAllocationState> State)
      : StageMemoryMapperOwner(std::move(Charge), std::move(State)),
        llvm::SectionMemoryManager(&Mapper) {}
};

struct SharedShader : llvm::ThreadSafeRefCountedBase<SharedShader> {
  CompilerMemoryLease Charge;
  CompilerMemoryLease ReflectionCharge;
  std::shared_ptr<feme::cpu::ExecutableStage> Stage;
  feme::dxil::ShaderBindingRequirements Bindings;
  bool HasBindings;
  bool UsesNativeImageOrSamplerHeap = false;
  SharedShader(CompilerMemoryLease &&Charge,
               feme::dxil::ShaderBindingRequirements &&Bindings,
               bool HasBindings, bool NativeImageHeap)
      : Charge(std::move(Charge)), Bindings(std::move(Bindings)),
        HasBindings(HasBindings),
        UsesNativeImageOrSamplerHeap(NativeImageHeap) {}
};

std::int32_t
sharedMemoryExtent(const feme::cpu::GroupSharedRequirements &Shared,
                   std::size_t &Bytes, std::size_t &Space) {
  constexpr auto Maximum = std::numeric_limits<std::size_t>::max();
  if (!Shared.Alignment || (Shared.Alignment & (Shared.Alignment - 1)) ||
      Shared.Alignment > Maximum ||
      Shared.Size > Maximum - (Shared.Alignment - 1)) {
    llvm::errs() << "FeMe WARP compiler: invalid shared-memory extent\n";
    return InvalidArgument;
  }
  Bytes = static_cast<std::size_t>(Shared.Size);
  Space = Bytes ? Bytes + static_cast<std::size_t>(Shared.Alignment - 1) : 0;
  return 0;
}

struct PipelineGroupShared {
  CompilerMemoryLease Charge;
  std::unique_ptr<std::uint8_t[]> Allocation;
  void *Memory = nullptr;
  std::mutex Mutex;

  explicit PipelineGroupShared(CompilerMemoryLease &&Charge)
      : Charge(std::move(Charge)) {}
};

struct PipelineGroupSharedDeleter {
  void operator()(PipelineGroupShared *Storage) const {
    // Keep the owner extent charged through deallocation as well.
    CompilerMemoryLease Charge(std::move(Storage->Charge));
    delete Storage;
  }
};

using PipelineGroupSharedOwner =
    std::unique_ptr<PipelineGroupShared, PipelineGroupSharedDeleter>;

std::int32_t createPipelineGroupShared(const SharedShader &Shader,
                                       PipelineGroupSharedOwner &Storage) {
  const auto *Callbacks = Shader.Charge.callbacks();
  if (!Callbacks)
    return 0;
  const auto &Shared = Shader.Stage->GroupSharedReqs;
  std::size_t Bytes = 0, Space = 0;
  if (auto Result = sharedMemoryExtent(Shared, Bytes, Space))
    return Result;
  if (!Space)
    return 0;
  if (Space >
      std::numeric_limits<std::size_t>::max() - sizeof(PipelineGroupShared)) {
    llvm::errs() << "FeMe WARP compiler: shared-memory owner extent overflow\n";
    return InvalidArgument;
  }
  CompilerMemoryLease Charge;
  if (auto Result =
          Charge.reserve(Callbacks, sizeof(PipelineGroupShared) + Space)) {
    llvm::errs()
        << "FeMe WARP compiler: pipeline groupshared admission failed\n";
    return Result;
  }
  auto Pending = PipelineGroupSharedOwner(
      new (std::nothrow) PipelineGroupShared(std::move(Charge)));
  if (!Pending) {
    llvm::errs() << "FeMe WARP compiler: groupshared owner allocation failed\n";
    return OutOfMemory;
  }
  Pending->Allocation.reset(new (std::nothrow) std::uint8_t[Space]);
  if (!Pending->Allocation) {
    llvm::errs()
        << "FeMe WARP compiler: pipeline groupshared allocation failed\n";
    return OutOfMemory;
  }
  Pending->Memory = Pending->Allocation.get();
  if (!std::align(static_cast<std::size_t>(Shared.Alignment), Bytes,
                  Pending->Memory, Space)) {
    llvm::errs()
        << "FeMe WARP compiler: pipeline groupshared alignment failed\n";
    return InvalidArgument;
  }
  Storage = std::move(Pending);
  return 0;
}

struct CompiledShader : llvm::ThreadSafeRefCountedBase<CompiledShader> {
  CompilerMemoryLease Charge;
  llvm::IntrusiveRefCntPtr<SharedShader> Storage;
  PipelineGroupSharedOwner GroupShared;
  CompiledShader(CompilerMemoryLease &&Charge, SharedShader *Storage)
      : Charge(std::move(Charge)), Storage(Storage) {}
};

struct CompilerDispatchWorkspace {
  CompilerMemoryLease Charge, ArraysCharge, HeapsCharge;
  llvm::IntrusiveRefCntPtr<CompiledShader> Pipeline;
  std::mutex Mutex;
  std::array<std::uint32_t, 3> InputCounts{}, DescriptorCounts{};
  FeMeWarpBindingStorage<std::uint32_t> RangeSizes;
  FeMeWarpBindingStorage<std::uint32_t> BufferOrder, ImageOrder, SamplerOrder;
  FeMeWarpBindingStorage<feme::cpu::FemeDescriptor> InputDescriptors,
      Descriptors;
  FeMeWarpBindingStorage<feme::cpu::BoundResourceBinding> Bindings;
  FeMeWarpBindingStorage<BufferAccessContext> AccessContexts;
  FeMeWarpBindingStorage<feme::cpu::FemeResourceAccessGuard> AccessGuards;
  FeMeWarpBindingStorage<feme::cpu::FemeImageDescriptor> InputImages, Images;
  FeMeWarpBindingStorage<std::array<feme::cpu::FemeImageSubresourceLayout,
                                    FeMeWarpMaxImageMipLevels>>
      ImageLayouts;
  FeMeWarpBindingStorage<feme::image::DecodedBCImage> DecodedImages;
  FeMeWarpBindingStorage<ImageAccessContext> ImageContexts;
  FeMeWarpBindingStorage<feme::cpu::FemeImageReadAccessGuard> ImageGuards;
  FeMeWarpBindingStorage<feme::cpu::BoundImageBinding> ImageBindings;
  FeMeWarpBindingStorage<feme::cpu::FemeSamplerDescriptor> InputSamplers,
      Samplers;
  FeMeWarpBindingStorage<feme::cpu::BoundSamplerBinding> SamplerBindings;
  FeMeWarpBindingStorage<feme::cpu::FemeDescriptor> BufferHeap;
  FeMeWarpBindingStorage<feme::cpu::FemeImageDescriptor> ImageHeap;
  FeMeWarpBindingStorage<feme::cpu::FemeSamplerDescriptor> SamplerHeap;
  FeMeWarpBindingStorage<feme::cpu::PreparedBoundResourceRange> PreparedRanges;

  CompilerDispatchWorkspace() = default;
  CompilerDispatchWorkspace(CompilerMemoryLease &&Charge,
                            CompiledShader *Pipeline)
      : Charge(std::move(Charge)), Pipeline(Pipeline) {}

  bool allocateOrders() {
    return BufferOrder.allocate(InputCounts[0]) &&
           ImageOrder.allocate(InputCounts[1]) &&
           SamplerOrder.allocate(InputCounts[2]);
  }

  bool allocateBufferArrays(std::size_t RangeCount, bool ValidateBuffers) {
    return InputDescriptors.allocate(InputCounts[0]) &&
           Descriptors.allocate(DescriptorCounts[0]) &&
           Bindings.allocate(RangeCount) &&
           (!ValidateBuffers || (AccessContexts.allocate(InputCounts[0]) &&
                                 AccessGuards.allocate(InputCounts[0])));
  }

  bool allocateImageArrays(std::size_t RangeCount, bool ValidateImages) {
    return InputImages.allocate(InputCounts[1]) &&
           Images.allocate(DescriptorCounts[1]) &&
           ImageLayouts.allocate(InputCounts[1]) &&
           (ValidateImages || DecodedImages.allocate(InputCounts[1])) &&
           ImageContexts.allocate(InputCounts[1]) &&
           (!ValidateImages || ImageGuards.allocate(InputCounts[1])) &&
           ImageBindings.allocate(RangeCount) &&
           InputSamplers.allocate(InputCounts[2]) &&
           Samplers.allocate(DescriptorCounts[2]) &&
           SamplerBindings.allocate(RangeCount);
  }

  void reset() {
    auto Clear = [](auto &Storage) {
      for (std::size_t I = 0; I < Storage.size(); ++I)
        Storage[I] = {};
    };
    Clear(InputDescriptors);
    Clear(Descriptors);
    Clear(Bindings);
    Clear(AccessContexts);
    Clear(AccessGuards);
    Clear(InputImages);
    Clear(Images);
    Clear(ImageLayouts);
    Clear(ImageContexts);
    Clear(ImageGuards);
    Clear(ImageBindings);
    Clear(InputSamplers);
    Clear(Samplers);
    Clear(SamplerBindings);
  }
};

struct CompilerDispatchWorkspaceDeleter {
  void operator()(CompilerDispatchWorkspace *Storage) const {
    CompilerMemoryLease Charge(std::move(Storage->Charge));
    CompilerMemoryLease ArraysCharge(std::move(Storage->ArraysCharge));
    CompilerMemoryLease HeapsCharge(std::move(Storage->HeapsCharge));
    delete Storage;
  }
};

using CompilerDispatchWorkspaceOwner =
    std::unique_ptr<CompilerDispatchWorkspace,
                    CompilerDispatchWorkspaceDeleter>;

std::int32_t
createCompilerDispatchWorkspace(CompiledShader *Pipeline,
                                const FeMeWarpDispatchWorkspaceDesc &Desc,
                                CompilerDispatchWorkspaceOwner &Storage) {
  auto &Shader = *Pipeline->Storage;
  const auto &Info = Shader.Stage->getResourceInfo();
  const auto *Callbacks = Shader.Charge.callbacks();
  if (!Callbacks || Shader.Stage->getStage() != feme::ShaderStage::Compute ||
      Info.RootConstantSize || Shader.UsesNativeImageOrSamplerHeap ||
      Info.BoundRanges.size() > UINT32_MAX) {
    llvm::errs() << "FeMe WARP compiler: invalid prepared dispatch pipeline\n";
    return InvalidArgument;
  }
  auto Add = [](std::size_t &Bytes, std::size_t Count, std::size_t Element) {
    if (Count > (std::numeric_limits<std::size_t>::max() - Bytes) / Element)
      return false;
    Bytes += Count * Element;
    return true;
  };
  std::size_t Bytes = sizeof(CompilerDispatchWorkspace);
  if (!Add(Bytes, Info.BoundRanges.size(), sizeof(std::uint32_t))) {
    llvm::errs() << "FeMe WARP compiler: dispatch workspace extent overflow\n";
    return InvalidArgument;
  }
  CompilerMemoryLease Charge;
  if (auto Result = Charge.reserve(Callbacks, Bytes)) {
    llvm::errs() << "FeMe WARP compiler: dispatch workspace admission failed\n";
    return Result;
  }
  auto Pending = CompilerDispatchWorkspaceOwner(new (
      std::nothrow) CompilerDispatchWorkspace(std::move(Charge), Pipeline));
  if (!Pending) {
    llvm::errs()
        << "FeMe WARP compiler: dispatch workspace allocation failed\n";
    return OutOfMemory;
  }
  Pending->InputCounts = {Desc.BufferCount, Desc.ImageCount, Desc.SamplerCount};
  if (!Pending->RangeSizes.allocate(Info.BoundRanges.size())) {
    llvm::errs() << "FeMe WARP compiler: range extent allocation failed\n";
    return OutOfMemory;
  }
  if (auto Result = prepareRangeExtents(
          Info, {Desc.RuntimeExtents, Desc.RuntimeExtentCount},
          Pending->RangeSizes, Pending->DescriptorCounts))
    return Result;
  for (auto [Index, Range] : llvm::enumerate(Info.BoundRanges))
    if (Pending->RangeSizes[Index] >
        Pending->InputCounts[static_cast<unsigned>(Range.Class)]) {
      llvm::errs() << "FeMe WARP compiler: insufficient workspace inputs\n";
      return InvalidArgument;
    }
  std::array<std::uint32_t, 3> HeapCounts{Info.ReservedResourceHeapSize,
                                          Info.ReservedImageHeapSize,
                                          Info.ReservedSamplerHeapSize};
  bool HasUnbounded = false;
  for (auto [Index, Range] : llvm::enumerate(Info.BoundRanges)) {
    if (Range.RangeSize != UINT32_MAX)
      continue;
    HasUnbounded = true;
    auto &Count = HeapCounts[static_cast<unsigned>(Range.Class)];
    if (Pending->RangeSizes[Index] > UINT32_MAX - Count) {
      llvm::errs() << "FeMe WARP compiler: CPU dispatch heap extent overflow\n";
      return InvalidArgument;
    }
    Count += Pending->RangeSizes[Index];
  }
  Bytes = 0;
  auto AddStorage = [&](const auto &Storage, std::size_t Count) {
    return Add(Bytes, Count, sizeof(Storage[0]));
  };
  const auto &Inputs = Pending->InputCounts;
  const auto &Totals = Pending->DescriptorCounts;
  auto Ranges = Info.BoundRanges.size();
  if (!AddStorage(Pending->BufferOrder, Inputs[0]) ||
      !AddStorage(Pending->ImageOrder, Inputs[1]) ||
      !AddStorage(Pending->SamplerOrder, Inputs[2]) ||
      !AddStorage(Pending->InputDescriptors, Inputs[0]) ||
      !AddStorage(Pending->Descriptors, Totals[0]) ||
      !AddStorage(Pending->Bindings, Ranges) ||
      !AddStorage(Pending->AccessContexts, Inputs[0]) ||
      !AddStorage(Pending->AccessGuards, Inputs[0]) ||
      !AddStorage(Pending->InputImages, Inputs[1]) ||
      !AddStorage(Pending->Images, Totals[1]) ||
      !AddStorage(Pending->ImageLayouts, Inputs[1]) ||
      !AddStorage(Pending->ImageContexts, Inputs[1]) ||
      !AddStorage(Pending->ImageGuards, Inputs[1]) ||
      !AddStorage(Pending->ImageBindings, Ranges) ||
      !AddStorage(Pending->InputSamplers, Inputs[2]) ||
      !AddStorage(Pending->Samplers, Totals[2]) ||
      !AddStorage(Pending->SamplerBindings, Ranges)) {
    llvm::errs() << "FeMe WARP compiler: dispatch array extent overflow\n";
    return InvalidArgument;
  }
  if (Bytes)
    if (auto Result = Pending->ArraysCharge.reserve(Callbacks, Bytes)) {
      llvm::errs()
          << "FeMe WARP compiler: dispatch workspace admission failed\n";
      return Result;
    }
  if (!Pending->allocateOrders() ||
      !Pending->allocateBufferArrays(Ranges, true) ||
      !Pending->allocateImageArrays(Ranges, true)) {
    llvm::errs() << "FeMe WARP compiler: dispatch array allocation failed\n";
    return OutOfMemory;
  }
  auto PreparedRangeCount = HasUnbounded ? Ranges : 0;
  Bytes = 0;
  if (!AddStorage(Pending->BufferHeap, HeapCounts[0]) ||
      !AddStorage(Pending->ImageHeap, HeapCounts[1]) ||
      !AddStorage(Pending->SamplerHeap, HeapCounts[2]) ||
      !AddStorage(Pending->PreparedRanges, PreparedRangeCount)) {
    llvm::errs() << "FeMe WARP compiler: CPU dispatch heap byte overflow\n";
    return InvalidArgument;
  }
  if (Bytes)
    if (auto Result = Pending->HeapsCharge.reserve(Callbacks, Bytes)) {
      llvm::errs()
          << "FeMe WARP compiler: CPU dispatch heap admission failed\n";
      return Result;
    }
  if (!Pending->BufferHeap.allocate(HeapCounts[0]) ||
      !Pending->ImageHeap.allocate(HeapCounts[1]) ||
      !Pending->SamplerHeap.allocate(HeapCounts[2]) ||
      !Pending->PreparedRanges.allocate(PreparedRangeCount)) {
    llvm::errs() << "FeMe WARP compiler: CPU dispatch heap allocation failed\n";
    return OutOfMemory;
  }
  Storage = std::move(Pending);
  return 0;
}

struct VertexPipeline {
  CompilerMemoryLease Charge;
  llvm::IntrusiveRefCntPtr<SharedShader> Storage;
  feme::graphics::GraphicsPipeline Pipeline;
  VertexPipeline(CompilerMemoryLease &&Charge, SharedShader *Storage,
                 feme::graphics::PrimitiveTopology Topology,
                 const feme::graphics::RasterState &Raster)
      : Charge(std::move(Charge)), Storage(Storage),
        Pipeline(Storage->Stage, nullptr, Topology, Raster,
                 feme::graphics::DepthState{},
                 feme::graphics::BlendMode::Replace, 1,
                 std::vector<feme::graphics::AttachmentFormat>{}) {}
};

std::int32_t report(llvm::Error Error) {
  llvm::logAllUnhandledErrors(std::move(Error), llvm::errs(),
                              "FeMe WARP shader compiler: ");
  return CompileFailure;
}

std::int32_t
compileStage(feme::Context &Context, feme::Module Module,
             feme::ShaderStage Stage, void **Compiled,
             FeMeWarpCompiledShaderInfo *Info,
             feme::cpu::COFFMemoryManagerFactory CreateMemoryManager,
             feme::cpu::COFFObjectLoadedCallback NotifyLoaded,
             feme::cpu::COFFSymbolLookup LookupSymbol) {
  if ((Info->Memory && (CreateMemoryManager || NotifyLoaded || LookupSymbol)) ||
      ((NotifyLoaded || LookupSymbol) && !CreateMemoryManager)) {
    llvm::errs()
        << "FeMe WARP compiler: alternate linker cannot bypass admission\n";
    return InvalidArgument;
  }
  bool EmitUnwindTables = bool(CreateMemoryManager);
  llvm::ModuleAnalysisManager Analyses;
  feme::dxil::OpRaisingPass().run(Module.getLLVMModule(), Analyses);
  feme::dxil::MetadataRaisingPass().run(Module.getLLVMModule(), Analyses);
  feme::dxil::ShaderBindingRequirements Bindings;
  if (Stage == feme::ShaderStage::Compute) {
    const llvm::Function *Entry = nullptr;
    for (const auto &F : Module.getLLVMModule())
      if (feme::getShaderStage(F) == Stage) {
        if (Entry) {
          llvm::errs()
              << "FeMe WARP shader compiler: ambiguous compute entry\n";
          return CompileFailure;
        }
        Entry = &F;
      }
    if (!Entry) {
      llvm::errs() << "FeMe WARP shader compiler: missing compute entry\n";
      return CompileFailure;
    }
    auto Requirements = feme::dxil::getShaderBindingRequirements(*Entry);
    if (!Requirements)
      return report(Requirements.takeError());
    Bindings = std::move(*Requirements);
    // DXC encodes unsized arrays as zero; root coverage uses UINT32_MAX.
    for (auto &Binding : Bindings)
      if (!Binding.Count)
        Binding.Count = UINT32_MAX;
  }
  bool NativeImageHeap = false;
  for (const auto &F : Module.getLLVMModule())
    if (F.getIntrinsicID() == llvm::Intrinsic::dx_resource_handlefromheap)
      if (auto *Ty = llvm::dyn_cast<llvm::TargetExtType>(F.getReturnType()))
        if (Ty->getName() == "dx.Texture" || Ty->getName() == "dx.MSTexture" ||
            Ty->getName() == "dx.Sampler")
          NativeImageHeap |= !F.use_empty();
  feme::cpu::StageCompileOptions Options;
  Options.Stage = Stage;
  Options.WaveSize = 4;
  Options.PromoteInferredRootConstants = false;
  bool RuntimeBindings = llvm::any_of(Bindings, [](const auto &Binding) {
    return !Binding.Count || Binding.Count == UINT32_MAX;
  });
  if (auto *Flag = llvm::mdconst::dyn_extract_or_null<llvm::ConstantInt>(
          Module.getLLVMModule().getModuleFlag("feme.cpu.unbounded_bindings"));
      Flag && !Flag->isZero() && !RuntimeBindings)
    return report(llvm::createStringError(
        llvm::inconvertibleErrorCode(),
        "native runtime opt-in requires an unbounded compute declaration"));
  if (RuntimeBindings &&
      !Module.getLLVMModule().getModuleFlag("feme.cpu.unbounded_bindings"))
    Module.getLLVMModule().addModuleFlag(llvm::Module::Warning,
                                         "feme.cpu.unbounded_bindings", 1);
  if (Stage == feme::ShaderStage::Compute)
    Module.getLLVMModule().addModuleFlag(llvm::Module::Warning,
                                         "feme.cpu.cooperative_execution", 1);
  constexpr auto Maximum = std::numeric_limits<std::uint64_t>::max();
  std::uint64_t Bytes = sizeof(SharedShader) + sizeof(feme::cpu::CompiledStage);
  auto AddBytes = [&](std::uint64_t Count, std::uint64_t ElementSize = 1) {
    if (Count > Maximum / ElementSize || Count * ElementSize > Maximum - Bytes)
      return false;
    Bytes += Count * ElementSize;
    return true;
  };
  if (!AddBytes(Bindings.capacity(), sizeof(Bindings[0]))) {
    llvm::errs() << "FeMe WARP compiler: binding capacity overflow\n";
    return OutOfMemory;
  }
  for (const auto &Binding : Bindings)
    if (!AddBytes(Binding.Function.capacity()) || !AddBytes(1)) {
      llvm::errs() << "FeMe WARP compiler: binding name capacity overflow\n";
      return OutOfMemory;
    }
  CompilerMemoryLease Charge, WrapperCharge, AllocationStateCharge;
  auto Admitted = Charge.reserve(Info->Memory, Bytes);
  if (!Admitted)
    Admitted = WrapperCharge.reserve(Info->Memory, sizeof(CompiledShader));
  if (!Admitted)
    Admitted = AllocationStateCharge.reserve(Info->Memory,
                                             sizeof(StageAllocationState));
  if (Admitted)
    return Admitted;
  llvm::IntrusiveRefCntPtr<SharedShader> Storage(
      new (std::nothrow)
          SharedShader(std::move(Charge), std::move(Bindings),
                       Stage == feme::ShaderStage::Compute, NativeImageHeap));
  if (!Storage) {
    llvm::errs() << "FeMe WARP compiler: shared shader allocation failed\n";
    return OutOfMemory;
  }
  llvm::IntrusiveRefCntPtr<StageAllocationState> Allocations(new (
      std::nothrow) StageAllocationState(std::move(AllocationStateCharge)));
  if (!Allocations) {
    llvm::errs() << "FeMe WARP compiler: stage allocation state failed\n";
    return OutOfMemory;
  }
  if (Info->Memory)
    CreateMemoryManager =
        [Allocations]() -> std::unique_ptr<llvm::RTDyldMemoryManager> {
      CompilerMemoryLease Charge;
      auto Result = Charge.reserve(Allocations->Charge.callbacks(),
                                   sizeof(StageMemoryManager));
      if (Result) {
        llvm::errs() << "FeMe WARP compiler: JIT manager admission failed\n";
        Allocations->recordJITFailure(Result);
        return nullptr;
      }
      auto Manager = std::unique_ptr<StageMemoryManager>(new (
          std::nothrow) StageMemoryManager(std::move(Charge), Allocations));
      if (!Manager) {
        llvm::errs() << "FeMe WARP compiler: JIT manager allocation failed\n";
        Allocations->recordJITFailure(OutOfMemory);
      }
      return Manager;
    };
  auto Result = feme::cpu::CompiledStage::create(
      Context, std::move(Module), Options, std::move(CreateMemoryManager),
      EmitUnwindTables, std::move(NotifyLoaded), std::move(LookupSymbol));
  if (!Result) {
    auto Reported = report(Result.takeError());
    auto Failure = Allocations->JITFailure.load();
    return Failure ? Failure : Reported;
  }
  if (auto Failure = Allocations->JITFailure.load())
    return Failure;
  if (!(*Result)->EntryFn) {
    llvm::errs() << "FeMe WARP shader compiler: missing native entry point\n";
    return CompileFailure;
  }
  Bytes = 0;
  const auto &Native = **Result;
  const auto &Resources = Native.getResourceInfo();
  if (!AddBytes(Resources.EntryName.capacity()) || !AddBytes(1) ||
      !AddBytes(Resources.StaticHeapIndices.capacity(),
                sizeof(std::uint32_t)) ||
      !AddBytes(Resources.BoundRanges.capacity(),
                sizeof(feme::cpu::BoundResourceRange)) ||
      !AddBytes(Native.Signature.capacity()) ||
      (Native.ReferenceInvocationMutex &&
       !AddBytes(sizeof(*Native.ReferenceInvocationMutex)))) {
    llvm::errs() << "FeMe WARP compiler: native reflection capacity overflow\n";
    return OutOfMemory;
  }
  Admitted = Storage->ReflectionCharge.reserve(Info->Memory, Bytes);
  if (Admitted) {
    llvm::errs() << "FeMe WARP compiler: native reflection admission failed\n";
    return Admitted;
  }
  std::shared_ptr<feme::cpu::CompiledStage> Owned;
  Admitted = feme::warp::shareStage(std::move(*Result), Info->Memory, Owned);
  if (Admitted)
    return Admitted;
  Storage->Stage = std::move(Owned);
  auto *Object = new (std::nothrow)
      CompiledShader(std::move(WrapperCharge), Storage.get());
  if (!Object) {
    llvm::errs()
        << "FeMe WARP shader compiler: native wrapper allocation failed\n";
    return OutOfMemory;
  }
  Object->Retain();
  FeMeWarpCompiledShaderInfo Output;
  Output.ArtifactVersion = feme::cpu::ArtifactAbiVersion;
  Output.Stage = static_cast<std::uint32_t>(Storage->Stage->getStage());
  Output.WaveSize = Storage->Stage->getWaveSize();
  Output.HasNativeEntry = 1;
  if (Storage->Stage->getStage() == feme::ShaderStage::Compute) {
    auto GroupSize = Storage->Stage->getGroupSize();
    for (unsigned I = 0; I != 3; ++I)
      Output.GroupSize[I] = GroupSize[I];
  }
  *Info = Output;
  *Compiled = Object;
  return 0;
}
} // namespace

const char *FeMeWarpCompilerRevision() {
#ifdef LLVM_REVISION
  return LLVM_REVISION;
#else
  llvm::errs() << "FeMe WARP compiler: build revision unavailable\n";
  return nullptr;
#endif
}

std::int32_t FeMeWarpPackUAVClear(std::uint32_t Format,
                                  std::uint32_t FloatValues, const void *Values,
                                  std::uint8_t *Texel,
                                  std::uint32_t *TexelSize) {
  if (TexelSize)
    *TexelSize = 0;
  auto Typed = typedBufferFormat(Format);
  std::uint32_t Size = typedBufferElementSize(Typed);
  if (!Values || !Texel || !TexelSize || FloatValues > 1 || !Size ||
      (FloatValues && feme::cpu::isIntegerResourceFormat(Typed))) {
    llvm::errs() << "FeMe WARP UAV clear: invalid arguments or typed format\n";
    return InvalidArgument;
  }
  std::array<std::uint8_t, 16> Packed{};
  if (FloatValues) {
    std::array<float, 4> Input;
    std::memcpy(Input.data(), Values, sizeof(Input));
    std::array<double, 4> Color;
    const bool Normalized = Typed == feme::cpu::ResourceFormat::R8_UNORM ||
                            Typed == feme::cpu::ResourceFormat::R8G8B8A8_UNORM;
    for (std::uint32_t I = 0; I < Color.size(); ++I)
      Color[I] = Normalized && std::isnan(Input[I]) ? 0.0 : Input[I];
    if (auto Error = feme::graphics::packClearColor(
            Typed, Color, llvm::MutableArrayRef(Packed).take_front(Size))) {
      llvm::logAllUnhandledErrors(std::move(Error), llvm::errs(),
                                  "FeMe WARP UAV clear: ");
      return InvalidArgument;
    }
  } else {
    std::uint32_t ChannelBytes = 4;
    switch (Typed) {
    case feme::cpu::ResourceFormat::R8_UNORM:
    case feme::cpu::ResourceFormat::R8_UINT:
    case feme::cpu::ResourceFormat::R8_SINT:
    case feme::cpu::ResourceFormat::R8G8_UINT:
    case feme::cpu::ResourceFormat::R8G8_SINT:
    case feme::cpu::ResourceFormat::R8G8B8A8_UNORM:
    case feme::cpu::ResourceFormat::R8G8B8A8_UINT:
    case feme::cpu::ResourceFormat::R8G8B8A8_SINT:
      ChannelBytes = 1;
      break;
    case feme::cpu::ResourceFormat::R16_FLOAT:
    case feme::cpu::ResourceFormat::R16_UINT:
    case feme::cpu::ResourceFormat::R16_SINT:
    case feme::cpu::ResourceFormat::R16G16_UINT:
    case feme::cpu::ResourceFormat::R16G16_SINT:
    case feme::cpu::ResourceFormat::R16G16_FLOAT:
    case feme::cpu::ResourceFormat::R16G16B16A16_FLOAT:
    case feme::cpu::ResourceFormat::R16G16B16A16_UINT:
    case feme::cpu::ResourceFormat::R16G16B16A16_SINT:
      ChannelBytes = 2;
      break;
    default:
      break;
    }
    for (std::uint32_t I = 0; I < Size / ChannelBytes; ++I)
      std::memcpy(Packed.data() + I * ChannelBytes,
                  static_cast<const std::uint8_t *>(Values) +
                      I * sizeof(std::uint32_t),
                  ChannelBytes);
  }
  std::copy(Packed.begin(), Packed.end(), Texel);
  *TexelSize = Size;
  return 0;
}

std::int32_t
feme::warp::compileRawDXBC(const std::uint32_t *Tokens, std::uint32_t Count,
                           void **Compiled, FeMeWarpCompiledShaderInfo *Info,
                           cpu::COFFMemoryManagerFactory CreateMemoryManager,
                           cpu::COFFObjectLoadedCallback NotifyLoaded,
                           cpu::COFFSymbolLookup LookupSymbol) {
  if (Compiled)
    *Compiled = nullptr;
  if (!Tokens || !Compiled || !Info || Info->Size != sizeof(*Info) ||
      Info->BridgeVersion != FeMeWarpCompilerBridgeVersion || Count < 2 ||
      Count > 4 * 1024 * 1024 || Tokens[1] != Count) {
    llvm::errs() << "FeMe WARP shader compiler: invalid token buffer or ABI\n";
    return InvalidArgument;
  }
  auto Major = (Tokens[0] >> 4) & 0xf;
  if (Major != 4 && Major != 5) {
    llvm::errs() << "FeMe WARP shader compiler: expected legacy DXBC tokens\n";
    return InvalidArgument;
  }
  feme::ShaderStage Stage;
  switch (Tokens[0] >> 16) {
  case 0:
    Stage = feme::ShaderStage::Fragment;
    break;
  case 1:
    Stage = feme::ShaderStage::Vertex;
    break;
  case 2:
    Stage = feme::ShaderStage::Geometry;
    break;
  case 3:
    Stage = feme::ShaderStage::Hull;
    break;
  case 4:
    Stage = feme::ShaderStage::Domain;
    break;
  case 5:
    Stage = feme::ShaderStage::Compute;
    break;
  default:
    llvm::errs() << "FeMe WARP shader compiler: unsupported DXBC stage\n";
    return InvalidArgument;
  }
  feme::Context Context;
  Context.getMLIRContext().getOrLoadDialect<feme::dxsa::DXSADialect>();
  llvm::SourceMgr Source;
  Source.AddNewSourceBuffer(
      llvm::MemoryBuffer::getMemBuffer(
          llvm::StringRef(reinterpret_cast<const char *>(Tokens),
                          static_cast<std::size_t>(Count) * sizeof(*Tokens)),
          "WARP DDI shader", false),
      llvm::SMLoc());
  auto Parsed = feme::dxsa::deserialize(Source, &Context.getMLIRContext());
  if (!Parsed) {
    llvm::errs() << "FeMe WARP shader compiler: token deserialization failed\n";
    return CompileFailure;
  }
  feme::dxsa::DXSAToLLVMIRTranslator Translator;
  auto Module =
      Translator.translate(feme::Module::fromMLIR(std::move(Parsed)), Context);
  if (!Module)
    return report(Module.takeError());
  return compileStage(Context, std::move(*Module), Stage, Compiled, Info,
                      std::move(CreateMemoryManager), std::move(NotifyLoaded),
                      std::move(LookupSymbol));
}

std::int32_t feme::warp::compileDXILProgram(
    const std::uint32_t *Program, std::uint32_t Count, void **Compiled,
    FeMeWarpCompiledShaderInfo *Info,
    cpu::COFFMemoryManagerFactory CreateMemoryManager,
    cpu::COFFObjectLoadedCallback NotifyLoaded,
    cpu::COFFSymbolLookup LookupSymbol) {
  if (Compiled)
    *Compiled = nullptr;
  if (!Program || !Compiled || !Info || Info->Size != sizeof(*Info) ||
      Info->BridgeVersion != FeMeWarpCompilerBridgeVersion || Count < 6 ||
      Count > 4 * 1024 * 1024) {
    llvm::errs() << "FeMe WARP DXIL compiler: invalid program buffer or ABI\n";
    return InvalidArgument;
  }
  llvm::dxbc::ProgramHeader Header;
  std::memcpy(&Header, Program, sizeof(Header));
  constexpr std::size_t BitcodeBase =
      offsetof(llvm::dxbc::ProgramHeader, Bitcode);
  std::size_t Bytes = static_cast<std::size_t>(Count) * sizeof(*Program);
  if (Header.Size != Count || Header.getMajorVersion() != 6 ||
      (Header.ShaderKind != 1 && Header.ShaderKind != 5) || Header.Unused ||
      std::memcmp(Header.Bitcode.Magic, "DXIL", 4) ||
      Header.Bitcode.MajorVersion != 1 || Header.Bitcode.Unused ||
      Header.Bitcode.Offset < sizeof(Header.Bitcode) ||
      Header.Bitcode.Offset > Bytes - BitcodeBase || !Header.Bitcode.Size ||
      Header.Bitcode.Size > Bytes - BitcodeBase - Header.Bitcode.Offset) {
    llvm::errs()
        << "FeMe WARP DXIL compiler: invalid supported-stage program header\n";
    return InvalidArgument;
  }
  auto *Data = reinterpret_cast<const char *>(Program) + BitcodeBase +
               Header.Bitcode.Offset;
  feme::Context Context;
  feme::DXILImporter Importer;
  auto Module = Importer.import(
      llvm::MemoryBufferRef(llvm::StringRef(Data, Header.Bitcode.Size),
                            "WARP DDI DXIL program"),
      {}, Context);
  if (!Module)
    return report(Module.takeError());
  auto *Model = Module->getLLVMModule().getNamedMetadata("dx.shaderModel");
  auto *Description =
      Model && Model->getNumOperands() == 1 ? Model->getOperand(0) : nullptr;
  auto *Kind = Description && Description->getNumOperands() == 3
                   ? llvm::dyn_cast<llvm::MDString>(Description->getOperand(0))
                   : nullptr;
  auto *Major = Kind ? llvm::mdconst::dyn_extract<llvm::ConstantInt>(
                           Description->getOperand(1))
                     : nullptr;
  auto *Minor = Kind ? llvm::mdconst::dyn_extract<llvm::ConstantInt>(
                           Description->getOperand(2))
                     : nullptr;
  bool Vertex = Header.ShaderKind == 1;
  if (!Kind || Kind->getString() != (Vertex ? "vs" : "cs") || !Major ||
      !Minor || !Major->getType()->isIntegerTy(32) ||
      !Minor->getType()->isIntegerTy(32) ||
      Major->getZExtValue() != Header.getMajorVersion() ||
      Minor->getZExtValue() != Header.getMinorVersion()) {
    llvm::errs()
        << "FeMe WARP DXIL compiler: program/metadata stage mismatch\n";
    return InvalidArgument;
  }
  return compileStage(Context, std::move(*Module),
                      Vertex ? feme::ShaderStage::Vertex
                             : feme::ShaderStage::Compute,
                      Compiled, Info, std::move(CreateMemoryManager),
                      std::move(NotifyLoaded), std::move(LookupSymbol));
}

const feme::cpu::ExecutableStage &
feme::warp::getExecutableStage(void *Compiled) {
  return *static_cast<CompiledShader *>(Compiled)->Storage->Stage;
}

llvm::ArrayRef<feme::dxil::ShaderBindingRequirement>
feme::warp::getOriginalBindingRequirements(void *Compiled) {
  return static_cast<CompiledShader *>(Compiled)->Storage->Bindings;
}

std::int32_t FeMeWarpCompileRawDXBC(const std::uint32_t *Tokens,
                                    std::uint32_t Count, void **Compiled,
                                    FeMeWarpCompiledShaderInfo *Info) {
  return feme::warp::compileRawDXBC(Tokens, Count, Compiled, Info, {});
}

std::int32_t FeMeWarpCompileDXILProgram(const std::uint32_t *Program,
                                        std::uint32_t Count, void **Compiled,
                                        FeMeWarpCompiledShaderInfo *Info) {
  return feme::warp::compileDXILProgram(Program, Count, Compiled, Info, {});
}

void FeMeWarpDestroyCompiledShader(void *Compiled) {
  if (Compiled)
    static_cast<CompiledShader *>(Compiled)->Release();
}

std::int32_t FeMeWarpCreateVertexPipeline(
    void *Shader, const FeMeWarpVertexPipelineDesc *Desc, void **Pipeline) {
  if (Pipeline)
    *Pipeline = nullptr;
  if (!Shader || !Desc || !Pipeline || Desc->Size != sizeof(*Desc) ||
      Desc->Topology > 2 || Desc->Cull > 2 || Desc->FrontCounterClockwise > 1 ||
      Desc->Wireframe > 1 || Desc->DepthClamp > 1) {
    llvm::errs() << "FeMe WARP compiler: invalid vertex pipeline descriptor\n";
    return InvalidArgument;
  }
  auto *Storage = static_cast<CompiledShader *>(Shader)->Storage.get();
  auto &Stage = Storage->Stage;
  if (Stage->getStage() != feme::ShaderStage::Vertex) {
    llvm::errs() << "FeMe WARP compiler: pipeline requires a vertex stage\n";
    return InvalidArgument;
  }
  using namespace feme::graphics;
  constexpr PrimitiveTopology Topologies[] = {PrimitiveTopology::PointList,
                                              PrimitiveTopology::LineList,
                                              PrimitiveTopology::TriangleList};
  constexpr CullMode Culls[] = {CullMode::None, CullMode::Front,
                                CullMode::Back};
  RasterState Raster;
  Raster.Cull = Culls[Desc->Cull];
  Raster.Front = Desc->FrontCounterClockwise ? FrontFace::CounterClockwise
                                             : FrontFace::Clockwise;
  Raster.Polygon = Desc->Wireframe ? PolygonMode::Line : PolygonMode::Fill;
  Raster.DepthClampEnable = Desc->DepthClamp != 0;
  CompilerMemoryLease Charge;
  auto Admitted =
      Charge.reserve(Storage->Charge.callbacks(), sizeof(VertexPipeline));
  if (Admitted)
    return Admitted;
  auto *Result = new (std::nothrow) VertexPipeline(
      std::move(Charge), Storage, Topologies[Desc->Topology], Raster);
  if (!Result) {
    llvm::errs() << "FeMe WARP compiler: vertex pipeline allocation failed\n";
    return OutOfMemory;
  }
  Result->Pipeline.setSampleMask(Desc->SampleMask);
  *Pipeline = Result;
  return 0;
}

void FeMeWarpDestroyVertexPipeline(void *Pipeline) {
  delete static_cast<VertexPipeline *>(Pipeline);
}

std::int32_t FeMeWarpCreateComputePipeline(void *Shader, void **Pipeline) {
  if (Pipeline)
    *Pipeline = nullptr;
  if (!Shader || !Pipeline) {
    llvm::errs() << "FeMe WARP compiler: missing compute pipeline input\n";
    return InvalidArgument;
  }
  auto *Storage = static_cast<CompiledShader *>(Shader)->Storage.get();
  auto &Stage = Storage->Stage;
  if (Stage->getStage() != feme::ShaderStage::Compute) {
    llvm::errs() << "FeMe WARP compiler: pipeline requires a compute stage\n";
    return InvalidArgument;
  }
  CompilerMemoryLease Charge;
  auto Admitted =
      Charge.reserve(Storage->Charge.callbacks(), sizeof(CompiledShader));
  if (Admitted)
    return Admitted;
  auto Object = std::unique_ptr<CompiledShader>(
      new (std::nothrow) CompiledShader(std::move(Charge), Storage));
  if (!Object) {
    llvm::errs() << "FeMe WARP compiler: compute pipeline allocation failed\n";
    return OutOfMemory;
  }
  if (auto Result = createPipelineGroupShared(*Storage, Object->GroupShared))
    return Result;
  Object->Retain();
  *Pipeline = Object.release();
  return 0;
}

std::int32_t FeMeWarpValidateComputeRootSignature(void *Shader,
                                                  const std::uint8_t *Root,
                                                  std::uint32_t RootSize) {
  if (!Shader || !Root || !RootSize) {
    llvm::errs() << "FeMe WARP root signature: invalid input\n";
    return InvalidArgument;
  }
  auto *Object = static_cast<CompiledShader *>(Shader)->Storage.get();
  if (Object->Stage->getStage() != feme::ShaderStage::Compute ||
      !Object->HasBindings) {
    llvm::errs() << "FeMe WARP root signature: missing compute requirements\n";
    return InvalidArgument;
  }
  auto Plan = feme::dxil::RootBindingPlan::read(
      {reinterpret_cast<const char *>(Root), RootSize});
  if (!Plan) {
    llvm::logAllUnhandledErrors(Plan.takeError(), llvm::errs(),
                                "FeMe WARP root signature: ");
    return InvalidArgument;
  }
  if (auto Error = Plan->checkShaderBindings(
          Object->Bindings, llvm::dxbc::ShaderVisibility::All)) {
    llvm::logAllUnhandledErrors(std::move(Error), llvm::errs(),
                                "FeMe WARP root signature: ");
    return InvalidArgument;
  }
  return 0;
}

std::int32_t
FeMeWarpValidateNormalizedComputeRoot(void *Shader,
                                      const FeMeWarpRootSignatureView *Root) {
  std::uint32_t KnownFlags = 0;
#define ROOT_SIGNATURE_FLAG(Value, Name) KnownFlags |= Value;
#include "llvm/BinaryFormat/DXContainerConstants.def"
  if (!Shader || !Root || Root->Size != sizeof(*Root) ||
      (Root->Flags & ~KnownFlags) ||
      (Root->BindingCount && !Root->GetBinding) ||
      (Root->StaticSamplerCount && !Root->GetStaticSampler)) {
    llvm::errs() << "FeMe WARP root signature: invalid normalized input\n";
    return InvalidArgument;
  }
  auto *Object = static_cast<CompiledShader *>(Shader)->Storage.get();
  if (Object->Stage->getStage() != feme::ShaderStage::Compute ||
      !Object->HasBindings) {
    llvm::errs() << "FeMe WARP root signature: missing compute requirements\n";
    return InvalidArgument;
  }
  using namespace feme::dxil;
  struct Projection {
    const FeMeWarpRootSignatureView &Root;
    mutable std::int32_t Result = 0;

    bool binding(std::uint32_t Index, VisibleRootBinding &Output) const {
      if (Result)
        return false;
      FeMeWarpRootBinding Input;
      Result = Root.GetBinding(Root.Context, Index, &Input);
      if (Result > 0)
        Result = InvalidArgument;
      if (Result)
        return false;
      bool Table = Input.Kind == 0;
      std::uint32_t ExpectedNamespace = Input.Kind == 3   ? 1
                                        : Input.Kind == 4 ? 2
                                                          : 3;
      if (Input.Size != sizeof(Input) || Input.Namespace < 1 ||
          Input.Namespace > 4 || Input.Kind > 4 ||
          (!Table &&
           (Input.Count != 1 || Input.Namespace != ExpectedNamespace)) ||
          !Input.Count ||
          (Input.Count != UINT32_MAX &&
           std::uint64_t(Input.Register) + Input.Count >
               (std::uint64_t(1) << 32)) ||
          !llvm::dxbc::isValidShaderVisibility(Input.Visibility)) {
        Result = InvalidArgument;
        return false;
      }
      Output = {{static_cast<llvm::dxil::ResourceClass>(Input.Namespace - 1),
                 Input.Space, Input.Register, Input.Count},
                static_cast<llvm::dxbc::RootParameterType>(Input.Kind),
                static_cast<llvm::dxbc::ShaderVisibility>(Input.Visibility)};
      return true;
    }

    RootStaticSamplerView sampler(std::uint32_t Index) const {
      if (Result)
        return {};
      FeMeWarpRootStaticSampler Input;
      Result = Root.GetStaticSampler(Root.Context, Index, &Input);
      if (Result > 0)
        Result = InvalidArgument;
      if (Result)
        return {};
      if (Input.Size != sizeof(Input) ||
          !llvm::dxbc::isValidShaderVisibility(Input.Visibility) ||
          !llvm::dxbc::isValidSamplerFilter(Input.Filter)) {
        Result = InvalidArgument;
        return {};
      }
      return {Input.Space, Input.Register, Input.Filter,
              static_cast<llvm::dxbc::ShaderVisibility>(Input.Visibility)};
    }
  } State{*Root};
  VisibleRootBinding Checked{};
  for (std::uint32_t I = 0; I < Root->BindingCount; ++I)
    if (!State.binding(I, Checked))
      break;
  for (std::uint32_t I = 0; !State.Result && I < Root->StaticSamplerCount; ++I)
    State.sampler(I);
  RootBindingPlanView View{
      Root->Flags, &State,
      [](const void *Context, RootBindingPlanView::Cursor &Position,
         VisibleRootBinding &Output) {
        const auto &State = *static_cast<const Projection *>(Context);
        if (Position.Binding == State.Root.BindingCount)
          return false;
        return State.binding(static_cast<std::uint32_t>(Position.Binding++),
                             Output);
      },
      Root->StaticSamplerCount,
      [](const void *Context, size_t Index) {
        const auto &State = *static_cast<const Projection *>(Context);
        return State.sampler(static_cast<std::uint32_t>(Index));
      }};
  for (size_t Index = 0; Index < Object->Bindings.size(); ++Index) {
    if (State.Result)
      break;
    const auto &Requirement = Object->Bindings[Index];
    auto Failure = View.checkShaderBinding(
        {Requirement.Class, Requirement.Space, Requirement.Register,
         Requirement.Count, Requirement.RequiredRootFlags,
         Requirement.IsRawBuffer, Requirement.SamplerMode},
        llvm::dxbc::ShaderVisibility::All);
    if (State.Result)
      break;
    if (Failure) {
      llvm::errs() << "FeMe WARP root signature: normalized binding failure="
                   << static_cast<unsigned>(Failure.Kind)
                   << " requirement=" << Index
                   << " class=" << static_cast<unsigned>(Requirement.Class)
                   << " space=" << Requirement.Space
                   << " register=" << Requirement.Register
                   << " count=" << Requirement.Count
                   << " uncovered=" << Failure.Cursor
                   << " filter=" << Failure.Filter
                   << " mode=" << Failure.SamplerMode
                   << " required-flags=" << Requirement.RequiredRootFlags
                   << " flags=" << Root->Flags << "\n";
      return InvalidArgument;
    }
  }
  if (State.Result)
    llvm::errs() << "FeMe WARP root signature: normalized reader failure="
                 << State.Result << "\n";
  return State.Result;
}

std::int32_t FeMeWarpRetainComputePipeline(void *Pipeline, void **Retained) {
  if (Retained)
    *Retained = nullptr;
  if (!Pipeline || !Retained ||
      static_cast<CompiledShader *>(Pipeline)->Storage->Stage->getStage() !=
          feme::ShaderStage::Compute) {
    llvm::errs() << "FeMe WARP compiler: invalid compute retain input\n";
    return InvalidArgument;
  }
  static_cast<CompiledShader *>(Pipeline)->Retain();
  *Retained = Pipeline;
  return 0;
}

std::int32_t
FeMeWarpGetComputeBindingRequirement(void *Shader, std::uint32_t Index,
                                     FeMeWarpBindingRequirement *Requirement) {
  if (!Shader || !Requirement || Requirement->Size != sizeof(*Requirement)) {
    llvm::errs() << "FeMe WARP bindings: invalid input\n";
    return InvalidArgument;
  }
  auto *Object = static_cast<CompiledShader *>(Shader)->Storage.get();
  if (Object->Stage->getStage() != feme::ShaderStage::Compute ||
      !Object->HasBindings) {
    llvm::errs() << "FeMe WARP bindings: missing compute requirements\n";
    return InvalidArgument;
  }
  if (Index >= Object->Bindings.size())
    return 1;
  const auto &Binding = Object->Bindings[Index];
  *Requirement = {sizeof(*Requirement),
                  static_cast<std::uint32_t>(Binding.Class) + 1,
                  Binding.Space,
                  Binding.Register,
                  Binding.Count,
                  Binding.HeapClass,
                  Binding.BufferKind,
                  Binding.BufferKind == 1 ? Binding.RootBufferAlignment : 0,
                  Binding.ImageKind,
                  Binding.SamplerMode.value_or(UINT32_MAX),
                  Binding.ComponentType};
  return 0;
}

std::int32_t FeMeWarpValidateComputeRootBufferAddress(void *Shader,
                                                      std::uint32_t Namespace,
                                                      std::uint32_t Space,
                                                      std::uint32_t Register,
                                                      std::uint64_t Address) {
  if (!Shader || Namespace < 1 || Namespace > 3) {
    llvm::errs() << "FeMe WARP root buffer: invalid input\n";
    return InvalidArgument;
  }
  auto *Object = static_cast<CompiledShader *>(Shader)->Storage.get();
  if (Object->Stage->getStage() != feme::ShaderStage::Compute ||
      !Object->HasBindings || Address % (Namespace == 3 ? 256 : 4)) {
    llvm::errs() << "FeMe WARP root buffer: invalid stage or base alignment\n";
    return InvalidArgument;
  }
  for (const auto &Binding : Object->Bindings) {
    if (static_cast<std::uint32_t>(Binding.Class) + 1 != Namespace ||
        Binding.Space != Space || Register < Binding.Register ||
        std::uint64_t{Register} >=
            std::uint64_t{Binding.Register} + Binding.Count)
      continue;
    std::uint32_t Alignment = Binding.RootBufferAlignment;
    if (!Alignment || (Namespace != 3 && (Alignment % 4 || Alignment > 2048)) ||
        Address % Alignment) {
      llvm::errs() << "FeMe WARP root buffer: incompatible element stride or "
                      "GPUVA alignment\n";
      return InvalidArgument;
    }
  }
  return 0;
}

void FeMeWarpDestroyComputePipeline(void *Pipeline) {
  if (Pipeline)
    static_cast<CompiledShader *>(Pipeline)->Release();
}

std::int32_t FeMeWarpCreateComputeDispatchWorkspace(
    void *Pipeline, const FeMeWarpDispatchWorkspaceDesc *Desc,
    void **Workspace) {
  if (Workspace)
    *Workspace = nullptr;
  if (!Pipeline || !Desc || !Workspace || Desc->Size != sizeof(*Desc) ||
      Desc->Version != FeMeWarpCompilerBridgeVersion ||
      (Desc->RuntimeExtentCount && !Desc->RuntimeExtents)) {
    llvm::errs() << "FeMe WARP compiler: invalid workspace descriptor or ABI\n";
    return InvalidArgument;
  }
  CompilerDispatchWorkspaceOwner Pending;
  if (auto Result = createCompilerDispatchWorkspace(
          static_cast<CompiledShader *>(Pipeline), *Desc, Pending))
    return Result;
  *Workspace = Pending.release();
  return 0;
}

void FeMeWarpDestroyComputeDispatchWorkspace(void *Workspace) {
  if (Workspace)
    CompilerDispatchWorkspaceDeleter{}(
        static_cast<CompilerDispatchWorkspace *>(Workspace));
}

static std::int32_t dispatchCompute(void *Pipeline,
                                    const FeMeWarpDispatchDesc *Desc,
                                    CompilerDispatchWorkspace *Workspace,
                                    bool RequireWorkspace) {
  if (!Pipeline || !Desc || Desc->Size != sizeof(*Desc) ||
      Desc->Version != FeMeWarpCompilerBridgeVersion ||
      (Desc->BufferCount && !Desc->Buffers) ||
      (Desc->ImageCount && !Desc->Images) ||
      (Desc->SamplerCount && !Desc->Samplers) ||
      (Desc->RuntimeExtentCount && !Desc->RuntimeExtents) ||
      (Desc->BufferAccessContext && !Desc->ValidateBufferAccess) ||
      (Desc->ImageAccessContext && !Desc->ValidateImageAccess) ||
      (Desc->ExecutionStateContext && !Desc->ValidateExecutionState) ||
      (Desc->DescriptorBindingContext && !Desc->ValidateDescriptorBinding) ||
      (Desc->ValidateDescriptorBinding &&
       !(Desc->ExecutionFlags & FeMeWarpDispatchCooperativeExecution)) ||
      (Desc->ExecutionFlags & ~FeMeWarpDispatchCooperativeExecution) ||
      (Desc->ExecutionFlags && !Desc->ValidateExecutionState)) {
    llvm::errs() << "FeMe WARP dispatch: invalid descriptor or ABI\n";
    return InvalidArgument;
  }
  auto *PipelineObject = static_cast<CompiledShader *>(Pipeline);
  auto *Object = PipelineObject->Storage.get();
  auto &Stage = *Object->Stage;
  const auto &Info = Stage.getResourceInfo();
  if (Stage.getStage() != feme::ShaderStage::Compute || Info.RootConstantSize ||
      Object->UsesNativeImageOrSamplerHeap) {
    llvm::errs() << "FeMe WARP dispatch: unsupported stage or bindings\n";
    return InvalidArgument;
  }
  const std::array<std::uint32_t, 3> InputCounts{
      Desc->BufferCount, Desc->ImageCount, Desc->SamplerCount};
  if ((Workspace && (Workspace->Pipeline.get() != PipelineObject ||
                     Workspace->InputCounts != InputCounts ||
                     (Desc->ImageCount && !Desc->ValidateImageAccess))) ||
      (!Workspace && RequireWorkspace &&
       (InputCounts != std::array<std::uint32_t, 3>{} ||
        !Info.BoundRanges.empty()))) {
    llvm::errs() << "FeMe WARP dispatch: incompatible prepared workspace\n";
    return InvalidArgument;
  }
  std::unique_lock<std::mutex> WorkspaceLock;
  if (Workspace)
    WorkspaceLock = std::unique_lock<std::mutex>(Workspace->Mutex);
  CompilerDispatchWorkspace LocalWorkspace;
  auto &Storage = Workspace ? *Workspace : LocalWorkspace;
  Storage.reset();
  feme::direct3d::ComputeDispatchPlan Plan;
  Plan.GroupSize = Stage.getGroupSize();
  Plan.GroupCount = {Desc->GroupCount[0], Desc->GroupCount[1],
                     Desc->GroupCount[2]};
  Plan.WaveSize = Stage.getWaveSize();
  bool Empty = false;
  for (auto Count : Plan.GroupCount) {
    if (Count > 65535) {
      llvm::errs() << "FeMe WARP dispatch: group count exceeds D3D12 limit\n";
      return InvalidArgument;
    }
    Empty |= Count == 0;
  }
  if (!Empty)
    if (auto Error = feme::direct3d::validateComputeDispatchPlan(Plan))
      return report(std::move(Error));

  auto &RangeSizes = Storage.RangeSizes;
  if (!Workspace && !RangeSizes.allocate(Info.BoundRanges.size())) {
    llvm::errs() << "FeMe WARP dispatch: range extent allocation failed\n";
    return OutOfMemory;
  }
  std::array<std::uint32_t, 3> DescriptorCounts{};
  if (auto Result = prepareRangeExtents(
          Info, {Desc->RuntimeExtents, Desc->RuntimeExtentCount}, RangeSizes,
          DescriptorCounts))
    return Result;
  if (Workspace && DescriptorCounts != Workspace->DescriptorCounts) {
    llvm::errs() << "FeMe WARP dispatch: changed workspace range totals\n";
    return InvalidArgument;
  }
  for (auto [Index, Range] : llvm::enumerate(Info.BoundRanges))
    if (RangeSizes[Index] > InputCounts[static_cast<unsigned>(Range.Class)]) {
      llvm::errs() << "FeMe WARP dispatch: insufficient range descriptors\n";
      return InvalidArgument;
    }
  if (!Workspace) {
    Storage.InputCounts = InputCounts;
    Storage.DescriptorCounts = DescriptorCounts;
  }

  llvm::ArrayRef<FeMeWarpBufferBinding> BufferInputs(Desc->Buffers,
                                                     Desc->BufferCount);
  llvm::ArrayRef<FeMeWarpImageBinding> ImageInputs(Desc->Images,
                                                   Desc->ImageCount);
  llvm::ArrayRef<FeMeWarpSamplerBinding> SamplerInputs(Desc->Samplers,
                                                       Desc->SamplerCount);
  auto &BufferOrder = Storage.BufferOrder;
  auto &ImageOrder = Storage.ImageOrder;
  auto &SamplerOrder = Storage.SamplerOrder;
  auto BuildOrder = [&](auto Inputs, auto &Order) {
    if (!Workspace && !Order.allocate(Inputs.size())) {
      llvm::errs() << "FeMe WARP dispatch: binding index allocation failed\n";
      return OutOfMemory;
    }
    return buildBindingOrder(Inputs, Order);
  };
  if (auto Result = BuildOrder(BufferInputs, BufferOrder))
    return Result;
  if (auto Result = BuildOrder(ImageInputs, ImageOrder))
    return Result;
  if (auto Result = BuildOrder(SamplerInputs, SamplerOrder))
    return Result;
  auto &InputDescriptors = Storage.InputDescriptors;
  auto &Descriptors = Storage.Descriptors;
  auto &Bindings = Storage.Bindings;
  std::atomic<std::int32_t> AccessFailure{0};
  auto &AccessContexts = Storage.AccessContexts;
  auto &AccessGuards = Storage.AccessGuards;
  if (!Workspace && !Storage.allocateBufferArrays(Info.BoundRanges.size(),
                                                  Desc->ValidateBufferAccess)) {
    llvm::errs() << "FeMe WARP dispatch: buffer binding allocation failed\n";
    return OutOfMemory;
  }
  for (std::uint32_t I = 0; I < Desc->BufferCount; ++I) {
    const auto &Buffer = Desc->Buffers[I];
    auto Format = typedBufferFormat(Buffer.Format);
    auto ElementSize = typedBufferElementSize(Format);
    if ((!Buffer.Data != !Buffer.SizeInBytes) ||
        !FeMeWarpValidComponentMapping(Buffer.Shader4ComponentMapping) ||
        (Buffer.Shader4ComponentMapping != FeMeWarpDefaultComponentMapping &&
         (Buffer.Kind != 2 || Buffer.Namespace != 1)) ||
        (!Buffer.CounterData != !Buffer.CounterSizeInBytes) ||
        (Buffer.CounterData &&
         (Buffer.Kind != 1 || Buffer.Namespace != 2 || !Buffer.Data ||
          Buffer.CounterSizeInBytes != sizeof(std::uint32_t) ||
          reinterpret_cast<std::uintptr_t>(Buffer.CounterData) %
              alignof(std::uint32_t))) ||
        Buffer.Kind > 2 || (Buffer.Namespace < 1 || Buffer.Namespace > 3) ||
        (Buffer.Namespace == 3 && Buffer.Kind != 0) ||
        (Buffer.Kind == 0 && Buffer.Stride) ||
        (Buffer.Kind != 2 && Buffer.Format) ||
        (Buffer.Kind == 2 && (Buffer.Stride || !ElementSize ||
                              Buffer.SizeInBytes % ElementSize)) ||
        (Buffer.Kind == 1 && (!Buffer.Stride || Buffer.Stride % 4 ||
                              Buffer.SizeInBytes % Buffer.Stride))) {
      llvm::errs() << "FeMe WARP dispatch: invalid buffer binding\n";
      return InvalidArgument;
    }
    auto &Descriptor = InputDescriptors[I];
    Descriptor.Data = Buffer.Data;
    Descriptor.SizeInBytes = Buffer.SizeInBytes;
    Descriptor.Kind = static_cast<std::uint32_t>(
        Buffer.Kind == 2   ? feme::cpu::ResourceKind::Typed
        : Buffer.Kind == 1 ? feme::cpu::ResourceKind::Structured
                           : feme::cpu::ResourceKind::Raw);
    Descriptor.Stride = Buffer.Stride;
    Descriptor.Format = static_cast<std::uint32_t>(Format);
    Descriptor.Swizzle = componentSwizzle(Buffer.Shader4ComponentMapping);
    Descriptor.Flags =
        Buffer.Namespace == 2 ? feme::cpu::FEME_DESCRIPTOR_UAV : 0;
    if (Buffer.Namespace == 2 && Buffer.Kind == 2)
      Descriptor.Flags |= feme::cpu::FEME_DESCRIPTOR_SATURATE_INTEGER_STORES;
    Descriptor.Counter = Buffer.CounterData;
    if (Descriptor.Counter)
      Descriptor.Flags |= feme::cpu::FEME_DESCRIPTOR_HAS_COUNTER;
    if (Desc->ValidateBufferAccess) {
      AccessContexts[I] = {Desc, I, &AccessFailure};
      AccessGuards[I] = {validateBufferAccess, recordBufferAccessFailure,
                         &AccessContexts[I]};
      Descriptor.AccessGuard = &AccessGuards[I];
    }
  }
  auto &InputImages = Storage.InputImages;
  auto &Images = Storage.Images;
  auto &ImageLayouts = Storage.ImageLayouts;
  auto &DecodedImages = Storage.DecodedImages;
  auto &ImageContexts = Storage.ImageContexts;
  auto &ImageGuards = Storage.ImageGuards;
  auto &ImageBindings = Storage.ImageBindings;
  auto &InputSamplers = Storage.InputSamplers;
  auto &Samplers = Storage.Samplers;
  auto &SamplerBindings = Storage.SamplerBindings;
  if (!Workspace && !Storage.allocateImageArrays(Info.BoundRanges.size(),
                                                 Desc->ValidateImageAccess)) {
    llvm::errs()
        << "FeMe WARP dispatch: image/sampler binding allocation failed\n";
    return OutOfMemory;
  }
  for (unsigned I = 0; I < Desc->ImageCount; ++I) {
    if (!prepareImage(Desc->Images[I], InputImages[I], ImageLayouts[I])) {
      llvm::errs() << "FeMe WARP dispatch: invalid image binding\n";
      return InvalidArgument;
    }
    auto &Image = InputImages[I];
    auto &Access = ImageContexts[I];
    Access.Dispatch = Desc;
    Access.Index = I;
    Access.Failure = &AccessFailure;
    Access.Original = Image;
    auto Format = static_cast<feme::cpu::ResourceFormat>(Image.Format);
    if (Image.Data && feme::cpu::isBCFormat(Format)) {
      if (Desc->ValidateImageAccess) {
        if (!prepareBCReadLayout(Access, Image)) {
          llvm::errs() << "FeMe WARP dispatch: BC decoded layout overflow\n";
          return InvalidArgument;
        }
        ImageGuards[I].Read = readBCImageTexel;
      } else {
        auto &Decoded = DecodedImages[I];
        bool Allocated = feme::image::decodeBCImageForSampling(
            Image, Decoded, feme::image::BC3AlphaRounding::Nearest,
            feme::image::BCColorInterpolation::Fixed8,
            feme::image::BC45Precision::Normalized16);
        if (!Allocated) {
          llvm::errs() << "FeMe WARP dispatch: BC decode allocation failed\n";
          return OutOfMemory;
        }
        Image.Data = Decoded.Texels.get();
        Image.SizeInBytes = Decoded.SizeInBytes;
        Image.Format = static_cast<std::uint32_t>(
            feme::image::bcSamplingTarget(
                Format, feme::image::BC45Precision::Normalized16)
                .Format);
        Image.MipLayouts = Decoded.MipLayouts.data();
        Image.BorderComponentMask =
            feme::image::compressedFormatBorderComponentMask(Format);
      }
    }
    if (Desc->ValidateImageAccess) {
      ImageGuards[I].Access = {validateImageAccess, recordImageAccessFailure,
                               &Access};
      Image.AccessGuard = &ImageGuards[I].Access;
    }
  }
  for (unsigned I = 0; I < Desc->SamplerCount; ++I)
    if (!prepareSampler(Desc->Samplers[I], InputSamplers[I])) {
      llvm::errs() << "FeMe WARP dispatch: invalid sampler binding\n";
      return InvalidArgument;
    }
  std::uint32_t BindingCount = 0, ImageBindingCount = 0,
                SamplerBindingCount = 0;
  if (!bindRanges(Info, feme::cpu::BoundResourceClass::Buffer, RangeSizes,
                  BufferInputs, BufferOrder, InputDescriptors, Descriptors,
                  Bindings, BindingCount) ||
      !bindRanges(Info, feme::cpu::BoundResourceClass::Image, RangeSizes,
                  ImageInputs, ImageOrder, InputImages, Images, ImageBindings,
                  ImageBindingCount) ||
      !bindRanges(Info, feme::cpu::BoundResourceClass::Sampler, RangeSizes,
                  SamplerInputs, SamplerOrder, InputSamplers, Samplers,
                  SamplerBindings, SamplerBindingCount))
    return InvalidArgument;
  llvm::ArrayRef<feme::cpu::BoundResourceBinding> Bound(Bindings.data(),
                                                        BindingCount);
  if (auto Error = feme::cpu::validateBoundResourceBindings(Info, Bound))
    return report(std::move(Error));
  llvm::ArrayRef<feme::cpu::BoundImageBinding> BoundImages(ImageBindings.data(),
                                                           ImageBindingCount);
  if (auto Error = feme::cpu::validateBoundImageBindings(Info, BoundImages))
    return report(std::move(Error));
  for (auto Index : Info.StaticHeapIndices)
    if (Index >= Info.ReservedResourceHeapSize) {
      llvm::errs()
          << "FeMe WARP dispatch: dynamic descriptor heap unsupported\n";
      return InvalidArgument;
    }
  if (Empty)
    return 0;

  const auto &Shared = Stage.GroupSharedReqs;
  std::size_t Bytes = 0, Space = 0;
  if (auto Result = sharedMemoryExtent(Shared, Bytes, Space))
    return Result;
  std::unique_ptr<std::uint8_t[]> Allocation;
  void *Memory = nullptr;
  auto *OwnedShared = PipelineObject->GroupShared.get();
  if (OwnedShared)
    Memory = OwnedShared->Memory;
  else if (Space) {
    if (Object->Charge.callbacks()) {
      llvm::errs()
          << "FeMe WARP dispatch: missing pipeline groupshared storage\n";
      return InvalidArgument;
    }
    Allocation.reset(new (std::nothrow) std::uint8_t[Space]);
    if (!Allocation) {
      llvm::errs() << "FeMe WARP dispatch: shared-memory allocation failed\n";
      return OutOfMemory;
    }
    Memory = Allocation.get();
    if (!std::align(static_cast<std::size_t>(Shared.Alignment), Bytes, Memory,
                    Space)) {
      llvm::errs() << "FeMe WARP dispatch: shared-memory alignment failed\n";
      return InvalidArgument;
    }
  }
  feme::cpu::DispatchResources Resources;
  Resources.BoundResources = Bound;
  Resources.BoundImages = BoundImages;
  Resources.BoundSamplers = {SamplerBindings.data(), SamplerBindingCount};
  struct ExecutionContext {
    const FeMeWarpDispatchDesc *Desc;
    std::atomic<std::int32_t> *Failure;
    const feme::cpu::ResourceInfoView *Info;
    llvm::ArrayRef<feme::cpu::PreparedBoundResourceRange> Extents;
    llvm::ArrayRef<std::uint32_t> Sizes;
    std::array<llvm::ArrayRef<std::uint32_t>, 3> Orders;
  } Execution{Desc,
              &AccessFailure,
              &Info,
              {},
              {RangeSizes.data(), RangeSizes.size()},
              {{{BufferOrder.data(), BufferOrder.size()},
                {ImageOrder.data(), ImageOrder.size()},
                {SamplerOrder.data(), SamplerOrder.size()}}}};
  feme::cpu::FemeExecutionGuard Guard{};
  Guard.Context = &Execution;
  Guard.Validate = [](void *Context) -> std::int32_t {
    auto &State = *static_cast<ExecutionContext *>(Context);
    if (auto Result = State.Failure->load())
      return Result;
    auto Result =
        State.Desc->ValidateExecutionState(State.Desc->ExecutionStateContext);
    return Result > 0 ? Unexpected : Result;
  };
  Guard.RecordFailure = [](void *Context, std::int32_t Result) {
    auto &State = *static_cast<ExecutionContext *>(Context);
    std::int32_t Expected = 0;
    if (State.Failure->compare_exchange_strong(Expected, Result))
      llvm::errs() << "FeMe WARP dispatch: cooperative execution canceled: "
                   << Result << '\n';
  };
  if (Desc->ExecutionFlags & FeMeWarpDispatchCooperativeExecution)
    Resources.ExecutionGuard = &Guard;
  feme::cpu::DispatchStorage Heaps;
  if (Workspace)
    Heaps = {{Storage.BufferHeap.data(), Storage.BufferHeap.size()},
             {Storage.ImageHeap.data(), Storage.ImageHeap.size()},
             {Storage.SamplerHeap.data(), Storage.SamplerHeap.size()},
             {Storage.PreparedRanges.data(), Storage.PreparedRanges.size()}};
  auto Prepared = RequireWorkspace
                      ? feme::cpu::PreparedDispatch::createBorrowedChecked(
                            Info, Resources, Plan.GroupCount, Heaps)
                      : feme::cpu::PreparedDispatch::createChecked(
                            Info, Resources, Plan.GroupCount);
  if (!Prepared)
    return report(Prepared.takeError());
  Execution.Extents = Prepared->getBoundResourceRanges();
  if (Desc->ValidateDescriptorBinding)
    Guard.ValidateDescriptor = [](void *Context, std::uint32_t Class,
                                  std::uint32_t Index) -> std::int32_t {
      auto &State = *static_cast<ExecutionContext *>(Context);
      if (auto Result = State.Failure->load())
        return Result;
      std::optional<std::uint32_t> Source;
      switch (Class) {
      case 0:
        Source = descriptorSourceIndex(
            *State.Info, State.Extents, State.Sizes, Class, Index,
            llvm::ArrayRef(State.Desc->Buffers, State.Desc->BufferCount),
            State.Orders[0]);
        break;
      case 1:
        Source = descriptorSourceIndex(
            *State.Info, State.Extents, State.Sizes, Class, Index,
            llvm::ArrayRef(State.Desc->Images, State.Desc->ImageCount),
            State.Orders[1]);
        break;
      case 2:
        Source = descriptorSourceIndex(
            *State.Info, State.Extents, State.Sizes, Class, Index,
            llvm::ArrayRef(State.Desc->Samplers, State.Desc->SamplerCount),
            State.Orders[2]);
        break;
      }
      if (!Source)
        return InvalidArgument;
      auto Result = State.Desc->ValidateDescriptorBinding(
          State.Desc->DescriptorBindingContext, Class, *Source);
      return Result > 0 ? Unexpected : Result;
    };
  auto ExecutionStatus = [&] {
    auto Result =
        Desc->ValidateExecutionState
            ? Desc->ValidateExecutionState(Desc->ExecutionStateContext)
            : 0;
    if (Result > 0)
      Result = Unexpected;
    if (Result)
      llvm::errs() << "FeMe WARP dispatch: execution canceled: " << Result
                   << '\n';
    return Result;
  };
  for (std::uint32_t Z = 0; Z < Plan.GroupCount[2]; ++Z)
    for (std::uint32_t Y = 0; Y < Plan.GroupCount[1]; ++Y)
      for (std::uint32_t X = 0; X < Plan.GroupCount[0]; ++X) {
        if (auto Result = ExecutionStatus())
          return Result;
        {
          std::unique_lock<std::mutex> Lock;
          if (OwnedShared)
            Lock = std::unique_lock<std::mutex>(OwnedShared->Mutex);
          if (Bytes)
            std::memset(Memory, 0, Bytes);
          if (auto Error = Stage.invokeGroup(
                  *Prepared, {X, Y, Z},
                  {static_cast<std::uint8_t *>(Memory), Bytes}))
            return report(std::move(Error));
        }
        if (auto Result = AccessFailure.load()) {
          llvm::errs()
              << "FeMe WARP dispatch: executed shader validation failed: "
              << Result << '\n';
          return Result;
        }
        if (auto Result = ExecutionStatus())
          return Result;
      }
  return 0;
}

std::int32_t FeMeWarpDispatchCompute(void *Pipeline,
                                     const FeMeWarpDispatchDesc *Desc) {
  return dispatchCompute(Pipeline, Desc, nullptr, false);
}

std::int32_t
FeMeWarpDispatchComputeWithWorkspace(void *Pipeline, void *Workspace,
                                     const FeMeWarpDispatchDesc *Desc) {
  return dispatchCompute(Pipeline, Desc,
                         static_cast<CompilerDispatchWorkspace *>(Workspace),
                         true);
}
