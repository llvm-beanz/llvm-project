//===- WarpShaderRuntime.cpp - Native WARP shader runtime
//----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "WarpShaderRuntime.h"
#include "..\..\utils\windows-adapter-bootstrap\WarpBindingStorage.h"
#include "WarpRayResolver.h"
#include "WarpStageOwnership.h"
#include "WarpThreadPool.h"
#include "feme/Direct3D/ComputePlan.h"
#include "feme/Graphics/Executor.h"
#include "feme/Graphics/ImageFixture.h"
#include "feme/Graphics/Pipeline.h"
#include "feme/Graphics/PreparedDraw.h"
#include "feme/Graphics/StageStorage.h"
#include "feme/Image/BCSamplingBridge.h"
#include "feme/Image/BlockGeometry.h"
#include "feme/Image/ViewMaterialization.h"
#include "feme/RayTracing/Executor.h"
#include "feme/Transforms/DXIL/NodeRaising.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <deque>
#include <limits>
#include <new>
#include <optional>
#include <tuple>
#include <type_traits>

#include <Windows.h>
#include <dxgiformat.h>

using namespace feme::warp;

namespace {
constexpr std::int32_t InvalidArgument = static_cast<std::int32_t>(0x80070057u);
constexpr std::int32_t CompileFailure = static_cast<std::int32_t>(0x80004005u);
constexpr std::int32_t OutOfMemory = static_cast<std::int32_t>(0x8007000eu);
constexpr std::int32_t Unexpected = static_cast<std::int32_t>(0x8000ffffu);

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
                 std::vector<feme::graphics::AttachmentFormat>{},
                 feme::graphics::StencilState{},
                 std::vector<feme::graphics::BlendState>{}) {}
};

struct BufferAccessContext {
  enum : std::uint8_t { Unchecked, Partial, Whole };
  const FeMeWarpDispatchDesc *Dispatch = nullptr;
  std::uint32_t Index = 0;
  std::atomic<std::int32_t> *Failure = nullptr;
  // The binding's byte extent. Once the UMD accepts all of it for this
  // dispatch, every in-bounds data access is accepted too: a buffer is one
  // subresource, so its state checks don't depend on the offset.
  std::uint64_t SizeInBytes = 0;
  std::atomic<std::uint8_t> Coverage{Unchecked};

  BufferAccessContext() = default;
  BufferAccessContext(const FeMeWarpDispatchDesc *Dispatch, std::uint32_t Index,
                      std::atomic<std::int32_t> *Failure,
                      std::uint64_t SizeInBytes)
      : Dispatch(Dispatch), Index(Index), Failure(Failure),
        SizeInBytes(SizeInBytes) {}
  BufferAccessContext(const BufferAccessContext &Other) { *this = Other; }
  BufferAccessContext &operator=(const BufferAccessContext &Other) {
    Dispatch = Other.Dispatch;
    Index = Other.Index;
    Failure = Other.Failure;
    SizeInBytes = Other.SizeInBytes;
    Coverage.store(Other.Coverage.load(std::memory_order_relaxed),
                   std::memory_order_relaxed);
    return *this;
  }
};

std::int32_t validateBufferAccess(void *Context, std::uint64_t Offset,
                                  std::uint64_t Size, std::uint32_t Flags) {
  auto &Access = *static_cast<BufferAccessContext *>(Context);
  const auto &Dispatch = *Access.Dispatch;
  auto Validate = [&](std::uint64_t Offset, std::uint64_t Size) {
    auto Result = Dispatch.ValidateBufferAccess(
        Dispatch.BufferAccessContext, Access.Index, Offset, Size, Flags);
    return Result > 0 ? Unexpected : Result;
  };
  // Counter accesses (flag 1) target a different resource; never cache them.
  bool InBinding = (Dispatch.ExecutionFlags &
                    FeMeWarpDispatchBindingScopedBufferValidation) &&
                   !Flags && Size && Offset <= Access.SizeInBytes &&
                   Size <= Access.SizeInBytes - Offset;
  if (!InBinding)
    return Validate(Offset, Size);
  auto Coverage = Access.Coverage.load(std::memory_order_acquire);
  if (Coverage == BufferAccessContext::Whole) {
    if (Dispatch.ValidateExecutionState)
      if (auto Result =
              Dispatch.ValidateExecutionState(Dispatch.ExecutionStateContext))
        return Result > 0 ? Unexpected : Result;
    return 0;
  }
  if (Coverage == BufferAccessContext::Unchecked &&
      Access.Coverage.compare_exchange_strong(Coverage,
                                              BufferAccessContext::Partial) &&
      !Validate(0, Access.SizeInBytes)) {
    Access.Coverage.store(BufferAccessContext::Whole,
                          std::memory_order_release);
    return 0;
  }
  return Validate(Offset, Size);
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

// X8 formats store B8G8R8A8 texels whose alpha byte is undefined; views read
// alpha as one regardless of the component mapping. Stencil views read the
// combined depth-stencil texel, whose integer decode returns stencil in red,
// while D3D exposes it in green with red and blue absent.
std::uint32_t viewSwizzle(std::uint32_t Format, std::uint32_t Mapping) {
  if (Format == DXGI_FORMAT_B8G8R8X8_UNORM ||
      Format == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB)
    for (unsigned I = 0; I != 4; ++I)
      if (((Mapping >> (I * 3)) & 7) == 3)
        Mapping = (Mapping & ~(7u << (I * 3))) | 5u << (I * 3);
  if (Format == DXGI_FORMAT_X24_TYPELESS_G8_UINT ||
      Format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT) {
    static constexpr std::uint32_t StencilSource[8] = {4, 0, 4, 5, 4, 5, 6, 7};
    std::uint32_t Remapped = Mapping & ~0xfffu;
    for (unsigned I = 0; I != 4; ++I)
      Remapped |= StencilSource[(Mapping >> (I * 3)) & 7] << (I * 3);
    Mapping = Remapped;
  }
  return componentSwizzle(Mapping);
}

static_assert(static_cast<std::uint32_t>(
                  feme::cpu::ResourceFormat::D24_UNORM_S8_UINT) == 33 &&
                  static_cast<std::uint32_t>(
                      feme::cpu::ResourceFormat::R8G8_B8G8_UNORM) == 136 &&
                  static_cast<std::uint32_t>(
                      feme::cpu::ResourceFormat::G8R8_G8B8_UNORM) == 137,
              "FeMeRuntimeCPU.c decodes these ordinals");

feme::cpu::ResourceFormat sampledImageFormat(std::uint32_t Format) {
  using F = feme::cpu::ResourceFormat;
  switch (Format) {
  case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
  case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    return F::D24_UNORM_S8_UINT;
  case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
  case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    return F::D32_FLOAT_S8X24_UINT;
  case DXGI_FORMAT_R8G8_B8G8_UNORM:
    return F::R8G8_B8G8_UNORM;
  case DXGI_FORMAT_G8R8_G8B8_UNORM:
    return F::G8R8_G8B8_UNORM;
  case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    return F::R8G8B8A8_UNORM_SRGB;
  case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
  case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    return F::B8G8R8A8_UNORM_SRGB;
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

bool isNormalizedFormat(feme::cpu::ResourceFormat Format) {
  using F = feme::cpu::ResourceFormat;
  switch (Format) {
  case F::R8_UNORM:
  case F::R8_SNORM:
  case F::R8G8_UNORM:
  case F::R8G8_SNORM:
  case F::R8G8B8A8_UNORM:
  case F::R8G8B8A8_SNORM:
  case F::B8G8R8A8_UNORM:
  case F::A8_UNORM:
  case F::R16_UNORM:
  case F::R16_SNORM:
  case F::R16G16_UNORM:
  case F::R16G16_SNORM:
  case F::R16G16B16A16_UNORM:
  case F::R16G16B16A16_SNORM:
  case F::R10G10B10A2_UNORM:
  case F::R5G6B5_UNORM:
  case F::A1R5G5B5_UNORM:
  case F::A4R4G4B4_UNORM:
  case F::R4G4B4A4_UNORM:
    return true;
  default:
    return false;
  }
}

/// Returns the bit offset and width of the R, G, B and A channels of a typed
/// UAV format whose texel is \p Size bytes; absent channels have width 0.
std::array<std::pair<std::uint32_t, std::uint32_t>, 4>
clearChannelLayout(feme::cpu::ResourceFormat Format, std::uint32_t Size) {
  using F = feme::cpu::ResourceFormat;
  auto Fields = [](std::uint32_t R, std::uint32_t RW, std::uint32_t G,
                   std::uint32_t GW, std::uint32_t B, std::uint32_t BW,
                   std::uint32_t A, std::uint32_t AW) {
    return std::array<std::pair<std::uint32_t, std::uint32_t>, 4>{
        {{R, RW}, {G, GW}, {B, BW}, {A, AW}}};
  };
  switch (Format) {
  case F::R10G10B10A2_UNORM:
  case F::R10G10B10A2_UINT:
    return Fields(0, 10, 10, 10, 20, 10, 30, 2);
  case F::R11G11B10_FLOAT:
    return Fields(0, 11, 11, 11, 22, 10, 0, 0);
  case F::E5B9G9R9_UFLOAT:
    return Fields(0, 9, 9, 9, 18, 9, 27, 5);
  case F::B8G8R8A8_UNORM:
    return Fields(16, 8, 8, 8, 0, 8, 24, 8);
  case F::A8_UNORM:
    return Fields(0, 0, 0, 0, 0, 0, 0, 8);
  case F::R5G6B5_UNORM:
    return Fields(11, 5, 5, 6, 0, 5, 0, 0);
  case F::A1R5G5B5_UNORM:
    return Fields(10, 5, 5, 5, 0, 5, 15, 1);
  case F::A4R4G4B4_UNORM:
    return Fields(8, 4, 4, 4, 0, 4, 12, 4);
  case F::R4G4B4A4_UNORM:
    return Fields(12, 4, 8, 4, 4, 4, 0, 4);
  default:
    break;
  }
  std::uint32_t Width = 32;
  switch (Format) {
  case F::R8_UNORM:
  case F::R8_SNORM:
  case F::R8_UINT:
  case F::R8_SINT:
  case F::R8G8_UNORM:
  case F::R8G8_SNORM:
  case F::R8G8_UINT:
  case F::R8G8_SINT:
  case F::R8G8B8A8_UNORM:
  case F::R8G8B8A8_SNORM:
  case F::R8G8B8A8_UINT:
  case F::R8G8B8A8_SINT:
    Width = 8;
    break;
  case F::R16_FLOAT:
  case F::R16_UNORM:
  case F::R16_SNORM:
  case F::R16_UINT:
  case F::R16_SINT:
  case F::R16G16_FLOAT:
  case F::R16G16_UNORM:
  case F::R16G16_SNORM:
  case F::R16G16_UINT:
  case F::R16G16_SINT:
  case F::R16G16B16A16_FLOAT:
  case F::R16G16B16A16_UNORM:
  case F::R16G16B16A16_SNORM:
  case F::R16G16B16A16_UINT:
  case F::R16G16B16A16_SINT:
    Width = 16;
    break;
  default:
    break;
  }
  std::array<std::pair<std::uint32_t, std::uint32_t>, 4> Layout{};
  for (std::uint32_t I = 0; I < 4 && I < Size * 8 / Width; ++I)
    Layout[I] = {I * Width, Width};
  return Layout;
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
  bool Pair = Format == feme::cpu::ResourceFormat::R8G8_B8G8_UNORM ||
              Format == feme::cpu::ResourceFormat::G8R8_G8B8_UNORM;
  bool SampledOnly = Compressed || Pair ||
                     Image.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                     Image.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                     Image.Format == DXGI_FORMAT_B8G8R8X8_UNORM ||
                     Image.Format == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB ||
                     Image.Format == DXGI_FORMAT_R24_UNORM_X8_TYPELESS ||
                     Image.Format == DXGI_FORMAT_X24_TYPELESS_G8_UINT ||
                     Image.Format == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS ||
                     Image.Format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
  auto ElementSize = SampledOnly ? feme::image::bytesPerBlock(Format)
                                 : typedBufferElementSize(Format);
  auto BlockWidth = feme::image::blockWidth(Format);
  auto Block = feme::image::blockHeight(Format);
  bool Multisample =
      Image.Dimension == FeMeWarpImageDimension::Texture2DMS ||
      Image.Dimension == FeMeWarpImageDimension::Texture2DMSArray;
  if (!Dimension || Image.Namespace < 1 || Image.Namespace > 2 ||
      (SampledOnly && Image.Namespace != 1) ||
      (!Image.Data != !Image.SizeInBytes) || Image.PlaneCount != 1 ||
      !Image.SampleCount || Image.SampleCount > 32 ||
      (Image.SampleCount & (Image.SampleCount - 1)) ||
      (!Multisample && Image.SampleCount != 1) || (Multisample && Compressed) ||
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
  if ((Compressed || Pair) && (Volume || OneDimensional))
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
    std::uint64_t RowBytes =
        ((std::uint64_t(Width) + BlockWidth - 1) / BlockWidth) * ElementSize *
        Image.SampleCount;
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
  if (Image.CenterSamples)
    Descriptor.Flags |= feme::cpu::FEME_IMAGE_CENTER_SAMPLES;
  if (Image.Namespace == 1 && Image.MinLODClamp > 0)
    Descriptor.Flags |=
        std::uint32_t(std::min(Image.MinLODClamp * 256.0f + 0.5f, 65535.0f))
        << feme::cpu::FemeImageMinLodClampShift;
  Descriptor.MipLayouts = Layouts.data();
  Descriptor.MipLayoutCount = Image.MipLevels;
  Descriptor.Swizzle = viewSwizzle(Image.Format, Image.Shader4ComponentMapping);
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
  if (Sampler.Flags & FeMeWarpSamplerUintBorderColor)
    std::memcpy(Descriptor.BorderColor, Sampler.UintBorderColor,
                sizeof(Descriptor.BorderColor));
  else
    std::copy(std::begin(Sampler.BorderColor), std::end(Sampler.BorderColor),
              Descriptor.BorderColor);
  Descriptor.MaxAnisotropy = Sampler.MaxAnisotropy;
  auto Reduction = (Sampler.Filter >> 7) & 3;
  Descriptor.ReductionMode = Reduction > 1 ? Reduction - 1 : 0;
  Descriptor.Flags =
      (Reduction == 1 ? feme::cpu::FEME_SAMPLER_COMPARE_ENABLE : 0) |
      (Sampler.Filter & 0x40 ? feme::cpu::FEME_SAMPLER_ANISOTROPY_ENABLE : 0) |
      (Sampler.Flags & FeMeWarpSamplerNonNormalizedCoordinates
           ? feme::cpu::FEME_SAMPLER_UNNORMALIZED_COORDINATES
           : 0) |
      (Sampler.Flags & FeMeWarpSamplerUintBorderColor
           ? feme::cpu::FEME_SAMPLER_INTEGER_BORDER_COLOR
           : 0);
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
  return std::tuple{Binding.DescriptorHeapEntry, bindingNamespace(Binding),
                    Binding.Space, Binding.Register};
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
                std::uint32_t &BindingCount, bool Unbounded = true) {
  std::uint32_t DescriptorCount = 0;
  for (auto [Index, Range] : llvm::enumerate(Info.BoundRanges)) {
    if (Range.Class != Class || (!Unbounded && Range.RangeSize == UINT32_MAX))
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
          std::tuple{false, Range.Namespace, Range.Space, Range.BaseRegister},
          [&](unsigned Index, const auto &Key) {
            return bindingKey(Inputs[Index]) < Key;
          });
      Position = First - Order.data();
    }
    for (unsigned I = 0; I < Count; ++I) {
      // Like stock, a root argument the application never set reads as a
      // null descriptor instead of failing the dispatch.
      if (Position == Order.size() ||
          bindingKey(Inputs[Order[Position]]) !=
              std::tuple{false, Range.Namespace, Range.Space,
                         Range.BaseRegister + I}) {
        RangeDescriptors[I] = Descriptor{};
        continue;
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
    llvm::ArrayRef<std::uint32_t> Order, std::uint32_t Reserved,
    llvm::ArrayRef<std::uint32_t> HeapSources) {
  // Directly indexed heap slots follow the reserved bound prefix.
  if (HeapIndex >= Reserved && HeapIndex - Reserved < HeapSources.size())
    return HeapSources[HeapIndex - Reserved];
  for (auto [Index, Range] : llvm::enumerate(Info.BoundRanges)) {
    if (static_cast<std::uint32_t>(Range.Class) != Class)
      continue;
    auto Base = Extents.empty() ? Range.HeapBase : Extents[Index].HeapBase;
    if (HeapIndex < Base || HeapIndex - Base >= Sizes[Index])
      continue;
    auto Key = std::tuple{false, Range.Namespace, Range.Space,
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
      // Like stock WARP, an unbound runtime-sized range reads as null
      // descriptors.
      Count = Matched ? Matched->Count : 0;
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

/// Demand-zero pages, so a heap sized by a large runtime range commits only
/// the pages its supplied descriptors touch; zero is the null descriptor.
struct ZeroedHeap {
  void *Data = nullptr;

  ZeroedHeap() = default;
  ZeroedHeap(const ZeroedHeap &) = delete;
  ZeroedHeap &operator=(const ZeroedHeap &) = delete;
  ~ZeroedHeap() { release(); }

  void release() {
    if (Data)
      VirtualFree(Data, 0, MEM_RELEASE);
    Data = nullptr;
  }

  bool allocate(std::size_t Bytes) {
    release();
    if (!Bytes)
      return true;
    Data =
        VirtualAlloc(nullptr, Bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    return Data;
  }
};

/// Lays out one class's physical heap as materializeHeapInto does: finite
/// ranges at their reserved bases from \p Dense (bindRanges' finite-only
/// output), then the dynamic heap, then each runtime-sized range. A runtime
/// range writes only the inputs supplied for it; its other slots stay null.
template <typename Descriptor, typename Input>
std::int32_t layoutSparseHeap(
    feme::cpu::ResourceInfoView Info, feme::cpu::BoundResourceClass Class,
    std::uint32_t Reserved,
    const FeMeWarpBindingStorage<std::uint32_t> &RangeSizes,
    llvm::ArrayRef<Input> Inputs,
    const FeMeWarpBindingStorage<std::uint32_t> &Order,
    const FeMeWarpBindingStorage<Descriptor> &InputDescriptors,
    const FeMeWarpBindingStorage<Descriptor> &Dense,
    llvm::ArrayRef<Descriptor> Dynamic, ZeroedHeap &Owner,
    FeMeWarpBindingStorage<feme::cpu::PreparedBoundResourceRange> &Prepared,
    llvm::MutableArrayRef<Descriptor> &Heap) {
  std::uint64_t Total = std::uint64_t{Reserved} + Dynamic.size();
  for (auto [Index, Range] : llvm::enumerate(Info.BoundRanges))
    if (Range.Class == Class && Range.RangeSize == UINT32_MAX)
      Total += RangeSizes[Index];
  if (Total > UINT32_MAX) {
    llvm::errs() << "FeMe WARP dispatch: descriptor heap extent overflow\n";
    return InvalidArgument;
  }
  if (!Owner.allocate(static_cast<std::size_t>(Total) * sizeof(Descriptor))) {
    llvm::errs() << "FeMe WARP dispatch: descriptor heap allocation failed\n";
    return OutOfMemory;
  }
  auto *Data = static_cast<Descriptor *>(Owner.Data);
  auto Next = static_cast<std::uint32_t>(Reserved + Dynamic.size());
  std::size_t Offset = 0;
  for (auto [Index, Range] : llvm::enumerate(Info.BoundRanges)) {
    if (Range.Class != Class)
      continue;
    auto Count = RangeSizes[Index];
    if (Range.RangeSize != UINT32_MAX) {
      if (std::uint64_t{Range.HeapBase} + Count > Reserved ||
          Count > Dense.size() - Offset) {
        llvm::errs() << "FeMe WARP dispatch: unsupported descriptor range "
                        "extent\n";
        return InvalidArgument;
      }
      std::copy_n(Dense.data() + Offset, Count, Data + Range.HeapBase);
      Offset += Count;
      Prepared[Index] = {Range.HeapBase, Count};
      continue;
    }
    Prepared[Index] = {Next, Count};
    auto Key =
        std::tuple{false, Range.Namespace, Range.Space, Range.BaseRegister};
    auto *End = Order.data() + Order.size();
    for (auto *It = std::lower_bound(Order.data(), End, Key,
                                     [&](unsigned I, const auto &K) {
                                       return bindingKey(Inputs[I]) < K;
                                     });
         It != End; ++It) {
      auto [HeapEntry, Namespace, Space, Register] = bindingKey(Inputs[*It]);
      if (HeapEntry || Namespace != Range.Namespace || Space != Range.Space ||
          Register - Range.BaseRegister >= Count)
        break;
      Data[Next + (Register - Range.BaseRegister)] = InputDescriptors[*It];
    }
    Next += Count;
  }
  std::copy(Dynamic.begin(), Dynamic.end(), Data + Reserved);
  Heap = {Data, static_cast<std::size_t>(Total)};
  return 0;
}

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
  FeMeWarpBindingStorage<feme::cpu::FemeTileResidency> BufferResidency;
  FeMeWarpBindingStorage<feme::cpu::FemeImageDescriptor> InputImages, Images;
  FeMeWarpBindingStorage<feme::cpu::FemeTileResidency> ImageResidency;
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
  // SM 6.6 heap-direct indexing: the dispatch's FeMeWarpDescriptorHeapSpace
  // entries in slot order, with their input indices.
  std::array<std::uint32_t, 3> HeapEntryCounts{};
  FeMeWarpBindingStorage<feme::cpu::FemeDescriptor> HeapBuffers;
  FeMeWarpBindingStorage<feme::cpu::FemeImageDescriptor> HeapImages;
  FeMeWarpBindingStorage<feme::cpu::FemeSamplerDescriptor> HeapSamplers;
  std::array<FeMeWarpBindingStorage<std::uint32_t>, 3> HeapSources;
  // Physical heaps of a stage with runtime-sized ranges, laid out directly
  // without a prepared workspace (see layoutSparseHeap).
  std::array<ZeroedHeap, 3> SparseHeaps;
  feme::cpu::DispatchStorage SparseStorage;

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
           BufferResidency.allocate(InputCounts[0]) &&
           (!ValidateBuffers || (AccessContexts.allocate(InputCounts[0]) &&
                                 AccessGuards.allocate(InputCounts[0])));
  }

  bool allocateImageArrays(std::size_t RangeCount, bool ValidateImages) {
    return InputImages.allocate(InputCounts[1]) &&
           Images.allocate(DescriptorCounts[1]) &&
           ImageLayouts.allocate(InputCounts[1]) &&
           ImageResidency.allocate(InputCounts[1]) &&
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
    Clear(BufferResidency);
    Clear(InputImages);
    Clear(Images);
    Clear(ImageLayouts);
    Clear(ImageResidency);
    Clear(ImageContexts);
    Clear(ImageGuards);
    Clear(ImageBindings);
    Clear(InputSamplers);
    Clear(Samplers);
    Clear(SamplerBindings);
    Clear(HeapBuffers);
    Clear(HeapImages);
    Clear(HeapSamplers);
  }
};

/// The descriptor heap classes a shader indexes directly (SM 6.6).
std::array<bool, 3> heapIndexedClasses(const SharedShader &Shader) {
  std::array<bool, 3> Classes{};
  auto Bindings = Shader.getBindings();
  for (std::size_t I = 0; I < Bindings.Count; ++I) {
    auto Binding = Bindings.Get(Bindings.Context, I);
    if (Binding.Root.RequiredRootFlags && Binding.HeapClass < 3)
      Classes[Binding.HeapClass] = true;
  }
  return Classes;
}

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
      Info.RootConstantSize || Info.BoundRanges.size() > UINT32_MAX) {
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
  // Directly indexed heap entries are bounded by the class's inputs.
  auto Indexed = heapIndexedClasses(Shader);
  std::array<std::uint32_t, 3> HeapEntryCapacity{};
  for (unsigned Class = 0; Class != 3; ++Class) {
    if (!Indexed[Class])
      continue;
    HeapEntryCapacity[Class] = Pending->InputCounts[Class];
    if (HeapEntryCapacity[Class] > UINT32_MAX - HeapCounts[Class]) {
      llvm::errs() << "FeMe WARP compiler: CPU dispatch heap extent overflow\n";
      return InvalidArgument;
    }
    HeapCounts[Class] += HeapEntryCapacity[Class];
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
      !AddStorage(Pending->BufferResidency, Inputs[0]) ||
      !AddStorage(Pending->InputImages, Inputs[1]) ||
      !AddStorage(Pending->Images, Totals[1]) ||
      !AddStorage(Pending->ImageLayouts, Inputs[1]) ||
      !AddStorage(Pending->ImageResidency, Inputs[1]) ||
      !AddStorage(Pending->ImageContexts, Inputs[1]) ||
      !AddStorage(Pending->ImageGuards, Inputs[1]) ||
      !AddStorage(Pending->ImageBindings, Ranges) ||
      !AddStorage(Pending->InputSamplers, Inputs[2]) ||
      !AddStorage(Pending->Samplers, Totals[2]) ||
      !AddStorage(Pending->SamplerBindings, Ranges) ||
      !AddStorage(Pending->HeapBuffers, HeapEntryCapacity[0]) ||
      !AddStorage(Pending->HeapImages, HeapEntryCapacity[1]) ||
      !AddStorage(Pending->HeapSamplers, HeapEntryCapacity[2]) ||
      !AddStorage(Pending->HeapSources[0], HeapEntryCapacity[0]) ||
      !AddStorage(Pending->HeapSources[1], HeapEntryCapacity[1]) ||
      !AddStorage(Pending->HeapSources[2], HeapEntryCapacity[2])) {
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
      !Pending->allocateImageArrays(Ranges, true) ||
      !Pending->HeapBuffers.allocate(HeapEntryCapacity[0]) ||
      !Pending->HeapImages.allocate(HeapEntryCapacity[1]) ||
      !Pending->HeapSamplers.allocate(HeapEntryCapacity[2]) ||
      !Pending->HeapSources[0].allocate(HeapEntryCapacity[0]) ||
      !Pending->HeapSources[1].allocate(HeapEntryCapacity[1]) ||
      !Pending->HeapSources[2].allocate(HeapEntryCapacity[2])) {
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

} // namespace

feme::cpu::ResourceFormat feme::warp::typedBufferFormat(std::uint32_t Format) {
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
  case DXGI_FORMAT_R32G32B32_FLOAT:
    return feme::cpu::ResourceFormat::R32G32B32_FLOAT;
  case DXGI_FORMAT_R32G32B32_UINT:
    return feme::cpu::ResourceFormat::R32G32B32_UINT;
  case DXGI_FORMAT_R32G32B32_SINT:
    return feme::cpu::ResourceFormat::R32G32B32_SINT;
  case DXGI_FORMAT_R8_SNORM:
    return feme::cpu::ResourceFormat::R8_SNORM;
  case DXGI_FORMAT_R8G8_UNORM:
    return feme::cpu::ResourceFormat::R8G8_UNORM;
  case DXGI_FORMAT_R8G8_SNORM:
    return feme::cpu::ResourceFormat::R8G8_SNORM;
  case DXGI_FORMAT_R16_UNORM:
    return feme::cpu::ResourceFormat::R16_UNORM;
  case DXGI_FORMAT_R16_SNORM:
    return feme::cpu::ResourceFormat::R16_SNORM;
  case DXGI_FORMAT_R16G16_UNORM:
    return feme::cpu::ResourceFormat::R16G16_UNORM;
  case DXGI_FORMAT_R16G16_SNORM:
    return feme::cpu::ResourceFormat::R16G16_SNORM;
  case DXGI_FORMAT_R8G8B8A8_SNORM:
    return feme::cpu::ResourceFormat::R8G8B8A8_SNORM;
  case DXGI_FORMAT_R16G16B16A16_UNORM:
    return feme::cpu::ResourceFormat::R16G16B16A16_UNORM;
  case DXGI_FORMAT_R16G16B16A16_SNORM:
    return feme::cpu::ResourceFormat::R16G16B16A16_SNORM;
  case DXGI_FORMAT_R10G10B10A2_UNORM:
    return feme::cpu::ResourceFormat::R10G10B10A2_UNORM;
  case DXGI_FORMAT_R10G10B10A2_UINT:
    return feme::cpu::ResourceFormat::R10G10B10A2_UINT;
  case DXGI_FORMAT_R11G11B10_FLOAT:
    return feme::cpu::ResourceFormat::R11G11B10_FLOAT;
  case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
    return feme::cpu::ResourceFormat::E5B9G9R9_UFLOAT;
  case DXGI_FORMAT_A8_UNORM:
    return feme::cpu::ResourceFormat::A8_UNORM;
  case DXGI_FORMAT_B8G8R8A8_UNORM:
  case DXGI_FORMAT_B8G8R8X8_UNORM:
    return feme::cpu::ResourceFormat::B8G8R8A8_UNORM;
  // DXGI names packed fields from the least significant bit, the runtime's
  // Vulkan-style names from the most significant one.
  case DXGI_FORMAT_B5G6R5_UNORM:
    return feme::cpu::ResourceFormat::R5G6B5_UNORM;
  case DXGI_FORMAT_B5G5R5A1_UNORM:
    return feme::cpu::ResourceFormat::A1R5G5B5_UNORM;
  case DXGI_FORMAT_B4G4R4A4_UNORM:
    return feme::cpu::ResourceFormat::A4R4G4B4_UNORM;
  case DXGI_FORMAT_A4B4G4R4_UNORM:
    return feme::cpu::ResourceFormat::R4G4B4A4_UNORM;
  default:
    return feme::cpu::ResourceFormat::Unknown;
  }
}

std::uint32_t
feme::warp::typedBufferElementSize(feme::cpu::ResourceFormat Format) {
  using feme::cpu::ResourceFormat;
  switch (Format) {
  case ResourceFormat::R8_UNORM:
  case ResourceFormat::R8_SNORM:
  case ResourceFormat::R8_UINT:
  case ResourceFormat::R8_SINT:
  case ResourceFormat::A8_UNORM:
    return 1;
  case ResourceFormat::R16_FLOAT:
  case ResourceFormat::R16_UNORM:
  case ResourceFormat::R16_SNORM:
  case ResourceFormat::R16_UINT:
  case ResourceFormat::R16_SINT:
  case ResourceFormat::R8G8_UNORM:
  case ResourceFormat::R8G8_SNORM:
  case ResourceFormat::R8G8_UINT:
  case ResourceFormat::R8G8_SINT:
  case ResourceFormat::R5G6B5_UNORM:
  case ResourceFormat::A1R5G5B5_UNORM:
  case ResourceFormat::A4R4G4B4_UNORM:
  case ResourceFormat::R4G4B4A4_UNORM:
    return 2;
  case ResourceFormat::R8G8B8A8_UNORM:
  case ResourceFormat::R8G8B8A8_SNORM:
  case ResourceFormat::R8G8B8A8_UINT:
  case ResourceFormat::R8G8B8A8_SINT:
  case ResourceFormat::B8G8R8A8_UNORM:
  case ResourceFormat::R32_FLOAT:
  case ResourceFormat::R32_UINT:
  case ResourceFormat::R32_SINT:
  case ResourceFormat::R16G16_UNORM:
  case ResourceFormat::R16G16_SNORM:
  case ResourceFormat::R16G16_UINT:
  case ResourceFormat::R16G16_SINT:
  case ResourceFormat::R16G16_FLOAT:
  case ResourceFormat::R10G10B10A2_UNORM:
  case ResourceFormat::R10G10B10A2_UINT:
  case ResourceFormat::R11G11B10_FLOAT:
  case ResourceFormat::E5B9G9R9_UFLOAT:
    return 4;
  case ResourceFormat::R32G32_FLOAT:
  case ResourceFormat::R32G32_UINT:
  case ResourceFormat::R32G32_SINT:
  case ResourceFormat::R16G16B16A16_FLOAT:
  case ResourceFormat::R16G16B16A16_UNORM:
  case ResourceFormat::R16G16B16A16_SNORM:
  case ResourceFormat::R16G16B16A16_UINT:
  case ResourceFormat::R16G16B16A16_SINT:
    return 8;
  case ResourceFormat::R32G32B32_FLOAT:
  case ResourceFormat::R32G32B32_UINT:
  case ResourceFormat::R32G32B32_SINT:
    return 12;
  case ResourceFormat::R32G32B32A32_FLOAT:
  case ResourceFormat::R32G32B32A32_UINT:
  case ResourceFormat::R32G32B32A32_SINT:
    return 16;
  default:
    return 0;
  }
}

std::int32_t feme::warp::report(llvm::Error Error) {
  llvm::logAllUnhandledErrors(std::move(Error), llvm::errs(),
                              "FeMe WARP shader compiler: ");
  return CompileFailure;
}

std::int32_t feme::warp::adoptShader(RuntimeShaderDesc Desc, void **Compiled,
                                     FeMeWarpCompiledShaderInfo *Info) {
  if (Compiled)
    *Compiled = nullptr;
  bool Compute = Desc.Stage == ShaderStage::Compute;
  if (!Compiled || !Info || Info->Size != sizeof(*Info) ||
      Info->BridgeVersion != FeMeWarpCompilerBridgeVersion || !Info->Memory ||
      !Desc.Storage || !Desc.Storage.get_deleter() || !Desc.EntryFn ||
      (unsigned(Desc.Stage) > unsigned(ShaderStage::Mesh) &&
       !stageHasBindings(Desc.Stage)) ||
      !Desc.WaveSize ||
      (Compute &&
       (!Desc.GroupSize[0] || !Desc.GroupSize[1] || !Desc.GroupSize[2])) ||
      (!stageHasBindings(Desc.Stage) && Desc.Requirements.Count) ||
      (Desc.Requirements.Count && !Desc.Requirements.Get)) {
    llvm::errs() << "FeMe WARP runtime: invalid shader adoption input\n";
    return InvalidArgument;
  }
  const auto Memory = *Info->Memory;
  CompilerMemoryLease Charge, WrapperCharge;
  auto Result = Charge.reserve(&Memory, sizeof(SharedShader) +
                                            sizeof(cpu::ExecutableStage));
  if (!Result)
    Result = WrapperCharge.reserve(&Memory, sizeof(CompiledShader));
  if (Result)
    return Result;
  llvm::IntrusiveRefCntPtr<SharedShader> Storage(
      new (std::nothrow)
          SharedShader(std::move(Charge), Desc.Requirements,
                       Desc.UsesNativeImageOrSamplerHeap, Desc.Stage));
  if (!Storage) {
    llvm::errs() << "FeMe WARP runtime: shader owner allocation failed\n";
    return OutOfMemory;
  }
  auto Stage = std::unique_ptr<cpu::ExecutableStage>(
      new (std::nothrow) cpu::ExecutableStage(
          std::move(Desc.Storage), Desc.EntryFn, Desc.Stage, Desc.Resources,
          Desc.WaveSize, Desc.GroupSize, Desc.Shared, Desc.SideEffectFlags,
          Desc.Signature, Desc.SupportsExecutionGuard,
          Desc.SupportsRuntimeBindings));
  if (!Stage) {
    llvm::errs() << "FeMe WARP runtime: stage allocation failed\n";
    return OutOfMemory;
  }
  Result = shareExecutableStage(std::move(Stage), &Memory, Storage->Stage);
  if (Result)
    return Result;
  return wrapShader(Storage.get(), std::move(WrapperCharge), Compiled, Info);
}

std::int32_t feme::warp::adoptComputeShader(RuntimeShaderDesc Desc,
                                            void **Compiled,
                                            FeMeWarpCompiledShaderInfo *Info) {
  if (Desc.Stage != ShaderStage::Compute) {
    if (Compiled)
      *Compiled = nullptr;
    llvm::errs() << "FeMe WARP runtime: compute adoption requires compute\n";
    return InvalidArgument;
  }
  return adoptShader(std::move(Desc), Compiled, Info);
}

std::int32_t feme::warp::wrapShader(SharedShader *Storage,
                                    CompilerMemoryLease Charge, void **Compiled,
                                    FeMeWarpCompiledShaderInfo *Info) {
  auto *Object = new (std::nothrow) CompiledShader(std::move(Charge), Storage);
  if (!Object) {
    llvm::errs()
        << "FeMe WARP shader compiler: native wrapper allocation failed\n";
    return OutOfMemory;
  }
  Object->Retain();
  FeMeWarpCompiledShaderInfo Output;
  Output.ExportCount = Info->ExportCount;
  std::memcpy(Output.ExportName, Info->ExportName, sizeof(Output.ExportName));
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

void FeMeWarpDestroyCompiledShader(void *Compiled) {
  if (Compiled)
    static_cast<CompiledShader *>(Compiled)->Release();
}

void FeMeWarpRetainCompiledShader(void *Compiled) {
  if (Compiled)
    static_cast<CompiledShader *>(Compiled)->Retain();
}

// Render targets add the sRGB views typed buffers lack; packing encodes them.
static feme::cpu::ResourceFormat graphicsTargetFormat(std::uint32_t Format) {
  switch (Format) {
  case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    return feme::cpu::ResourceFormat::R8G8B8A8_UNORM_SRGB;
  case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
  case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    return feme::cpu::ResourceFormat::B8G8R8A8_UNORM_SRGB;
  default:
    return feme::warp::typedBufferFormat(Format);
  }
}

static std::uint32_t graphicsTargetTexelSize(feme::cpu::ResourceFormat Format) {
  if (Format == feme::cpu::ResourceFormat::R8G8B8A8_UNORM_SRGB ||
      Format == feme::cpu::ResourceFormat::B8G8R8A8_UNORM_SRGB)
    return 4;
  return feme::warp::typedBufferElementSize(Format);
}

// FloatValues 2 packs a render-target clear: like a float UAV clear, but sRGB
// views encode and integer formats take the clamped, truncated value.
std::int32_t FeMeWarpPackUAVClear(std::uint32_t Format,
                                  std::uint32_t FloatValues, const void *Values,
                                  std::uint8_t *Texel,
                                  std::uint32_t *TexelSize) {
  if (TexelSize)
    *TexelSize = 0;
  auto Typed = FloatValues == 2 ? graphicsTargetFormat(Format)
                                : typedBufferFormat(Format);
  std::uint32_t Size = graphicsTargetTexelSize(Typed);
  if (!Values || !Texel || !TexelSize || FloatValues > 2 || !Size) {
    llvm::errs() << "FeMe WARP UAV clear: invalid arguments or typed format\n";
    return InvalidArgument;
  }
  std::array<std::uint8_t, 16> Packed{};
  // Like stock WARP, a float UAV clear of an integer view chops each value
  // toward zero (NaN to zero) and saturates it to the channel's range.
  std::array<std::uint32_t, 4> Converted;
  if (FloatValues == 1 && feme::cpu::isIntegerResourceFormat(Typed)) {
    std::array<float, 4> Input;
    std::memcpy(Input.data(), Values, sizeof(Input));
    const bool Unsigned = feme::cpu::isUnsignedIntegerResourceFormat(Typed);
    auto Layout = clearChannelLayout(Typed, Size);
    for (std::uint32_t I = 0; I < 4; ++I) {
      const std::uint32_t Bits = Layout[I].second ? Layout[I].second : 32;
      const double Value =
          std::isnan(Input[I]) ? 0.0 : std::trunc(double(Input[I]));
      if (Unsigned) {
        const double Max = std::ldexp(1.0, Bits) - 1.0;
        Converted[I] = std::uint32_t(std::clamp(Value, 0.0, Max));
      } else {
        const double Max = std::ldexp(1.0, Bits - 1);
        Converted[I] =
            std::uint32_t(std::int32_t(std::clamp(Value, -Max, Max - 1.0)));
      }
    }
    Values = Converted.data();
    FloatValues = 0;
  }
  if (FloatValues) {
    std::array<float, 4> Input;
    std::memcpy(Input.data(), Values, sizeof(Input));
    std::array<double, 4> Color;
    const bool Normalized = isNormalizedFormat(Typed);
    const bool Integer = feme::cpu::isIntegerResourceFormat(Typed);
    for (std::uint32_t I = 0; I < Color.size(); ++I)
      Color[I] = (Normalized || Integer) && std::isnan(Input[I]) ? 0.0
                 : Integer ? std::trunc(double(Input[I]))
                           : double(Input[I]);
    if (FloatValues == 2) {
      feme::graphics::quantizeUnormSinglePrecision(Typed, Color);
      feme::graphics::truncateSmallFloats(Typed, Color);
    }
    if (auto Error = feme::graphics::packClearColor(
            Typed, Color, llvm::MutableArrayRef(Packed).take_front(Size))) {
      llvm::logAllUnhandledErrors(std::move(Error), llvm::errs(),
                                  "FeMe WARP UAV clear: ");
      return InvalidArgument;
    }
  } else {
    // An integer clear copies the low bits of each value into the
    // corresponding channel, whatever the channel's numeric type.
    std::array<std::uint32_t, 4> Input;
    std::memcpy(Input.data(), Values, sizeof(Input));
    auto Layout = clearChannelLayout(Typed, Size);
    for (std::uint32_t I = 0; I < 4; ++I) {
      auto [Offset, Width] = Layout[I];
      for (std::uint32_t Bit = 0; Bit < Width; ++Bit)
        if ((Input[I] >> Bit) & 1u)
          Packed[(Offset + Bit) / 8] |=
              static_cast<std::uint8_t>(1u << ((Offset + Bit) % 8));
    }
  }
  std::copy(Packed.begin(), Packed.end(), Texel);
  *TexelSize = Size;
  return 0;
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
  if (!Pipeline)
    return;
  auto *Object = static_cast<VertexPipeline *>(Pipeline);
  CompilerMemoryLease Charge(std::move(Object->Charge));
  delete Object;
}

namespace {
constexpr std::int32_t NotImplemented = static_cast<std::int32_t>(0x80004001u);

// The conventional subset this runtime renders: render-target and
// vertex-buffer formats outside these sets are E_NOTIMPL at pipeline
// creation, and the UMD reports no format support bits for them.
bool isGraphicsTargetFormat(std::uint32_t Format) {
  return graphicsTargetFormat(Format) != feme::cpu::ResourceFormat::Unknown;
}

// D3D12_BLEND values; 12 and 13 are unused.
std::optional<feme::graphics::BlendFactor>
graphicsBlendFactor(std::uint32_t B) {
  using feme::graphics::BlendFactor;
  switch (B) {
  case 1:
    return BlendFactor::Zero;
  case 2:
    return BlendFactor::One;
  case 3:
    return BlendFactor::SrcColor;
  case 4:
    return BlendFactor::OneMinusSrcColor;
  case 5:
    return BlendFactor::SrcAlpha;
  case 6:
    return BlendFactor::OneMinusSrcAlpha;
  case 7:
    return BlendFactor::DstAlpha;
  case 8:
    return BlendFactor::OneMinusDstAlpha;
  case 9:
    return BlendFactor::DstColor;
  case 10:
    return BlendFactor::OneMinusDstColor;
  case 11:
    return BlendFactor::SrcAlphaSaturate;
  case 14:
    return BlendFactor::ConstantColor;
  case 15:
    return BlendFactor::OneMinusConstantColor;
  case 16:
    return BlendFactor::Src1Color;
  case 17:
    return BlendFactor::OneMinusSrc1Color;
  case 18:
    return BlendFactor::Src1Alpha;
  case 19:
    return BlendFactor::OneMinusSrc1Alpha;
  case 20:
    return BlendFactor::ConstantAlpha;
  case 21:
    return BlendFactor::OneMinusConstantAlpha;
  default:
    return std::nullopt;
  }
}

bool isDualSourceFactor(feme::graphics::BlendFactor F) {
  using feme::graphics::BlendFactor;
  return F == BlendFactor::Src1Color || F == BlendFactor::OneMinusSrc1Color ||
         F == BlendFactor::Src1Alpha || F == BlendFactor::OneMinusSrc1Alpha;
}

// Translate one target's D3D12 output-merger state; D3D12_LOGIC_OP and the
// shared LogicOp enumerate the operations in the same order.
std::int32_t graphicsBlendState(const FeMeWarpRenderTargetBlend &In,
                                feme::graphics::BlendState &Out) {
  auto Src = graphicsBlendFactor(In.SrcBlend);
  auto Dst = graphicsBlendFactor(In.DestBlend);
  auto SrcAlpha = graphicsBlendFactor(In.SrcBlendAlpha);
  auto DstAlpha = graphicsBlendFactor(In.DestBlendAlpha);
  if (In.BlendEnable > 1 || In.LogicOpEnable > 1 || In.WriteMask > 0xf ||
      In.LogicOp > 15 ||
      (In.BlendEnable &&
       (!Src || !Dst || !SrcAlpha || !DstAlpha || In.BlendOp < 1 ||
        In.BlendOp > 5 || In.BlendOpAlpha < 1 || In.BlendOpAlpha > 5)))
    return InvalidArgument;
  Out.BlendEnable = In.BlendEnable != 0;
  if (Out.BlendEnable) {
    Out.SrcColorFactor = *Src;
    Out.DstColorFactor = *Dst;
    Out.SrcAlphaFactor = *SrcAlpha;
    Out.DstAlphaFactor = *DstAlpha;
    Out.ColorOp = static_cast<feme::graphics::BlendOp>(In.BlendOp - 1);
    Out.AlphaOp = static_cast<feme::graphics::BlendOp>(In.BlendOpAlpha - 1);
  }
  Out.WriteMask = static_cast<std::uint8_t>(In.WriteMask);
  return 0;
}

feme::cpu::ResourceFormat graphicsDepthFormat(std::uint32_t Format) {
  switch (Format) {
  case DXGI_FORMAT_D16_UNORM:
    return feme::cpu::ResourceFormat::D16_UNORM;
  case DXGI_FORMAT_D24_UNORM_S8_UINT:
    return feme::cpu::ResourceFormat::D24_UNORM_S8_UINT;
  case DXGI_FORMAT_D32_FLOAT:
    return feme::cpu::ResourceFormat::D32_FLOAT;
  case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    return feme::cpu::ResourceFormat::D32_FLOAT_S8X24_UINT;
  default:
    return feme::cpu::ResourceFormat::Unknown;
  }
}

std::uint32_t graphicsDepthTexelSize(std::uint32_t Format) {
  switch (Format) {
  case DXGI_FORMAT_D16_UNORM:
    return 2;
  case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    return 8;
  default:
    return 4;
  }
}

bool graphicsDepthHasStencil(std::uint32_t Format) {
  return Format == DXGI_FORMAT_D24_UNORM_S8_UINT ||
         Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
}

/// Whether stock WARP fetches \p Format from a vertex buffer: the formats it
/// reports IA_VERTEX_BUFFER support for.
bool isGraphicsVertexFormat(std::uint32_t Format) {
  switch (Format) {
  case DXGI_FORMAT_R32G32B32A32_FLOAT:
  case DXGI_FORMAT_R32G32B32A32_UINT:
  case DXGI_FORMAT_R32G32B32A32_SINT:
  case DXGI_FORMAT_R32G32B32_FLOAT:
  case DXGI_FORMAT_R32G32B32_UINT:
  case DXGI_FORMAT_R32G32B32_SINT:
  case DXGI_FORMAT_R16G16B16A16_FLOAT:
  case DXGI_FORMAT_R16G16B16A16_UNORM:
  case DXGI_FORMAT_R16G16B16A16_UINT:
  case DXGI_FORMAT_R16G16B16A16_SNORM:
  case DXGI_FORMAT_R16G16B16A16_SINT:
  case DXGI_FORMAT_R32G32_FLOAT:
  case DXGI_FORMAT_R32G32_UINT:
  case DXGI_FORMAT_R32G32_SINT:
  case DXGI_FORMAT_R10G10B10A2_UNORM:
  case DXGI_FORMAT_R10G10B10A2_UINT:
  case DXGI_FORMAT_R11G11B10_FLOAT:
  case DXGI_FORMAT_R8G8B8A8_UNORM:
  case DXGI_FORMAT_R8G8B8A8_UINT:
  case DXGI_FORMAT_R8G8B8A8_SNORM:
  case DXGI_FORMAT_R8G8B8A8_SINT:
  case DXGI_FORMAT_R16G16_FLOAT:
  case DXGI_FORMAT_R16G16_UNORM:
  case DXGI_FORMAT_R16G16_UINT:
  case DXGI_FORMAT_R16G16_SNORM:
  case DXGI_FORMAT_R16G16_SINT:
  case DXGI_FORMAT_R32_FLOAT:
  case DXGI_FORMAT_R32_UINT:
  case DXGI_FORMAT_R32_SINT:
  case DXGI_FORMAT_R8G8_UNORM:
  case DXGI_FORMAT_R8G8_UINT:
  case DXGI_FORMAT_R8G8_SNORM:
  case DXGI_FORMAT_R8G8_SINT:
  case DXGI_FORMAT_R16_FLOAT:
  case DXGI_FORMAT_R16_UNORM:
  case DXGI_FORMAT_R16_UINT:
  case DXGI_FORMAT_R16_SNORM:
  case DXGI_FORMAT_R16_SINT:
  case DXGI_FORMAT_R8_UNORM:
  case DXGI_FORMAT_R8_UINT:
  case DXGI_FORMAT_R8_SNORM:
  case DXGI_FORMAT_R8_SINT:
  case DXGI_FORMAT_B5G6R5_UNORM:
  case DXGI_FORMAT_B5G5R5A1_UNORM:
  case DXGI_FORMAT_B8G8R8A8_UNORM:
  case DXGI_FORMAT_B8G8R8X8_UNORM:
  case DXGI_FORMAT_B4G4R4A4_UNORM:
  case DXGI_FORMAT_A4B4G4R4_UNORM:
    return true;
  default:
    return false;
  }
}

/// How many channels of \p Format a vertex fetch reads; see
/// `VertexAttribute::MaxChannels`.
std::uint32_t graphicsVertexChannels(std::uint32_t Format) {
  switch (Format) {
  case DXGI_FORMAT_B8G8R8X8_UNORM:
    return 3;
  // Stock WARP reports vertex-buffer support for the 16-bit packed formats
  // but fetches each element of them as (0, 0, 0, 1).
  case DXGI_FORMAT_B5G6R5_UNORM:
  case DXGI_FORMAT_B5G5R5A1_UNORM:
  case DXGI_FORMAT_B4G4R4A4_UNORM:
  case DXGI_FORMAT_A4B4G4R4_UNORM:
    return 0;
  default:
    return 4;
  }
}

struct GraphicsInputElement {
  std::uint32_t Location = 0;
  feme::cpu::ResourceFormat Format = feme::cpu::ResourceFormat::Unknown;
  std::uint32_t Slot = 0;
  std::uint32_t Offset = 0;
  std::uint32_t MaxChannels = 4;
};

struct GraphicsSlot {
  bool Used = false;
  bool PerInstance = false;
  std::uint32_t StepRate = 0;
};

struct GraphicsPipelineObject {
  CompilerMemoryLease Charge;
  std::atomic<std::uint32_t> References{1};
  llvm::IntrusiveRefCntPtr<SharedShader> Vertex, Pixel, Geometry;
  // The hull control-point phase, patch-constant function and domain stage
  // of a tessellation pipeline; all null otherwise.
  llvm::IntrusiveRefCntPtr<SharedShader> Hull, PatchConstant, Domain;
  // The mesh stage and optional amplification stage of a mesh pipeline,
  // which has no vertex stage; both null otherwise. MeshCharge admits one
  // workgroup's payload, groupshared and output storage.
  llvm::IntrusiveRefCntPtr<SharedShader> Mesh, Amplification;
  feme::graphics::MeshState MeshState;
  std::uint32_t MeshThreads = 0, AmplificationThreads = 0, PayloadBytes = 0;
  CompilerMemoryLease MeshCharge;
  feme::graphics::TessellationState Tessellation;
  feme::graphics::GeometryState GeometryState;
  feme::graphics::RasterState Raster;
  // Stream output resolved against the last pre-rasterization stage.
  bool HasStreamOutput = false;
  std::uint32_t StreamOutputCount = 0;
  std::array<feme::graphics::PreparedDraw::D3DStreamOutputEntry,
             FeMeWarpMaxStreamOutputEntries>
      StreamOutput{};
  std::array<std::uint32_t, 4> StreamOutputStrides{};
  std::uint32_t SampleMask = 0xffffffffu;
  std::uint32_t SampleCount = 1;
  bool CenterPattern = false;
  std::uint32_t ForcedSampleCount = 0;
  bool Conservative = false;
  // Formats of targets 0 through TargetCount - 1; zero leaves a slot unbound.
  std::array<std::uint32_t, FeMeWarpMaxRenderTargets> TargetFormats{};
  std::uint32_t TargetCount = 0;
  std::array<feme::graphics::BlendState, FeMeWarpMaxRenderTargets> Blends{};
  bool LogicOpEnable = false;
  feme::graphics::LogicOp Logic = feme::graphics::LogicOp::Copy;
  bool AlphaToCoverage = false;
  std::uint32_t DepthFormat = 0;
  feme::graphics::DepthState Depth;
  feme::graphics::StencilState Stencil;
  std::uint32_t StripCut = 0;
  // View instancing: zero, or the view count with each view's viewport and
  // render-target array offsets.
  std::uint32_t ViewCount = 0;
  std::array<std::array<std::uint32_t, 2>, 4> ViewLocations{};
  bool ViewMasking = false;
  std::uint32_t ElementCount = 0;
  std::array<GraphicsInputElement, FeMeWarpMaxInputElements> Elements{};
  std::array<GraphicsSlot, FeMeWarpMaxVertexBuffers> Slots{};
  bool AllowPreSM69OpacityMicromaps = false;
  GraphicsPipelineObject(CompilerMemoryLease &&Charge, SharedShader *Vertex,
                         SharedShader *Pixel, SharedShader *Geometry)
      : Charge(std::move(Charge)), Vertex(Vertex), Pixel(Pixel),
        Geometry(Geometry) {}
};

// D3D links by semantic; the shared executor links by register and column.
// The D3D12 runtime only accepts consumer inputs at the same register and
// columns as their producer outputs, so the two agree. System values need no
// producer output: the executor links or generates them itself.
std::int32_t checkStageLinkage(const feme::EntrySignature &Producer,
                               const feme::EntrySignature &Consumer,
                               llvm::StringRef ProducerName,
                               llvm::StringRef ConsumerName) {
  using feme::SignatureDirection;
  using feme::SignatureSystemValue;
  for (const auto &Input : Consumer.Elements) {
    if (Input.Direction != SignatureDirection::Input ||
        Input.SystemValue != SignatureSystemValue::None)
      continue;
    const feme::SignatureElement *Output = nullptr;
    for (const auto &Candidate : Producer.Elements)
      if (Candidate.Direction == SignatureDirection::Output &&
          Candidate.SystemValue == SignatureSystemValue::None &&
          llvm::StringRef(Candidate.SemanticName)
              .equals_insensitive(Input.SemanticName) &&
          Candidate.SemanticIndex == Input.SemanticIndex)
        Output = &Candidate;
    if (!Output) {
      llvm::errs() << "FeMe WARP graphics pipeline: " << ConsumerName
                   << " input " << Input.SemanticName << Input.SemanticIndex
                   << " has no " << ProducerName << " output\n";
      return InvalidArgument;
    }
    if (Output->Location != Input.Location ||
        Output->FirstComponent != Input.FirstComponent ||
        Output->RowCount != Input.RowCount) {
      llvm::errs() << "FeMe WARP graphics pipeline: repacked stage linkage "
                      "is not implemented\n";
      return NotImplemented;
    }
  }
  return 0;
}

// Maps a stream-output entry's D3D10_SB_NAME to the system value it captures.
std::optional<feme::SignatureSystemValue>
streamOutputSystemValue(std::uint32_t Name) {
  using feme::SignatureSystemValue;
  switch (Name) {
  case 0:
    return SignatureSystemValue::None;
  case 1:
    return SignatureSystemValue::Position;
  case 2:
    return SignatureSystemValue::ClipDistance;
  case 3:
    return SignatureSystemValue::CullDistance;
  case 4:
    return SignatureSystemValue::RenderTargetArrayIndex;
  case 5:
    return SignatureSystemValue::ViewportArrayIndex;
  case 7:
    return SignatureSystemValue::PrimitiveID;
  }
  return std::nullopt;
}

// Resolves each declaration entry to an output element of the last
// pre-rasterization stage, by semantic, row and register components.
std::int32_t resolveStreamOutput(GraphicsPipelineObject &Object,
                                 const FeMeWarpGraphicsPipelineDesc &Desc,
                                 const feme::EntrySignature &Last) {
  if (!Desc.StreamOutputEntryCount)
    return 0;
  if (Desc.StreamOutputEntryCount > FeMeWarpMaxStreamOutputEntries ||
      !Desc.StreamOutputEntries)
    return InvalidArgument;
  auto Fits = [](const auto &Element, const FeMeWarpStreamOutputEntry &In) {
    return In.StartComponent >= Element.FirstComponent &&
           In.StartComponent + In.ComponentCount <=
               Element.FirstComponent + Element.ComponentCount;
  };
  // The ordinary output carrying an entry's register, if any.
  auto Ordinary = [&](const FeMeWarpStreamOutputEntry &In)
      -> const std::remove_reference_t<decltype(Last.Elements[0])> * {
    for (const auto &Element : Last.Elements)
      if (Element.Direction == feme::SignatureDirection::Output &&
          Element.Stream == In.Stream &&
          Element.SystemValue == feme::SignatureSystemValue::None &&
          Element.Location && In.Register >= *Element.Location &&
          In.Register - *Element.Location < Element.RowCount &&
          Fits(Element, In))
        return &Element;
    return nullptr;
  };
  std::array<std::uint32_t, 4> SlotBytes{};
  std::array<std::uint32_t, 4> SlotStream{~0u, ~0u, ~0u, ~0u};
  for (std::uint32_t I = 0; I < Desc.StreamOutputEntryCount; ++I) {
    const auto &In = Desc.StreamOutputEntries[I];
    auto &Out = Object.StreamOutput[I];
    if (In.Stream >= 4 || In.OutputSlot >= 4 || !In.ComponentCount ||
        In.StartComponent + In.ComponentCount > 4 ||
        (!Object.Geometry && In.Stream) ||
        (SlotStream[In.OutputSlot] != ~0u &&
         SlotStream[In.OutputSlot] != In.Stream))
      return InvalidArgument;
    SlotStream[In.OutputSlot] = In.Stream;
    Out.Stream = In.Stream;
    Out.OutputSlot = In.OutputSlot;
    Out.FirstComponent = In.StartComponent;
    Out.ComponentCount = In.ComponentCount;
    SlotBytes[In.OutputSlot] += 4 * In.ComponentCount;
    Out.ElementID.reset();
    if (In.Register == FeMeWarpStreamOutputGap)
      continue;
    if (In.SystemValue == FeMeWarpStreamOutputSystemValueUnknown) {
      if (const auto *Element = Ordinary(In)) {
        Out.ElementID = Element->ElementID;
        Out.Row = In.Register - *Element->Location;
        continue;
      }
      // System values carry no packed register: rank the register among the
      // stream's other unmatched ones and take that system-value row.
      std::vector<std::uint32_t> Unmatched;
      for (std::uint32_t J = 0; J < Desc.StreamOutputEntryCount; ++J) {
        const auto &Other = Desc.StreamOutputEntries[J];
        if (Other.SystemValue == FeMeWarpStreamOutputSystemValueUnknown &&
            Other.Register != FeMeWarpStreamOutputGap &&
            Other.Stream == In.Stream && Other.Register < In.Register &&
            std::find(Unmatched.begin(), Unmatched.end(), Other.Register) ==
                Unmatched.end() &&
            !Ordinary(Other))
          Unmatched.push_back(Other.Register);
      }
      std::uint32_t Rank = std::uint32_t(Unmatched.size());
      std::uint32_t SystemRows = 0;
      for (const auto &Element : Last.Elements) {
        if (Element.Direction != feme::SignatureDirection::Output ||
            Element.Stream != In.Stream ||
            Element.SystemValue == feme::SignatureSystemValue::None)
          continue;
        SystemRows += Element.RowCount;
        if (Rank >= SystemRows)
          continue;
        if (Fits(Element, In)) {
          Out.ElementID = Element.ElementID;
          Out.Row = Rank - (SystemRows - Element.RowCount);
        }
        break;
      }
      if (!Out.ElementID) {
        llvm::errs() << "FeMe WARP graphics pipeline: stream output register "
                     << In.Register << " has no shader output\n";
        return InvalidArgument;
      }
      continue;
    }
    std::optional<feme::SignatureSystemValue> SystemValue =
        streamOutputSystemValue(In.SystemValue);
    if (!SystemValue)
      return InvalidArgument;
    std::uint32_t SystemRows = 0;
    for (const auto &Element : Last.Elements) {
      if (Element.Direction != feme::SignatureDirection::Output ||
          Element.Stream != In.Stream || Element.SystemValue != *SystemValue)
        continue;
      std::uint32_t Row;
      if (*SystemValue == feme::SignatureSystemValue::None) {
        if (!Element.Location || In.Register < *Element.Location ||
            In.Register - *Element.Location >= Element.RowCount)
          continue;
        Row = In.Register - *Element.Location;
      } else {
        // System values carry no packed register; the DDI names their rows
        // in declaration order instead.
        SystemRows += Element.RowCount;
        if (In.SystemValueRow >= SystemRows)
          continue;
        Row = In.SystemValueRow - (SystemRows - Element.RowCount);
      }
      if (In.StartComponent < Element.FirstComponent ||
          In.StartComponent + In.ComponentCount >
              Element.FirstComponent + Element.ComponentCount)
        continue;
      Out.ElementID = Element.ElementID;
      Out.Row = Row;
      break;
    }
    if (!Out.ElementID) {
      llvm::errs() << "FeMe WARP graphics pipeline: stream output register "
                   << In.Register << " has no shader output\n";
      return InvalidArgument;
    }
  }
  for (std::uint32_t Slot = 0; Slot < 4; ++Slot) {
    std::uint32_t Stride = Desc.StreamOutputStrides[Slot];
    if (Stride % 4 || Stride > 2048 ||
        (SlotStream[Slot] != ~0u && Stride < SlotBytes[Slot]))
      return InvalidArgument;
    Object.StreamOutputStrides[Slot] = Stride;
  }
  Object.HasStreamOutput = true;
  Object.StreamOutputCount = Desc.StreamOutputEntryCount;
  return 0;
}

std::int32_t linkGraphicsInputs(GraphicsPipelineObject &Object,
                                const FeMeWarpGraphicsPipelineDesc &Desc) {
  if (Object.Mesh) {
    // D3D links a mesh shader's outputs to the pixel shader by semantic
    // whatever their registers; the executor does the same.
    auto MeshSignature = feme::graphics::getStageSignature(*Object.Mesh->Stage);
    if (!MeshSignature) {
      llvm::consumeError(MeshSignature.takeError());
      llvm::errs() << "FeMe WARP graphics pipeline: missing stage signature\n";
      return InvalidArgument;
    }
    if (!Object.Pixel)
      return 0;
    auto PixelSignature =
        feme::graphics::getStageSignature(*Object.Pixel->Stage);
    if (!PixelSignature) {
      llvm::consumeError(PixelSignature.takeError());
      llvm::errs() << "FeMe WARP graphics pipeline: missing stage signature\n";
      return InvalidArgument;
    }
    for (const auto &Input : PixelSignature->Elements) {
      if (Input.Direction != feme::SignatureDirection::Input ||
          Input.SystemValue != feme::SignatureSystemValue::None)
        continue;
      if (llvm::none_of(MeshSignature->Elements, [&](const auto &Output) {
            return Output.Direction == feme::SignatureDirection::Output &&
                   Output.SystemValue == feme::SignatureSystemValue::None &&
                   llvm::StringRef(Output.SemanticName)
                       .equals_insensitive(Input.SemanticName) &&
                   Output.SemanticIndex == Input.SemanticIndex &&
                   Output.RowCount == Input.RowCount &&
                   Output.ComponentCount >= Input.ComponentCount;
          })) {
        llvm::errs() << "FeMe WARP graphics pipeline: pixel input "
                     << Input.SemanticName << Input.SemanticIndex
                     << " has no mesh output\n";
        return InvalidArgument;
      }
    }
    return 0;
  }
  auto VertexSignature =
      feme::graphics::getStageSignature(*Object.Vertex->Stage);
  if (!VertexSignature) {
    llvm::consumeError(VertexSignature.takeError());
    llvm::errs() << "FeMe WARP graphics pipeline: missing stage signature\n";
    return InvalidArgument;
  }
  using feme::SignatureDirection;
  using feme::SignatureSystemValue;
  std::array<bool, FeMeWarpMaxInputElements> Consumed{};
  for (const auto &Input : VertexSignature->Elements) {
    if (Input.Direction != SignatureDirection::Input ||
        Input.SystemValue != SignatureSystemValue::None)
      continue;
    if (!Input.Location) {
      llvm::errs() << "FeMe WARP graphics pipeline: unlocated vertex input\n";
      return NotImplemented;
    }
    // The D3D runtime has already matched semantics to input registers.
    for (std::uint32_t Row = 0; Row < Input.RowCount; ++Row) {
      std::uint32_t I = 0;
      while (I < Desc.ElementCount &&
             Desc.Elements[I].InputRegister != *Input.Location + Row)
        ++I;
      if (I == Desc.ElementCount) {
        llvm::errs() << "FeMe WARP graphics pipeline: vertex input "
                     << Input.SemanticName << Input.SemanticIndex + Row
                     << " has no input-layout element\n";
        return InvalidArgument;
      }
      Consumed[I] = true;
      Object.Elements[I].Location = *Input.Location + Row;
    }
  }
  std::uint32_t Count = 0;
  for (std::uint32_t I = 0; I < Desc.ElementCount; ++I)
    if (Consumed[I])
      Object.Elements[Count++] = Object.Elements[I];
  Object.ElementCount = Count;
  const feme::EntrySignature *PreGeometry = &*VertexSignature;
  llvm::StringRef PreGeometryName = "vertex";
  std::optional<feme::EntrySignature> HullSignature, DomainSignature;
  if (Object.Hull) {
    auto Hull = feme::graphics::getStageSignature(*Object.Hull->Stage);
    auto Domain = feme::graphics::getStageSignature(*Object.Domain->Stage);
    if (!Hull || !Domain) {
      llvm::consumeError(Hull.takeError());
      llvm::consumeError(Domain.takeError());
      llvm::errs() << "FeMe WARP graphics pipeline: missing stage signature\n";
      return InvalidArgument;
    }
    HullSignature = std::move(*Hull);
    DomainSignature = std::move(*Domain);
    if (auto Result = checkStageLinkage(*VertexSignature, *HullSignature,
                                        "vertex", "hull"))
      return Result;
    if (auto Result = checkStageLinkage(*HullSignature, *DomainSignature,
                                        "hull", "domain"))
      return Result;
    PreGeometry = &*DomainSignature;
    PreGeometryName = "domain";
  }
  std::optional<feme::EntrySignature> GeometrySignature;
  if (Object.Geometry) {
    auto Signature = feme::graphics::getStageSignature(*Object.Geometry->Stage);
    if (!Signature) {
      llvm::consumeError(Signature.takeError());
      llvm::errs() << "FeMe WARP graphics pipeline: missing stage signature\n";
      return InvalidArgument;
    }
    GeometrySignature = std::move(*Signature);
    if (auto Result = checkStageLinkage(*PreGeometry, *GeometrySignature,
                                        PreGeometryName, "geometry"))
      return Result;
  }
  const feme::EntrySignature &Last =
      GeometrySignature ? *GeometrySignature : *PreGeometry;
  if (auto Result = resolveStreamOutput(Object, Desc, Last))
    return Result;
  if (!Object.Pixel)
    return 0;
  auto PixelSignature = feme::graphics::getStageSignature(*Object.Pixel->Stage);
  if (!PixelSignature) {
    llvm::consumeError(PixelSignature.takeError());
    llvm::errs() << "FeMe WARP graphics pipeline: missing stage signature\n";
    return InvalidArgument;
  }
  return checkStageLinkage(Last, *PixelSignature,
                           GeometrySignature ? "geometry" : PreGeometryName,
                           "pixel");
}
// Blending needs a blendable target, logic ops an unsigned integer one, and
// dual-source factors a single target. Logic ops apply to every bound target,
// so targets must agree on them.
std::int32_t graphicsOutputMerger(GraphicsPipelineObject &Object,
                                  const FeMeWarpGraphicsPipelineDesc &Desc) {
  using feme::graphics::BlendState;
  if (Desc.AlphaToCoverage > 1)
    return InvalidArgument;
  Object.AlphaToCoverage = Desc.AlphaToCoverage != 0;
  bool AnyLogic = false, AllLogic = true, DualSource = false;
  for (std::uint32_t I = 0; I < Object.TargetCount; ++I) {
    Object.TargetFormats[I] = Desc.RenderTargetFormats[I];
    if (!Desc.RenderTargetFormats[I])
      continue;
    const auto &In = Desc.Blend[I];
    BlendState &Out = Object.Blends[I];
    if (auto Result = graphicsBlendState(In, Out))
      return Result;
    auto Format = graphicsTargetFormat(Desc.RenderTargetFormats[I]);
    bool Integer = feme::cpu::isIntegerColorAttachmentFormat(Format);
    if ((In.BlendEnable && (Integer || In.LogicOpEnable)) ||
        (In.LogicOpEnable &&
         !feme::cpu::isUnsignedIntegerColorAttachmentFormat(Format))) {
      llvm::errs() << "FeMe WARP graphics pipeline: target " << I
                   << " blend or logic op does not suit its format\n";
      return InvalidArgument;
    }
    if (In.LogicOpEnable) {
      if (AnyLogic &&
          Object.Logic != static_cast<feme::graphics::LogicOp>(In.LogicOp))
        AllLogic = false;
      AnyLogic = true;
      Object.Logic = static_cast<feme::graphics::LogicOp>(In.LogicOp);
    } else {
      AllLogic = false;
    }
    DualSource |=
        Out.BlendEnable &&
        llvm::any_of(std::array{Out.SrcColorFactor, Out.DstColorFactor,
                                Out.SrcAlphaFactor, Out.DstAlphaFactor},
                     isDualSourceFactor);
  }
  if (AnyLogic && !AllLogic) {
    llvm::errs() << "FeMe WARP graphics pipeline: mixed per-target logic ops "
                    "are not implemented\n";
    return NotImplemented;
  }
  if (DualSource && Object.TargetCount != 1) {
    llvm::errs() << "FeMe WARP graphics pipeline: dual-source blending "
                    "requires one render target\n";
    return InvalidArgument;
  }
  Object.LogicOpEnable = AnyLogic;
  return 0;
}

// Combines one pixel's samples into one value: Mode 1 takes each channel's
// minimum, 2 its maximum and 3 the mean.
template <typename T>
T resolveSamples(llvm::ArrayRef<T> Values, std::uint32_t Mode) {
  T Result = Values.front();
  for (T Value : Values.drop_front())
    Result = Mode == 1   ? std::min(Result, Value)
             : Mode == 2 ? std::max(Result, Value)
                         : Result + Value;
  if (Mode == 3)
    Result /= static_cast<T>(Values.size());
  return Result;
}

/// WARP's input-assembler primitive and vertex shader invocation counts for
/// one instance of \p Desc. Primitives containing a cut index are dropped;
/// list topologies resume right after the cut, while strips advance one
/// vertex at a time. Each assembled primitive queues its vertices into a
/// 512-entry batch, flushed before a primitive that does not fit and at the
/// end of the instance, and the vertex shader runs once per distinct index
/// value in a batch. Indices past the bound view read as zero.
struct InputAssemblyCounts {
  std::uint64_t Primitives = 0;
  std::uint64_t VertexInvocations = 0;
};

InputAssemblyCounts countInputAssembly(const FeMeWarpDrawDesc &Desc,
                                       std::optional<std::uint32_t> CutIndex) {
  constexpr std::uint32_t BatchSize = 512;
  const std::uint64_t Count = Desc.CountPerInstance;
  const std::uint32_t Stride = Desc.IndexFormat == DXGI_FORMAT_R16_UINT ? 2 : 4;
  const std::uint64_t Elements =
      Desc.Indexed && Desc.IndexData ? Desc.IndexSizeInBytes / Stride : 0;
  const auto *Bytes = static_cast<const std::uint8_t *>(Desc.IndexData);
  // The index value at position I, or nothing for a cut.
  auto Fetch = [&](std::uint64_t I) -> std::optional<std::uint32_t> {
    if (!Desc.Indexed)
      return static_cast<std::uint32_t>(I);
    std::uint64_t Offset = I + Desc.StartVertexOrIndex;
    if (Offset >= Elements)
      return 0u;
    std::uint32_t Value;
    if (Stride == 2) {
      std::uint16_t Narrow;
      std::memcpy(&Narrow, Bytes + Offset * 2, 2);
      Value = Narrow;
    } else {
      std::memcpy(&Value, Bytes + Offset * 4, 4);
    }
    if (CutIndex && Value == *CutIndex)
      return std::nullopt;
    return Value;
  };
  InputAssemblyCounts Result;
  std::vector<std::uint32_t> Batch;
  Batch.reserve(BatchSize);
  auto Flush = [&] {
    llvm::sort(Batch);
    Result.VertexInvocations +=
        std::unique(Batch.begin(), Batch.end()) - Batch.begin();
    Batch.clear();
  };
  // Assembles the primitive at positions First + Offsets[I]; returns the
  // offset of its first cut index, or N when it was assembled.
  auto Assemble = [&](std::uint64_t First, const std::uint32_t *Offsets,
                      std::uint32_t N) -> std::uint32_t {
    std::array<std::uint32_t, 32> Values;
    for (std::uint32_t I = 0; I < N; ++I) {
      auto Value = Fetch(First + Offsets[I]);
      if (!Value)
        return I;
      Values[I] = *Value;
    }
    if (N > BatchSize - Batch.size())
      Flush();
    Batch.insert(Batch.end(), Values.begin(), Values.begin() + N);
    ++Result.Primitives;
    return N;
  };
  static constexpr std::uint32_t Sequential[32] = {
      0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15,
      16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31};
  auto List = [&](std::uint32_t N) {
    for (std::uint64_t I = 0; I + N <= Count;) {
      std::uint32_t Cut = Assemble(I, Sequential, N);
      I += Cut == N ? N : Cut + 1;
    }
  };
  auto Strip = [&](std::uint32_t N) {
    for (std::uint64_t I = 0; I + N <= Count; ++I)
      Assemble(I, Sequential, N);
  };
  switch (Desc.Topology) {
  case 1: // POINTLIST
    List(1);
    break;
  case 2: // LINELIST
    List(2);
    break;
  case 3: // LINESTRIP
    Strip(2);
    break;
  case 4: // TRIANGLELIST
    List(3);
    break;
  case 5: // TRIANGLESTRIP
    Strip(3);
    break;
  case 6: { // TRIANGLEFAN
    // Each triangle is (v[i+1], v[i+2], v[0]) of its cut-free run.
    std::uint64_t Base = 0;
    for (std::uint64_t I = 0; I < Count; ++I) {
      if (!Fetch(I)) {
        Base = I + 1;
        continue;
      }
      if (I < Base + 2)
        continue;
      const std::uint32_t Offsets[3] = {std::uint32_t(I - 1), std::uint32_t(I),
                                        std::uint32_t(Base)};
      Assemble(0, Offsets, 3);
    }
    break;
  }
  case 10: // LINELIST_ADJ
    List(4);
    break;
  case 11: // LINESTRIP_ADJ
    Strip(4);
    break;
  case 12: // TRIANGLELIST_ADJ
    List(6);
    break;
  case 13: { // TRIANGLESTRIP_ADJ
    // An eight-entry queue of positions: a full queue assembles one
    // triangle and keeps six entries, and a cut or the end of the draw
    // assembles a last triangle from six or seven queued entries.
    std::array<std::uint32_t, 8> Queue;
    std::uint32_t Queued = 0;
    auto Emit = [&](std::array<std::uint32_t, 6> Offsets) {
      Assemble(0, Offsets.data(), 6);
    };
    auto Reset = [&] {
      if (Queued >= 6)
        Emit({Queue[0], Queue[1], Queue[2], Queue[3], Queue[4], Queue[5]});
      Queued = 0;
    };
    for (std::uint32_t I = 0; I < Count; ++I) {
      if (!Fetch(I)) {
        Reset();
        continue;
      }
      Queue[Queued++] = I;
      if (Queued == 8) {
        Emit({Queue[0], Queue[1], Queue[2], Queue[3], Queue[4], Queue[6]});
        Queue = {Queue[2], Queue[0], Queue[4], Queue[5],
                 Queue[6], Queue[7], 0,        0};
        Queued = 6;
      }
    }
    Reset();
    break;
  }
  default: // 1 to 32 control point patch lists.
    List(Desc.Topology - 32);
    break;
  }
  Flush();
  return Result;
}
} // namespace

// The channel width of an SNORM color format, or 0.
static unsigned snormChannelBits(feme::cpu::ResourceFormat Format) {
  using feme::cpu::ResourceFormat;
  switch (Format) {
  case ResourceFormat::R8G8B8A8_SNORM:
  case ResourceFormat::R8G8_SNORM:
  case ResourceFormat::R8_SNORM:
    return 8;
  case ResourceFormat::R16G16B16A16_SNORM:
  case ResourceFormat::R16G16_SNORM:
  case ResourceFormat::R16_SNORM:
    return 16;
  default:
    return 0;
  }
}

std::int32_t FeMeWarpResolveTexels(const FeMeWarpResolveDesc *Desc) {
  if (!Desc || Desc->Size != sizeof(*Desc) || !Desc->Source ||
      !Desc->Destination || Desc->Mode < 1 || Desc->Mode > 3 ||
      !llvm::is_contained({1u, 2u, 4u, 8u, 16u}, Desc->SampleCount)) {
    llvm::errs() << "FeMe WARP resolve: invalid descriptor\n";
    return InvalidArgument;
  }
  const std::uint32_t Samples = Desc->SampleCount;
  auto Depth = graphicsDepthFormat(Desc->Format);
  bool IsDepth = Depth != feme::cpu::ResourceFormat::Unknown;
  auto Color = IsDepth ? feme::cpu::ResourceFormat::Unknown
                       : graphicsTargetFormat(Desc->Format);
  std::uint32_t Texel = IsDepth ? graphicsDepthTexelSize(Desc->Format)
                                : graphicsTargetTexelSize(Color);
  if (!Texel ||
      std::uint64_t(Desc->Width) * Texel * Samples > Desc->SourceRowPitch ||
      std::uint64_t(Desc->Width) * Texel > Desc->DestinationRowPitch) {
    llvm::errs() << "FeMe WARP resolve: unsupported format or pitch\n";
    return Texel ? InvalidArgument : NotImplemented;
  }
  const bool Integer = !IsDepth && feme::cpu::isIntegerResourceFormat(Color);
  for (std::uint32_t Y = 0; Y < Desc->Height; ++Y) {
    const std::uint8_t *SrcRow =
        Desc->Source + std::uint64_t(Y) * Desc->SourceRowPitch;
    std::uint8_t *DstRow =
        Desc->Destination + std::uint64_t(Y) * Desc->DestinationRowPitch;
    for (std::uint32_t X = 0; X < Desc->Width; ++X) {
      const std::uint8_t *Pixel = SrcRow + std::uint64_t(X) * Samples * Texel;
      llvm::MutableArrayRef<std::uint8_t> Out(DstRow + std::uint64_t(X) * Texel,
                                              Texel);
      llvm::Error Error = llvm::Error::success();
      if (IsDepth) {
        std::array<double, 16> Depths{};
        std::array<std::uint32_t, 16> Stencils{};
        for (std::uint32_t S = 0; S < Samples && !Error; ++S) {
          llvm::ArrayRef<std::uint8_t> In(Pixel + S * Texel, Texel);
          Error = feme::graphics::unpackDepth(Depth, In, Depths[S]);
          if (!Error && graphicsDepthHasStencil(Desc->Format))
            Error = feme::graphics::unpackStencil(Depth, In, Stencils[S]);
        }
        if (!Error) {
          double Value = resolveSamples(llvm::ArrayRef(Depths.data(), Samples),
                                        Desc->Mode);
          Error = feme::graphics::packDepthClear(Depth, Value, Out);
        }
        // The mean of stencil values has no meaning; it keeps sample 0.
        if (!Error && graphicsDepthHasStencil(Desc->Format))
          Error = feme::graphics::packStencilClear(
              Depth,
              Desc->Mode == 3
                  ? Stencils[0]
                  : resolveSamples(llvm::ArrayRef(Stencils.data(), Samples),
                                   Desc->Mode),
              Out);
      } else {
        std::array<std::array<double, 16>, 4> Channels{};
        for (std::uint32_t S = 0; S < Samples && !Error; ++S) {
          std::array<double, 4> Value{};
          Error = feme::graphics::unpackColor(
              Color, llvm::ArrayRef(Pixel + S * Texel, Texel), Value);
          for (unsigned C = 0; C < 4; ++C)
            Channels[C][S] = Value[C];
        }
        if (!Error) {
          std::array<double, 4> Value{};
          std::array<unsigned, 4> UnormBits =
              feme::graphics::unormChannelBits(Color);
          unsigned SnormBits = snormChannelBits(Color);
          for (unsigned C = 0; C < 4; ++C) {
            // Like stock, UNORM means average the stored codes and round
            // half up.
            if (Desc->Mode == 3 && UnormBits[C]) {
              double Max = double((1u << UnormBits[C]) - 1u);
              std::uint64_t Sum = 0;
              for (std::uint32_t S = 0; S < Samples; ++S)
                Sum += std::uint64_t(std::nearbyint(Channels[C][S] * Max));
              Value[C] = double((Sum + Samples / 2) / Samples) / Max;
              continue;
            }
            // Like stock, SNORM means sum the decoded singles in order, scale
            // by the reciprocal count and round the code to nearest even.
            if (Desc->Mode == 3 && SnormBits) {
              float Max = float((1u << (SnormBits - 1)) - 1u);
              float Sum = 0.0f;
              for (std::uint32_t S = 0; S < Samples; ++S)
                Sum +=
                    float(std::nearbyint(Channels[C][S] * Max)) * (1.0f / Max);
              Sum *= 1.0f / float(Samples);
              Value[C] =
                  double(std::nearbyint(std::clamp(Sum, -1.0f, 1.0f) * Max)) /
                  double(Max);
              continue;
            }
            Value[C] = resolveSamples(
                llvm::ArrayRef(Channels[C].data(), Samples), Desc->Mode);
            if (Integer)
              Value[C] = std::trunc(Value[C]);
          }
          feme::graphics::quantizeUnormSinglePrecision(Color, Value);
          Error = feme::graphics::packClearColor(Color, Value, Out);
        }
      }
      if (Error) {
        llvm::logAllUnhandledErrors(std::move(Error), llvm::errs(),
                                    "FeMe WARP resolve: ");
        return NotImplemented;
      }
    }
  }
  return 0;
}

// Admits the storage one mesh workgroup runs in, which draws reuse: the
// amplification payload, both stages' groupshared memory, and per-vertex and
// per-primitive output rows (each holds every output element) plus indices.
static std::int32_t admitMeshStorage(GraphicsPipelineObject &Object,
                                     const FeMeWarpMemoryCallbacks *Callbacks) {
  auto Signature = feme::graphics::getStageSignature(*Object.Mesh->Stage);
  if (!Signature) {
    llvm::consumeError(Signature.takeError());
    llvm::errs() << "FeMe WARP graphics pipeline: missing stage signature\n";
    return InvalidArgument;
  }
  std::uint64_t RowBytes = 0;
  for (const auto &Element : Signature->Elements)
    if (Element.Direction == feme::SignatureDirection::Output)
      RowBytes += std::uint64_t(Element.RowCount) * 16;
  const auto &Mesh = Object.MeshState;
  std::uint64_t Bytes =
      Object.PayloadBytes + Object.Mesh->Stage->GroupSharedReqs.Size +
      (Object.Amplification ? Object.Amplification->Stage->GroupSharedReqs.Size
                            : 0) +
      std::uint64_t(Mesh.MaxOutputVertices + Mesh.MaxOutputPrimitives) *
          RowBytes +
      std::uint64_t(Mesh.MaxOutputPrimitives) * 3 * sizeof(std::uint32_t);
  if (auto Result = Object.MeshCharge.reserve(Callbacks, Bytes)) {
    llvm::errs() << "FeMe WARP graphics pipeline: mesh storage admission "
                    "failed\n";
    return Result;
  }
  return 0;
}

std::int32_t
FeMeWarpCreateGraphicsPipeline(void *VertexShader, void *PixelShader,
                               const FeMeWarpGraphicsPipelineDesc *Desc,
                               void **Pipeline) {
  if (Pipeline)
    *Pipeline = nullptr;
  if (!Desc || !Pipeline || Desc->Size != sizeof(*Desc) ||
      !VertexShader == !Desc->MeshShader ||
      (Desc->AmplificationShader && !Desc->MeshShader) ||
      (Desc->MeshShader &&
       (Desc->GeometryShader || Desc->HullShader ||
        Desc->HullPatchConstantShader || Desc->DomainShader ||
        Desc->ElementCount || Desc->StreamOutputEntryCount ||
        Desc->RasterizedStream)) ||
      Desc->Raster.Size != sizeof(Desc->Raster) || Desc->Raster.Cull > 2 ||
      Desc->Raster.FrontCounterClockwise > 1 || Desc->Raster.Wireframe > 1 ||
      Desc->Raster.DepthClamp > 1 || Desc->Raster.LineMode > 3 ||
      !llvm::is_contained({1u, 2u, 4u, 8u, 16u}, Desc->Raster.SampleCount) ||
      Desc->Raster.CenterPattern > 1 || Desc->Raster.Conservative > 1 ||
      !llvm::is_contained({0u, 1u, 2u, 4u, 8u, 16u},
                          Desc->Raster.ForcedSampleCount) ||
      Desc->StripCut > 2 || Desc->ElementCount > FeMeWarpMaxInputElements ||
      (Desc->ElementCount && !Desc->Elements) || Desc->DepthEnable > 1 ||
      Desc->DepthWrite > 1 || Desc->DepthFunc < 1 || Desc->DepthFunc > 8 ||
      Desc->StencilEnable > 1 || Desc->StencilReadMask > 0xff ||
      Desc->StencilWriteMask > 0xff || Desc->BackStencilReadMask > 0xff ||
      Desc->BackStencilWriteMask > 0xff ||
      (Desc->Flags & ~FeMeWarpPipelineKnownFlags) ||
      (Desc->RasterizedStream > 3 &&
       Desc->RasterizedStream != FeMeWarpNoRasterizedStream) ||
      (!Desc->GeometryShader && Desc->RasterizedStream &&
       Desc->RasterizedStream != FeMeWarpNoRasterizedStream) ||
      llvm::any_of(std::array{Desc->FrontFace, Desc->BackFace},
                   [](const FeMeWarpStencilFace &Face) {
                     return Face.FailOp < 1 || Face.FailOp > 8 ||
                            Face.DepthFailOp < 1 || Face.DepthFailOp > 8 ||
                            Face.PassOp < 1 || Face.PassOp > 8 ||
                            Face.Func < 1 || Face.Func > 8;
                   })) {
    llvm::errs() << "FeMe WARP compiler: invalid graphics pipeline "
                    "descriptor\n";
    return InvalidArgument;
  }
  auto *Vertex =
      VertexShader ? static_cast<CompiledShader *>(VertexShader)->Storage.get()
                   : nullptr;
  auto *Pixel = PixelShader
                    ? static_cast<CompiledShader *>(PixelShader)->Storage.get()
                    : nullptr;
  auto *Geometry =
      Desc->GeometryShader
          ? static_cast<CompiledShader *>(Desc->GeometryShader)->Storage.get()
          : nullptr;
  auto Borrowed = [](void *Shader) -> SharedShader * {
    return Shader ? static_cast<CompiledShader *>(Shader)->Storage.get()
                  : nullptr;
  };
  auto *Hull = Borrowed(Desc->HullShader);
  auto *PatchConstant = Borrowed(Desc->HullPatchConstantShader);
  auto *Domain = Borrowed(Desc->DomainShader);
  auto *Mesh = Borrowed(Desc->MeshShader);
  auto *Amplification = Borrowed(Desc->AmplificationShader);
  if ((Vertex && Vertex->Stage->getStage() != feme::ShaderStage::Vertex) ||
      (Mesh && Mesh->Stage->getStage() != feme::ShaderStage::Mesh) ||
      (Amplification &&
       Amplification->Stage->getStage() != feme::ShaderStage::Amplification) ||
      (Pixel && Pixel->Stage->getStage() != feme::ShaderStage::Fragment) ||
      (Geometry &&
       Geometry->Stage->getStage() != feme::ShaderStage::Geometry) ||
      bool(Hull) != bool(PatchConstant) || bool(Hull) != bool(Domain) ||
      (Hull && (Hull->Stage->getStage() != feme::ShaderStage::Hull ||
                PatchConstant->Stage->getStage() != feme::ShaderStage::Hull ||
                Domain->Stage->getStage() != feme::ShaderStage::Domain))) {
    llvm::errs() << "FeMe WARP compiler: graphics pipeline requires vertex, "
                    "hull, domain, geometry, mesh, amplification and pixel "
                    "stages\n";
    return InvalidArgument;
  }
  std::optional<feme::warp::MeshStageState> MeshState, AmplificationState;
  if (Mesh) {
    auto Words = [](const SharedShader *Shader) {
      auto GroupSize = Shader->Stage->getGroupSize();
      return std::array<std::uint32_t, 3>{GroupSize[0], GroupSize[1],
                                          GroupSize[2]};
    };
    MeshState = feme::warp::decodeMeshStageState(Words(Mesh), false);
    if (Amplification)
      AmplificationState =
          feme::warp::decodeMeshStageState(Words(Amplification), true);
    if (!MeshState || (Amplification && !AmplificationState)) {
      llvm::errs() << "FeMe WARP compiler: invalid mesh stage state\n";
      return InvalidArgument;
    }
  }
  std::optional<feme::graphics::TessellationState> Tessellation;
  if (Hull) {
    auto Words = [](const SharedShader *Shader) {
      auto GroupSize = Shader->Stage->getGroupSize();
      return std::array<std::uint32_t, 3>{GroupSize[0], GroupSize[1],
                                          GroupSize[2]};
    };
    Tessellation = feme::warp::decodeTessellationState(Words(Hull), false);
    auto PatchState =
        feme::warp::decodeTessellationState(Words(PatchConstant), false);
    auto DomainState = feme::warp::decodeTessellationState(Words(Domain), true);
    if (!Tessellation || !PatchState || !DomainState ||
        Words(Hull) != Words(PatchConstant) ||
        DomainState->Domain != Tessellation->Domain) {
      llvm::errs() << "FeMe WARP compiler: invalid tessellation stage state\n";
      return InvalidArgument;
    }
    // Stock WARP runs the D3D11 reference tessellator; the input control
    // point count comes from each draw's patch-list topology.
    Tessellation->D3DReference = true;
  }
  std::optional<feme::graphics::GeometryState> GeometryState;
  if (Geometry) {
    auto GroupSize = Geometry->Stage->getGroupSize();
    GeometryState = feme::warp::decodeGeometryState(
        {GroupSize[0], GroupSize[1], GroupSize[2]});
    if (!GeometryState) {
      llvm::errs() << "FeMe WARP compiler: invalid geometry stage state\n";
      return InvalidArgument;
    }
  }
  // Graphics stages bind through materialized heaps, with runtime-sized
  // ranges sized by the driver per draw, as compute does. Inline root
  // constants are a native layout D3D input never produces (root constants
  // arrive as constant buffers).
  auto BindingsSupported = [](const SharedShader *Shader) {
    if (!Shader)
      return true;
    const auto &Info = Shader->Stage->getResourceInfo();
    return !Info.RootConstantSize;
  };
  std::uint32_t TargetCount = 0;
  bool FormatsSupported = true;
  for (std::uint32_t I = 0; I < FeMeWarpMaxRenderTargets; ++I)
    if (Desc->RenderTargetFormats[I]) {
      TargetCount = I + 1;
      FormatsSupported &= isGraphicsTargetFormat(Desc->RenderTargetFormats[I]);
    }
  bool Target = TargetCount != 0;
  bool DepthTarget = Desc->DepthStencilFormat != 0;
  // Render targets need a pixel shader; without one, only depth-stencil
  // work remains. A pipeline with neither runs its pixel shader for UAVs,
  // a mesh pipeline without one runs its mesh and amplification shaders for
  // UAVs, and a vertex-only pipeline rasterizes nothing.
  if (!BindingsSupported(Vertex) || !BindingsSupported(Pixel) ||
      !BindingsSupported(Mesh) || !BindingsSupported(Amplification) ||
      !BindingsSupported(Geometry) || !BindingsSupported(Hull) ||
      !BindingsSupported(PatchConstant) || !BindingsSupported(Domain) ||
      (Target && (!Pixel || !FormatsSupported)) ||
      (DepthTarget && graphicsDepthFormat(Desc->DepthStencilFormat) ==
                          feme::cpu::ResourceFormat::Unknown) ||
      (!Target && !DepthTarget && !Pixel && !Mesh &&
       !Desc->StreamOutputEntryCount &&
       Desc->RasterizedStream != FeMeWarpNoRasterizedStream)) {
    llvm::errs() << "FeMe WARP compiler: graphics pipeline shape is not "
                    "implemented\n";
    return NotImplemented;
  }
  for (std::uint32_t I = 0; I < Desc->ElementCount; ++I) {
    const auto &Element = Desc->Elements[I];
    if (Element.PerInstance > 1 ||
        Element.InputSlot >= FeMeWarpMaxVertexBuffers ||
        (!Element.PerInstance && Element.InstanceDataStepRate)) {
      llvm::errs() << "FeMe WARP compiler: invalid input element\n";
      return InvalidArgument;
    }
    if (!isGraphicsVertexFormat(Element.Format)) {
      llvm::errs() << "FeMe WARP compiler: vertex format " << Element.Format
                   << " is not implemented\n";
      return NotImplemented;
    }
  }
  const auto *Callbacks = (Vertex ? Vertex : Mesh)->Charge.callbacks();
  CompilerMemoryLease Charge;
  if (auto Admitted = Charge.reserve(Callbacks, sizeof(GraphicsPipelineObject)))
    return Admitted;
  auto Object = std::unique_ptr<GraphicsPipelineObject>(
      new (std::nothrow)
          GraphicsPipelineObject(std::move(Charge), Vertex, Pixel, Geometry));
  if (!Object) {
    llvm::errs() << "FeMe WARP compiler: graphics pipeline allocation failed\n";
    return OutOfMemory;
  }
  if (Mesh) {
    Object->Mesh = Mesh;
    Object->Amplification = Amplification;
    Object->MeshState = MeshState->Mesh;
    Object->MeshThreads = MeshState->Threads;
    if (AmplificationState) {
      Object->AmplificationThreads = AmplificationState->Threads;
      Object->PayloadBytes =
          std::max(AmplificationState->PayloadBytes, MeshState->PayloadBytes);
    }
    if (auto Result = admitMeshStorage(*Object, Callbacks))
      return Result;
  }
  for (std::uint32_t I = 0; I < Desc->ElementCount; ++I) {
    const auto &Element = Desc->Elements[I];
    Object->Elements[I] = {0, typedBufferFormat(Element.Format),
                           Element.InputSlot, Element.AlignedByteOffset,
                           graphicsVertexChannels(Element.Format)};
  }
  if (GeometryState)
    Object->GeometryState = *GeometryState;
  if (Tessellation) {
    Object->Hull = Hull;
    Object->PatchConstant = PatchConstant;
    Object->Domain = Domain;
    Object->Tessellation = *Tessellation;
  }
  if (auto Result = linkGraphicsInputs(*Object, *Desc))
    return Result;
  // One slot advances at one rate, which the D3D12 runtime already enforces
  // before the driver sees the layout.
  for (std::uint32_t I = 0; I < Desc->ElementCount; ++I) {
    const auto &Element = Desc->Elements[I];
    auto &Slot = Object->Slots[Element.InputSlot];
    bool PerInstance = Element.PerInstance != 0;
    if (Slot.Used && (Slot.PerInstance != PerInstance ||
                      Slot.StepRate != Element.InstanceDataStepRate)) {
      llvm::errs() << "FeMe WARP compiler: mixed-rate vertex slot\n";
      return InvalidArgument;
    }
    Slot = {true, PerInstance, Element.InstanceDataStepRate};
  }
  using namespace feme::graphics;
  constexpr CullMode Culls[] = {CullMode::None, CullMode::Front,
                                CullMode::Back};
  Object->Raster.Cull = Culls[Desc->Raster.Cull];
  Object->Raster.Front = Desc->Raster.FrontCounterClockwise
                             ? FrontFace::CounterClockwise
                             : FrontFace::Clockwise;
  // D3D always clamps depth to the viewport range, even with depth clipping
  // enabled, so clipping and clamping are independent.
  Object->Raster.DepthClampEnable = true;
  Object->Raster.DepthClipEnable = Desc->Raster.DepthClamp == 0;
  if (Desc->DepthBias != 0.0f || Desc->SlopeScaledDepthBias != 0.0f) {
    Object->Raster.DepthBiasEnable = true;
    Object->Raster.DepthBiasConstantFactor = Desc->DepthBias;
    Object->Raster.DepthBiasClamp = Desc->DepthBiasClamp;
    Object->Raster.DepthBiasSlopeFactor = Desc->SlopeScaledDepthBias;
  }
  // D3D rasterizes aliased lines with the diamond-exit rule; wireframe
  // triangles draw their edges as lines of the same mode.
  constexpr LineRasterizationMode LineModes[] = {
      LineRasterizationMode::D3DAliased, LineRasterizationMode::D3DAntialiased,
      LineRasterizationMode::D3DQuadrilateral,
      LineRasterizationMode::D3DQuadrilateralNarrow};
  Object->Raster.LineMode = LineModes[Desc->Raster.LineMode];
  if (Desc->Raster.Wireframe)
    Object->Raster.Polygon = PolygonMode::Line;
  if (Desc->RasterizedStream == FeMeWarpNoRasterizedStream)
    Object->Raster.DiscardEnable = true;
  else
    Object->Raster.RasterizationStream = Desc->RasterizedStream;
  Object->SampleMask = Desc->Raster.SampleMask;
  Object->SampleCount = Desc->Raster.SampleCount;
  Object->CenterPattern = Desc->Raster.CenterPattern != 0;
  Object->ForcedSampleCount = Desc->Raster.ForcedSampleCount;
  Object->Conservative = Desc->Raster.Conservative != 0;
  Object->TargetCount = TargetCount;
  if (auto Result = graphicsOutputMerger(*Object, *Desc))
    return Result;
  Object->DepthFormat = Desc->DepthStencilFormat;
  if (DepthTarget) {
    Object->Depth.TestEnable = Desc->DepthEnable != 0;
    Object->Depth.WriteEnable = Desc->DepthEnable && Desc->DepthWrite;
    Object->Depth.Compare = static_cast<CompareOp>(Desc->DepthFunc - 1);
    Object->Depth.SinglePrecisionUnorm = true;
    // WARP ignores the bounds test unless the depth or stencil test is on.
    Object->Depth.BoundsTestEnable = Desc->DepthBoundsTestEnable &&
                                     (Desc->DepthEnable || Desc->StencilEnable);
    Object->Depth.Direct3DBounds = true;
    Object->Stencil.TestEnable =
        Desc->StencilEnable &&
        graphicsDepthHasStencil(Desc->DepthStencilFormat);
    for (auto [Face, Source, ReadMask, WriteMask] :
         {std::tuple{&Object->Stencil.Front, &Desc->FrontFace,
                     Desc->StencilReadMask, Desc->StencilWriteMask},
          std::tuple{&Object->Stencil.Back, &Desc->BackFace,
                     Desc->BackStencilReadMask, Desc->BackStencilWriteMask}}) {
      Face->Compare = static_cast<CompareOp>(Source->Func - 1);
      Face->FailOp = static_cast<StencilOp>(Source->FailOp - 1);
      Face->DepthFailOp = static_cast<StencilOp>(Source->DepthFailOp - 1);
      Face->PassOp = static_cast<StencilOp>(Source->PassOp - 1);
      Face->CompareMask = static_cast<std::uint8_t>(ReadMask);
      Face->WriteMask = static_cast<std::uint8_t>(WriteMask);
    }
  }
  Object->StripCut = Desc->StripCut;
  Object->AllowPreSM69OpacityMicromaps =
      Desc->Flags & FeMeWarpPipelineRayQueryPreSM69OpacityMicromaps;
  if (Desc->ViewInstanceCount > 4) {
    llvm::errs() << "FeMe WARP graphics pipeline: more than four views\n";
    return InvalidArgument;
  }
  Object->ViewCount = Desc->ViewInstanceCount;
  for (std::uint32_t View = 0; View < Object->ViewCount; ++View)
    Object->ViewLocations[View] = {Desc->ViewInstanceLocations[View][0],
                                   Desc->ViewInstanceLocations[View][1]};
  Object->ViewMasking = Desc->ViewInstanceMasking != 0;
  *Pipeline = Object.release();
  return 0;
}

std::int32_t FeMeWarpRetainGraphicsPipeline(void *Pipeline, void **Retained) {
  if (Retained)
    *Retained = nullptr;
  if (!Pipeline || !Retained) {
    llvm::errs() << "FeMe WARP compiler: invalid graphics retain input\n";
    return InvalidArgument;
  }
  static_cast<GraphicsPipelineObject *>(Pipeline)->References.fetch_add(
      1, std::memory_order_relaxed);
  *Retained = Pipeline;
  return 0;
}

void FeMeWarpDestroyGraphicsPipeline(void *Pipeline) {
  if (!Pipeline)
    return;
  auto *Object = static_cast<GraphicsPipelineObject *>(Pipeline);
  if (Object->References.fetch_sub(1, std::memory_order_acq_rel) != 1)
    return;
  CompilerMemoryLease Charge(std::move(Object->Charge));
  delete Object;
}

static SharedShader *graphicsStage(void *Pipeline, std::uint32_t Stage) {
  if (!Pipeline || Stage > 7)
    return nullptr;
  auto &Object = *static_cast<GraphicsPipelineObject *>(Pipeline);
  SharedShader *Stages[] = {Object.Vertex.get(),        Object.Pixel.get(),
                            Object.Geometry.get(),      Object.Hull.get(),
                            Object.PatchConstant.get(), Object.Domain.get(),
                            Object.Amplification.get(), Object.Mesh.get()};
  return Stages[Stage];
}

// A depth-only pipeline's absent pixel stage, an absent geometry, hull,
// domain, amplification or mesh stage, or a mesh pipeline's absent vertex
// stage binds nothing.
static bool absentPixelStage(void *Pipeline, std::uint32_t Stage) {
  return Pipeline && Stage <= 7 &&
         (Stage || static_cast<GraphicsPipelineObject *>(Pipeline)->Mesh) &&
         !graphicsStage(Pipeline, Stage);
}

std::int32_t
FeMeWarpGetGraphicsBindingRequirement(void *Pipeline, std::uint32_t Stage,
                                      std::uint32_t Index,
                                      FeMeWarpBindingRequirement *Requirement) {
  if (absentPixelStage(Pipeline, Stage) && Requirement &&
      Requirement->Size == sizeof(*Requirement))
    return 1;
  auto *Shader = graphicsStage(Pipeline, Stage);
  if (!Shader || !Requirement || Requirement->Size != sizeof(*Requirement)) {
    llvm::errs() << "FeMe WARP graphics bindings: invalid input\n";
    return InvalidArgument;
  }
  return Shader->getBindings().getRequirement(Index, Requirement);
}

std::int32_t FeMeWarpValidateGraphicsRootBufferAddress(
    void *Pipeline, std::uint32_t Stage, std::uint32_t Namespace,
    std::uint32_t Space, std::uint32_t Register, std::uint64_t Address) {
  if (absentPixelStage(Pipeline, Stage) && Namespace >= 1 && Namespace <= 3 &&
      !(Address % (Namespace == 3 ? 256 : 4)))
    return 0;
  auto *Shader = graphicsStage(Pipeline, Stage);
  if (!Shader || Namespace < 1 || Namespace > 3 ||
      Address % (Namespace == 3 ? 256 : 4)) {
    llvm::errs() << "FeMe WARP graphics root buffer: invalid input\n";
    return InvalidArgument;
  }
  return Shader->getBindings().validateRootBufferAddress(Namespace, Space,
                                                         Register, Address);
}

static bool validDispatchInputs(const FeMeWarpDispatchDesc *Desc);
static std::int32_t prepareStageBindings(
    const feme::cpu::ResourceInfoView &Info, const FeMeWarpDispatchDesc *Desc,
    CompilerDispatchWorkspace *Workspace, CompilerDispatchWorkspace &Storage,
    std::atomic<std::int32_t> &AccessFailure,
    feme::cpu::DispatchResources &Resources);

std::int32_t FeMeWarpDrawGraphics(void *Pipeline,
                                  const FeMeWarpDrawDesc *Desc) {
  if (!Pipeline || !Desc || Desc->Size != sizeof(*Desc) ||
      Desc->Version != FeMeWarpCompilerBridgeVersion ||
      Desc->VertexBufferCount > FeMeWarpMaxVertexBuffers ||
      (Desc->VertexBufferCount && !Desc->VertexBuffers) || Desc->Indexed > 1 ||
      Desc->DepthStencilReadOnly > 3 || Desc->StencilRef > 0xff ||
      Desc->BackStencilRef > 0xff || Desc->OverrideDepthBias > 1 ||
      (Desc->StripCut > 2 && Desc->StripCut != FeMeWarpPipelineStripCut) ||
      Desc->ViewportCount > FeMeWarpMaxViewports ||
      Desc->ScissorCount > FeMeWarpMaxViewports) {
    llvm::errs() << "FeMe WARP graphics draw: invalid descriptor\n";
    return InvalidArgument;
  }
  for (const auto *Stage :
       {Desc->VertexBindings, Desc->PixelBindings, Desc->GeometryBindings,
        Desc->HullBindings, Desc->HullPatchConstantBindings,
        Desc->DomainBindings, Desc->MeshBindings, Desc->AmplificationBindings})
    if (Stage && (!validDispatchInputs(Stage) ||
                  (Stage->ExecutionFlags &
                   ~FeMeWarpDispatchBindingScopedBufferValidation) ||
                  Stage->ValidateDescriptorBinding)) {
      llvm::errs() << "FeMe WARP graphics draw: invalid stage bindings\n";
      return InvalidArgument;
    }
  const auto &Object = *static_cast<GraphicsPipelineObject *>(Pipeline);
  // Like stock WARP, a DispatchMesh with any zero dimension does nothing.
  const bool MeshDraw = bool(Object.Mesh);
  if (MeshDraw ? !Desc->MeshGroupCount[0] || !Desc->MeshGroupCount[1] ||
                     !Desc->MeshGroupCount[2]
               : !Desc->CountPerInstance || !Desc->InstanceCount)
    return 0;
  using namespace feme::graphics;
  PrimitiveTopology Topology = PrimitiveTopology::TriangleList;
  switch (MeshDraw ? 4 : Desc->Topology) {
  case 1: // D3D_PRIMITIVE_TOPOLOGY_POINTLIST
    Topology = PrimitiveTopology::PointList;
    break;
  case 2: // D3D_PRIMITIVE_TOPOLOGY_LINELIST
    Topology = PrimitiveTopology::LineList;
    break;
  case 3: // D3D_PRIMITIVE_TOPOLOGY_LINESTRIP
    Topology = PrimitiveTopology::LineStrip;
    break;
  case 4: // D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST
    Topology = PrimitiveTopology::TriangleList;
    break;
  case 5: // D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP
    Topology = PrimitiveTopology::TriangleStrip;
    break;
  case 6: // D3D_PRIMITIVE_TOPOLOGY_TRIANGLEFAN
    Topology = PrimitiveTopology::TriangleFan;
    break;
  case 10: // D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ
    Topology = PrimitiveTopology::LineListWithAdjacency;
    break;
  case 11: // D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ
    Topology = PrimitiveTopology::LineStripWithAdjacency;
    break;
  case 12: // D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ
    Topology = PrimitiveTopology::TriangleListWithAdjacency;
    break;
  case 13: // D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ
    Topology = PrimitiveTopology::TriangleStripWithAdjacency;
    break;
  default:
    // D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST (33) through
    // D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST (64).
    if (Desc->Topology >= 33 && Desc->Topology <= 64) {
      Topology = PrimitiveTopology::PatchList;
      break;
    }
    llvm::errs() << "FeMe WARP graphics draw: topology is not implemented\n";
    return NotImplemented;
  }
  // A tessellation pipeline draws patch lists and only patch lists.
  if ((Topology == PrimitiveTopology::PatchList) != bool(Object.Hull)) {
    llvm::errs() << "FeMe WARP graphics draw: topology does not match the "
                    "pipeline's tessellation stages\n";
    return InvalidArgument;
  }
  // Absent targets of the pipeline's shape write nothing.
  bool HasTarget = false;
  for (std::uint32_t I = 0; I < FeMeWarpMaxRenderTargets; ++I) {
    const auto &View = Desc->RenderTargets[I];
    if (!View.Data)
      continue;
    if (I >= Object.TargetCount || !Object.TargetFormats[I])
      continue;
    std::uint64_t TexelSize =
        graphicsTargetTexelSize(graphicsTargetFormat(Object.TargetFormats[I]));
    if (View.Format != Object.TargetFormats[I] || !View.Width || !View.Height ||
        View.SampleCount != Object.SampleCount ||
        View.RowPitch != View.Width * TexelSize * View.SampleCount ||
        !View.ArraySize ||
        View.SizeInBytes <
            std::uint64_t(View.RowPitch) * View.Height * View.ArraySize) {
      llvm::errs() << "FeMe WARP graphics draw: render target " << I
                   << " does not match the pipeline\n";
      return InvalidArgument;
    }
    HasTarget = true;
  }
  bool HasDepth = Object.DepthFormat && Desc->DepthStencil;
  // Like stock, a pipeline whose targets are not bound still rasterizes and
  // runs its pixel shader, drawing as a target-less pipeline. Without a
  // viewport every scissor is empty, so nothing is rasterized but the
  // earlier stages still run.
  RasterState Raster = Object.Raster;
  if (Desc->OverrideDepthBias) {
    Raster.DepthBiasEnable =
        Desc->DepthBias[0] != 0.0f || Desc->DepthBias[2] != 0.0f;
    Raster.DepthBiasConstantFactor = Desc->DepthBias[0];
    Raster.DepthBiasClamp = Desc->DepthBias[1];
    Raster.DepthBiasSlopeFactor = Desc->DepthBias[2];
  }
  auto DepthFormat = graphicsDepthFormat(Object.DepthFormat);
  if (HasDepth && (Desc->DepthStencilFormat != Object.DepthFormat ||
                   !Desc->DepthStencilWidth || !Desc->DepthStencilHeight ||
                   Desc->DepthStencilSampleCount != Object.SampleCount ||
                   Desc->DepthStencilRowPitch !=
                       Desc->DepthStencilWidth *
                           graphicsDepthTexelSize(Object.DepthFormat) *
                           Desc->DepthStencilSampleCount ||
                   Desc->DepthStencilSizeInBytes <
                       std::uint64_t(Desc->DepthStencilRowPitch) *
                           Desc->DepthStencilHeight)) {
    llvm::errs() << "FeMe WARP graphics draw: depth-stencil target does not "
                    "match the pipeline\n";
    return InvalidArgument;
  }
  IndexBufferBinding Index;
  std::optional<std::uint32_t> CutIndex;
  if (Desc->Indexed && !MeshDraw) {
    if (Desc->IndexFormat == DXGI_FORMAT_R16_UINT)
      Index.Type = IndexType::UInt16;
    else if (Desc->IndexFormat == DXGI_FORMAT_R32_UINT)
      Index.Type = IndexType::UInt32;
    else {
      llvm::errs() << "FeMe WARP graphics draw: invalid index format\n";
      return InvalidArgument;
    }
    if (Desc->IndexData)
      Index.Data =
          llvm::ArrayRef(static_cast<const std::uint8_t *>(Desc->IndexData),
                         static_cast<std::size_t>(Desc->IndexSizeInBytes));
    // D3D cuts every topology at the pipeline's cut value, compared against
    // the fetched index: a 0xFFFF cut also cuts 32-bit indices of 0xFFFF,
    // and a 0xFFFFFFFF cut never matches a 16-bit index.
    std::uint32_t StripCut = Desc->StripCut == FeMeWarpPipelineStripCut
                                 ? Object.StripCut
                                 : Desc->StripCut;
    if (StripCut == 1)
      CutIndex = 0xffffu;
    else if (StripCut == 2 && Index.Type == IndexType::UInt32)
      CutIndex = 0xffffffffu;
  }
  // D3D's SV_VertexID excludes StartVertexLocation and BaseVertexLocation,
  // and SV_InstanceID excludes StartInstanceLocation. Non-indexed draws
  // offset the bound data and fetch from zero; indexed draws add the
  // (possibly negative) base vertex at fetch time.
  std::uint64_t VertexSkip = Desc->Indexed ? 0 : Desc->StartVertexOrIndex;
  std::array<VertexAttribute, FeMeWarpMaxInputElements> Attributes;
  std::array<VertexBufferBinding, FeMeWarpMaxVertexBuffers> Bindings;
  std::uint32_t AttributeCount = 0, BindingCount = 0;
  for (std::uint32_t S = 0; S < FeMeWarpMaxVertexBuffers; ++S) {
    const auto &Slot = Object.Slots[S];
    if (!Slot.Used)
      continue;
    auto First = AttributeCount;
    for (std::uint32_t I = 0; I < Object.ElementCount; ++I)
      if (Object.Elements[I].Slot == S)
        Attributes[AttributeCount++] = {
            Object.Elements[I].Location, Object.Elements[I].Format,
            Object.Elements[I].Offset, Object.Elements[I].MaxChannels};
    if (First == AttributeCount)
      continue;
    auto &Binding = Bindings[BindingCount++];
    Binding.Binding = S;
    Binding.Attributes =
        llvm::ArrayRef(Attributes).slice(First, AttributeCount - First);
    Binding.PerInstance = Slot.PerInstance;
    Binding.Divisor = Slot.StepRate;
    if (S >= Desc->VertexBufferCount || !Desc->VertexBuffers[S].Data)
      continue;
    const auto &View = Desc->VertexBuffers[S];
    Binding.Stride = View.Stride;
    std::uint64_t Skip = Slot.PerInstance ? Desc->StartInstance : VertexSkip;
    std::uint64_t Bytes = Skip * View.Stride;
    if (Bytes >= View.SizeInBytes)
      continue;
    Binding.Data =
        llvm::ArrayRef(static_cast<const std::uint8_t *>(View.Data) + Bytes,
                       static_cast<std::size_t>(View.SizeInBytes - Bytes));
  }
  DepthState Depth = Object.Depth;
  StencilState Stencil = Object.Stencil;
  if (!HasDepth || Object.ForcedSampleCount) {
    // A forced sample count rasterizes independently of any depth target.
    Depth = DepthState{};
    Stencil = StencilState{};
  }
  // Read-only DSVs keep their tests but never write the plane.
  if (Desc->DepthStencilReadOnly & 1)
    Depth.WriteEnable = false;
  if (Desc->DepthStencilReadOnly & 2) {
    Stencil.Front.WriteMask = 0;
    Stencil.Back.WriteMask = 0;
  }
  Stencil.Front.Reference = static_cast<std::uint8_t>(Desc->StencilRef);
  Stencil.Back.Reference = static_cast<std::uint8_t>(Desc->BackStencilRef);
  Depth.MinDepthBounds = Desc->DepthBounds[0];
  Depth.MaxDepthBounds = Desc->DepthBounds[1];
  // Unbound slots stay in place so targets keep their output locations.
  std::uint32_t TargetCount = HasTarget ? Object.TargetCount : 0;
  std::vector<AttachmentFormat> Formats;
  std::array<AttachmentView, FeMeWarpMaxRenderTargets> Attachments;
  for (std::uint32_t I = 0; I < TargetCount; ++I) {
    const auto &View = Desc->RenderTargets[I];
    auto Format = graphicsTargetFormat(Object.TargetFormats[I]);
    Formats.push_back({Format, View.Width, View.Height});
    if (!View.Data || !Object.TargetFormats[I])
      continue;
    auto &Attachment = Attachments[I];
    Attachment.Data = llvm::MutableArrayRef(
        static_cast<std::uint8_t *>(View.Data),
        static_cast<std::size_t>(std::uint64_t(View.RowPitch) * View.Height *
                                 View.ArraySize));
    Attachment.Format = Format;
    Attachment.Width = View.Width;
    Attachment.Height = View.Height;
    Attachment.ArrayLayers = View.ArraySize;
  }
  GraphicsPipeline Graphics(
      Object.Vertex ? Object.Vertex->Stage : nullptr,
      Object.Pixel ? Object.Pixel->Stage : nullptr, Topology, Raster, Depth,
      BlendMode::Replace, Object.SampleCount, std::move(Formats), Stencil,
      std::vector<BlendState>(Object.Blends.begin(),
                              Object.Blends.begin() + TargetCount),
      Object.LogicOpEnable, Object.Logic,
      {Desc->BlendFactor[0], Desc->BlendFactor[1], Desc->BlendFactor[2],
       Desc->BlendFactor[3]},
      /*PrimitiveRestartEnable=*/false, /*SampleShadingEnable=*/false,
      /*AlphaToOneEnable=*/false, Object.AlphaToCoverage);
  // Like stock, UAV-only rendering at one sample, with no depth format, forced
  // sample count or coarse shading, covers its sample regardless of the mask.
  bool UAVOnly = !HasTarget && !Object.DepthFormat && Object.SampleCount == 1 &&
                 !Object.ForcedSampleCount && !Desc->ShadingRate;
  Graphics.setSampleMask(UAVOnly ? 1u : Object.SampleMask);
  // D3D's SV_Target1 is the second source of dual-source blending.
  Graphics.setDualSourceAtLocationOne(true);
  Graphics.setTruncateSmallFloats(true);
  Graphics.setSinglePrecisionUnorm(true);
  Graphics.setDirect3DRasterization(true);
  Graphics.setDirect3DMultisample(true);
  Graphics.setCenterSamplePattern(Object.CenterPattern);
  Graphics.setForcedSampleCount(Object.ForcedSampleCount);
  Graphics.setDirect3DConservative(Object.Conservative);
  if (Object.Hull) {
    TessellationState Tessellation = Object.Tessellation;
    Tessellation.InputControlPointCount = Desc->Topology - 32;
    Graphics.setTessellationStages(Object.Hull->Stage,
                                   Object.PatchConstant->Stage,
                                   Object.Domain->Stage, Tessellation);
  }
  if (Object.Geometry)
    Graphics.setGeometryStage(Object.Geometry->Stage, Object.GeometryState);
  if (MeshDraw) {
    // Stock WARP enforces no dispatch limits of its own.
    constexpr std::uint32_t Unlimited =
        std::numeric_limits<std::uint32_t>::max();
    AmplificationDispatchLimits Limits{{Unlimited, Unlimited, Unlimited},
                                       Unlimited};
    Graphics.setMeshStage(Object.Amplification ? Object.Amplification->Stage
                                               : nullptr,
                          Object.Mesh->Stage, Object.MeshState, Limits, Limits,
                          Object.PayloadBytes);
  }
  DepthStencilAttachment DepthStencil;
  if (HasDepth) {
    AttachmentView View;
    View.Data = llvm::MutableArrayRef(
        static_cast<std::uint8_t *>(Desc->DepthStencil),
        static_cast<std::size_t>(std::uint64_t(Desc->DepthStencilRowPitch) *
                                 Desc->DepthStencilHeight));
    View.Format = DepthFormat;
    View.Width = Desc->DepthStencilWidth;
    View.Height = Desc->DepthStencilHeight;
    DepthStencil.Depth = View;
    if (graphicsDepthHasStencil(Object.DepthFormat))
      DepthStencil.Stencil = View;
  }
  DrawCommand Command;
  Command.VertexCount = Desc->CountPerInstance;
  Command.InstanceCount = Desc->InstanceCount;
  Command.Indexed = Desc->Indexed != 0;
  if (Command.Indexed) {
    Command.FirstIndex = Desc->StartVertexOrIndex;
    Command.VertexOffset = Desc->BaseVertex;
    Command.VertexIDExcludesVertexOffset = true;
  }
  // The data offsets above leave the command's own bases zero; SM 6.8
  // SV_StartVertexLocation/SV_StartInstanceLocation still see the D3D
  // arguments (BaseVertexLocation for an indexed draw).
  Command.ShaderBaseVertex =
      Command.Indexed ? Desc->BaseVertex
                      : static_cast<std::int32_t>(Desc->StartVertexOrIndex);
  Command.ShaderBaseInstance = Desc->StartInstance;
  PreparedDraw Draw;
  Draw.Attachments = llvm::MutableArrayRef(Attachments).take_front(TargetCount);
  if (Desc->SamplePositionCount) {
    if (Desc->SamplePositionCount > FeMeWarpMaxSamplePositions ||
        (Desc->SamplePositionPixels != 1 && Desc->SamplePositionPixels != 4)) {
      llvm::errs() << "FeMe WARP graphics draw: invalid sample positions\n";
      return InvalidArgument;
    }
    Draw.CustomSampleCount = Desc->SamplePositionCount;
    for (std::uint32_t Pixel = 0; Pixel < 4; ++Pixel)
      for (std::uint32_t S = 0; S < Desc->SamplePositionCount; ++S) {
        const auto &Position =
            Desc->SamplePositions[(Desc->SamplePositionPixels == 1 ? 0
                                                                   : Pixel) *
                                      Desc->SamplePositionCount +
                                  S];
        Draw.CustomSamplePositions[Pixel][S] = {0.5f + Position[0] / 16.0f,
                                                0.5f + Position[1] / 16.0f};
      }
  }
  Draw.DepthStencil = DepthStencil;
  // D3D viewports grow downward from TopLeftY; the executor follows
  // Vulkan, where a negative height selects the same mapping. All sixteen
  // slots are passed: an index past the set viewports has an empty clip
  // rectangle, and one past the array transforms through the last slot.
  // WARP draws only pixels whose centers lie within the viewport and
  // within its extent floored to whole pixels; the executor clips against
  // a guard band, so that rectangle narrows the scissor.
  Draw.Viewports.resize(FeMeWarpMaxViewports);
  Draw.Scissors.resize(FeMeWarpMaxViewports);
  for (std::uint32_t I = 0; I < FeMeWarpMaxViewports; ++I) {
    const float *VP = Desc->Viewports[I < Desc->ViewportCount ? I : 0];
    Draw.Viewports[I] = {VP[0], VP[1] + VP[3], VP[2], -VP[3], VP[4], VP[5]};
    std::int64_t Left = 0, Top = 0, Right = 0, Bottom = 0;
    if (I < Desc->ViewportCount && I < Desc->ScissorCount) {
      const std::int32_t *S = Desc->Scissors[I];
      auto Lower = [](float Origin) {
        return std::max(std::floor(Origin), std::ceil(Origin - 0.5f));
      };
      auto Upper = [](float End) {
        return std::min(std::floor(End), std::ceil(End - 0.5f));
      };
      auto Clamp = [](float V) {
        return static_cast<std::int64_t>(
            std::clamp(V, -2147483648.0f, 2147483520.0f));
      };
      Left = std::max<std::int64_t>({S[0], Clamp(Lower(VP[0])), 0});
      Top = std::max<std::int64_t>({S[1], Clamp(Lower(VP[1])), 0});
      Right = std::min<std::int64_t>(S[2], Clamp(Upper(VP[0] + VP[2])));
      Bottom = std::min<std::int64_t>(S[3], Clamp(Upper(VP[1] + VP[3])));
    }
    Draw.Scissors[I] = {
        static_cast<std::int32_t>(Left), static_cast<std::int32_t>(Top),
        static_cast<std::uint32_t>(std::max<std::int64_t>(0, Right - Left)),
        static_cast<std::uint32_t>(std::max<std::int64_t>(0, Bottom - Top))};
  }
  Draw.VertexBuffers = llvm::ArrayRef(Bindings).take_front(BindingCount);
  Draw.IndexBuffer = Index;
  Draw.CutIndex = CutIndex;
  MeshDrawCommand MeshCommand;
  if (MeshDraw) {
    MeshCommand.GroupCount = {Desc->MeshGroupCount[0], Desc->MeshGroupCount[1],
                              Desc->MeshGroupCount[2]};
    Draw.MeshDraws = llvm::ArrayRef(MeshCommand);
  } else {
    Draw.Draws = llvm::ArrayRef(Command);
  }
  // Each stage materializes its own heaps from the shared binding preparation;
  // an absent descriptor binds nothing.
  const FeMeWarpDispatchDesc Unbound;
  CompilerDispatchWorkspace VertexStorage, PixelStorage, GeometryStorage,
      HullStorage, PatchConstantStorage, DomainStorage, AmplificationStorage;
  std::atomic<std::int32_t> AccessFailure{0};
  feme::cpu::DispatchResources PixelResources, GeometryResources, HullResources,
      PatchConstantResources, DomainResources, AmplificationResources;
  // A mesh pipeline's mesh stage takes the vertex stage's place.
  const FeMeWarpDispatchDesc *FirstBindings =
      MeshDraw ? Desc->MeshBindings : Desc->VertexBindings;
  if (auto Result = prepareStageBindings(
          (MeshDraw ? Object.Mesh : Object.Vertex)->Stage->getResourceInfo(),
          FirstBindings ? FirstBindings : &Unbound, nullptr, VertexStorage,
          AccessFailure, Draw.Resources))
    return Result;
  if (Object.Amplification) {
    if (auto Result = prepareStageBindings(
            Object.Amplification->Stage->getResourceInfo(),
            Desc->AmplificationBindings ? Desc->AmplificationBindings
                                        : &Unbound,
            nullptr, AmplificationStorage, AccessFailure,
            AmplificationResources))
      return Result;
    Draw.TaskResources = &AmplificationResources;
  }
  if (Object.Pixel) {
    if (auto Result = prepareStageBindings(
            Object.Pixel->Stage->getResourceInfo(),
            Desc->PixelBindings ? Desc->PixelBindings : &Unbound, nullptr,
            PixelStorage, AccessFailure, PixelResources))
      return Result;
    Draw.FragmentResources = &PixelResources;
  }
  if (Object.Geometry) {
    if (auto Result = prepareStageBindings(
            Object.Geometry->Stage->getResourceInfo(),
            Desc->GeometryBindings ? Desc->GeometryBindings : &Unbound, nullptr,
            GeometryStorage, AccessFailure, GeometryResources))
      return Result;
    Draw.GeometryResources = &GeometryResources;
  }
  if (Object.Hull) {
    struct {
      const SharedShader *Shader;
      const FeMeWarpDispatchDesc *Bindings;
      CompilerDispatchWorkspace &Storage;
      feme::cpu::DispatchResources &Resources;
      const feme::cpu::DispatchResources *&Target;
    } Stages[] = {{Object.Hull.get(), Desc->HullBindings, HullStorage,
                   HullResources, Draw.HullResources},
                  {Object.PatchConstant.get(), Desc->HullPatchConstantBindings,
                   PatchConstantStorage, PatchConstantResources,
                   Draw.PatchConstantResources},
                  {Object.Domain.get(), Desc->DomainBindings, DomainStorage,
                   DomainResources, Draw.DomainResources}};
    for (auto &Stage : Stages) {
      if (auto Result = prepareStageBindings(
              Stage.Shader->Stage->getResourceInfo(),
              Stage.Bindings ? Stage.Bindings : &Unbound, nullptr,
              Stage.Storage, AccessFailure, Stage.Resources))
        return Result;
      Stage.Target = &Stage.Resources;
    }
  }
  // Inline ray queries in any graphics stage resolve acceleration structures
  // through the UMD; every stage's descriptor carries the same resolver.
  const FeMeWarpRTResolver *RTResolver = nullptr;
  for (const FeMeWarpDispatchDesc *Bindings :
       {FirstBindings, Desc->AmplificationBindings, Desc->PixelBindings,
        Desc->GeometryBindings, Desc->HullBindings,
        Desc->HullPatchConstantBindings, Desc->DomainBindings})
    if (Bindings && Bindings->RayResolver && !RTResolver)
      RTResolver = Bindings->RayResolver;
  feme::warp::BridgeResolver RayResolver(RTResolver);
  feme::raytracing::RayQueryContext RayQueries(
      &RayResolver, Object.AllowPreSM69OpacityMicromaps);
  if (RTResolver)
    for (auto *Resources : {&Draw.Resources, &AmplificationResources,
                            &PixelResources, &GeometryResources, &HullResources,
                            &PatchConstantResources, &DomainResources})
      Resources->RayContext = RayQueries.get();
  PreparedDraw::D3DStreamOutputState StreamOutput;
  std::array<PreparedDraw::D3DStreamOutputCounters, 4> StreamOutputCounters{};
  if (Object.HasStreamOutput) {
    StreamOutput.Entries = llvm::ArrayRef(Object.StreamOutput)
                               .take_front(Object.StreamOutputCount);
    StreamOutput.Strides = Object.StreamOutputStrides;
    for (std::uint32_t Slot = 0; Slot < 4; ++Slot) {
      const auto &Target = Desc->StreamOutputTargets[Slot];
      if (Target.Data)
        StreamOutput.Buffers[Slot].Data =
            llvm::MutableArrayRef(static_cast<std::uint8_t *>(Target.Data),
                                  static_cast<std::size_t>(Target.SizeInBytes));
      StreamOutput.Buffers[Slot].FilledSize = Target.FilledSize;
    }
    StreamOutput.Counters = &StreamOutputCounters;
    Draw.D3DStreamOutput = &StreamOutput;
  }
  auto ExecutionStatus = [&]() -> std::int32_t {
    for (const auto *Stage :
         {Desc->VertexBindings, Desc->PixelBindings, Desc->GeometryBindings,
          Desc->HullBindings, Desc->HullPatchConstantBindings,
          Desc->DomainBindings, Desc->MeshBindings,
          Desc->AmplificationBindings})
      if (Stage && Stage->ValidateExecutionState) {
        auto Result =
            Stage->ValidateExecutionState(Stage->ExecutionStateContext);
        if (Result)
          return Result > 0 ? Unexpected : Result;
      }
    return 0;
  };
  PreparedDraw::PipelineStatsCounters Stats;
  std::uint64_t PassedSamples = 0;
  if (Desc->Statistics) {
    Draw.Stats = &Stats;
    Draw.PassedSampleCounter = &PassedSamples;
  }
  if (auto Result = ExecutionStatus())
    return Result;
  // Like stock WARP, view instancing replays the whole draw once per view
  // the mask leaves enabled.
  std::uint64_t Replays = 0;
  Draw.D3DShadingRate = Desc->ShadingRate;
  feme::warp::WarpThreadPool Workers;
  for (std::uint32_t View = 0; View < std::max(Object.ViewCount, 1u); ++View) {
    if (Object.ViewMasking && !(Desc->ViewInstanceMask >> View & 1))
      continue;
    Draw.ViewIndex = View;
    // A mesh shader reads SV_ViewID through the mesh draw index.
    MeshCommand.DrawID = View;
    Draw.D3DViewportOffset = Object.ViewLocations[View][0];
    Draw.D3DLayerOffset = Object.ViewLocations[View][1];
    ++Replays;
    if (auto Error = executeDraws(Graphics, Draw, Workers)) {
      llvm::logAllUnhandledErrors(std::move(Error), llvm::errs(),
                                  "FeMe WARP graphics draw: ");
      return CompileFailure;
    }
  }
  if (auto *Out = Desc->Statistics) {
    if (MeshDraw) {
      // Like stock WARP, each workgroup counts its declared thread count.
      Out->ASInvocations +=
          Stats.TaskShaderWorkgroups * Object.AmplificationThreads;
      Out->MSInvocations += Stats.MeshShaderWorkgroups * Object.MeshThreads;
      Out->MSPrimitives += Stats.MeshShaderPrimitives;
    } else {
      // Input assembly and vertex shading follow WARP's own batching rather
      // than the executor's; every instance assembles identically.
      auto Assembly = countInputAssembly(*Desc, CutIndex);
      std::uint64_t Instances = std::uint64_t(Desc->InstanceCount) * Replays;
      Out->IAVertices += std::uint64_t(Desc->CountPerInstance) * Instances;
      Out->IAPrimitives += Assembly.Primitives * Instances;
      Out->VSInvocations += Assembly.VertexInvocations * Instances;
    }
    Out->GSInvocations += Stats.GeometryShaderInvocations;
    Out->GSPrimitives += Stats.GeometryShaderPrimitives;
    // Like stock WARP, a pipeline with no pixel shader, target or stream
    // output never reaches the clipper.
    if (Object.Pixel || Object.TargetCount || Object.DepthFormat ||
        Object.HasStreamOutput) {
      Out->CInvocations += Stats.ClippingInvocations;
      Out->CPrimitives += Stats.ClippingPrimitives;
    }
    Out->PSInvocations += Stats.FragmentShaderInvocations;
    Out->HSInvocations += Stats.TessControlShaderPatches;
    Out->DSInvocations += Stats.TessEvalShaderInvocations;
    Out->PassedSamples += PassedSamples;
  }
  if (Desc->StreamOutputStatistics)
    for (std::uint32_t Stream = 0; Stream < 4; ++Stream) {
      Desc->StreamOutputStatistics[Stream].PrimitivesWritten +=
          StreamOutputCounters[Stream].PrimitivesWritten;
      Desc->StreamOutputStatistics[Stream].PrimitivesStorageNeeded +=
          StreamOutputCounters[Stream].PrimitivesStorageNeeded;
    }
  if (auto Result = AccessFailure.load()) {
    llvm::errs() << "FeMe WARP graphics draw: executed shader validation "
                    "failed: "
                 << Result << '\n';
    return Result;
  }
  return ExecutionStatus();
}

std::int32_t FeMeWarpCreateComputePipeline(void *Shader, void **Pipeline) {
  return FeMeWarpCreateComputePipelineWithFlags(Shader, 0, Pipeline);
}

std::int32_t FeMeWarpCreateComputePipelineWithFlags(void *Shader,
                                                    std::uint32_t Flags,
                                                    void **Pipeline) {
  if (Pipeline)
    *Pipeline = nullptr;
  if (!Shader || !Pipeline || (Flags & ~FeMeWarpPipelineKnownFlags)) {
    llvm::errs() << "FeMe WARP compiler: invalid compute pipeline input\n";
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
  Object->AllowPreSM69OpacityMicromaps =
      Flags & FeMeWarpPipelineRayQueryPreSM69OpacityMicromaps;
  Object->Retain();
  *Pipeline = Object.release();
  return 0;
}

std::int32_t
FeMeWarpValidateNormalizedComputeRoot(void *Shader,
                                      const FeMeWarpRootSignatureView *Root) {
  if (!Shader || !feme::warp::isValidNormalizedRootInput(Root)) {
    llvm::errs() << "FeMe WARP root signature: invalid normalized input\n";
    return InvalidArgument;
  }
  auto *Object = static_cast<CompiledShader *>(Shader)->Storage.get();
  if (!Object->HasBindings) {
    llvm::errs() << "FeMe WARP root signature: missing stage requirements\n";
    return InvalidArgument;
  }
  auto Stage = Object->Stage->getStage();
  return Object->getBindings().validateRoot(
      Root,
      Stage == feme::ShaderStage::Vertex ? llvm::dxbc::ShaderVisibility::Vertex
      : Stage == feme::ShaderStage::Fragment
          ? llvm::dxbc::ShaderVisibility::Pixel
      : Stage == feme::ShaderStage::Geometry
          ? llvm::dxbc::ShaderVisibility::Geometry
      : Stage == feme::ShaderStage::Hull ? llvm::dxbc::ShaderVisibility::Hull
      : Stage == feme::ShaderStage::Domain
          ? llvm::dxbc::ShaderVisibility::Domain
      : Stage == feme::ShaderStage::Amplification
          ? llvm::dxbc::ShaderVisibility::Amplification
      : Stage == feme::ShaderStage::Mesh ? llvm::dxbc::ShaderVisibility::Mesh
                                         : llvm::dxbc::ShaderVisibility::All);
}

std::int32_t FeMeWarpRetainComputePipeline(void *Pipeline, void **Retained) {
  if (Retained)
    *Retained = nullptr;
  if (!Pipeline || !Retained ||
      (static_cast<CompiledShader *>(Pipeline)->Storage->Stage->getStage() !=
           feme::ShaderStage::Compute &&
       !static_cast<CompiledShader *>(Pipeline)->Storage->Ray &&
       !static_cast<CompiledShader *>(Pipeline)->Storage->Graph)) {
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
  if (!Object->HasBindings) {
    llvm::errs() << "FeMe WARP bindings: missing stage requirements\n";
    return InvalidArgument;
  }
  return Object->getBindings().getRequirement(Index, Requirement);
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
  if (!Object->HasBindings || Address % (Namespace == 3 ? 256 : 4)) {
    llvm::errs() << "FeMe WARP root buffer: invalid stage or base alignment\n";
    return InvalidArgument;
  }
  return Object->getBindings().validateRootBufferAddress(Namespace, Space,
                                                         Register, Address);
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
  // Ray pipelines and work graphs prepare each export's bindings at dispatch.
  if (static_cast<CompiledShader *>(Pipeline)->Storage->Ray ||
      static_cast<CompiledShader *>(Pipeline)->Storage->Graph)
    return 0;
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

static bool validDispatchInputs(const FeMeWarpDispatchDesc *Desc) {
  return Desc && Desc->Size == sizeof(*Desc) &&
         Desc->Version == FeMeWarpCompilerBridgeVersion &&
         (!Desc->BufferCount || Desc->Buffers) &&
         (!Desc->ImageCount || Desc->Images) &&
         (!Desc->SamplerCount || Desc->Samplers) &&
         (!Desc->RuntimeExtentCount || Desc->RuntimeExtents) &&
         (!Desc->BufferAccessContext || Desc->ValidateBufferAccess) &&
         (!Desc->ImageAccessContext || Desc->ValidateImageAccess) &&
         (!Desc->ExecutionStateContext || Desc->ValidateExecutionState) &&
         (!Desc->DescriptorBindingContext || Desc->ValidateDescriptorBinding) &&
         (!Desc->ValidateDescriptorBinding ||
          (Desc->ExecutionFlags & FeMeWarpDispatchCooperativeExecution)) &&
         !(Desc->ExecutionFlags & ~FeMeWarpDispatchKnownFlags) &&
         (!(Desc->ExecutionFlags & FeMeWarpDispatchCooperativeExecution) ||
          Desc->ValidateExecutionState);
}

// Bind one stage's descriptors to its declared ranges. Workspace, when set,
// is Storage with preallocated arrays; otherwise Storage allocates them.
/// Copies a binding's tile residency into dispatch storage, returning the
/// descriptor's residency pointer: null when the view is not reserved.
static const feme::cpu::FemeTileResidency *
prepareResidency(const FeMeWarpTileResidency &Source,
                 feme::cpu::FemeTileResidency &Residency) {
  if (!Source.Tiles)
    return nullptr;
  Residency = {Source.Tiles,
               Source.Subresources,
               Source.TileCount,
               Source.FirstByte,
               Source.TileStride,
               Source.SubresourceStride,
               Source.SubresourceCount,
               Source.MipStride,
               Source.FirstMip,
               Source.FirstLayer,
               Source.TileWidth,
               Source.TileHeight,
               Source.TileDepth};
  return &Residency;
}

static std::int32_t prepareStageBindings(
    const feme::cpu::ResourceInfoView &Info, const FeMeWarpDispatchDesc *Desc,
    CompilerDispatchWorkspace *Workspace, CompilerDispatchWorkspace &Storage,
    std::atomic<std::int32_t> &AccessFailure,
    feme::cpu::DispatchResources &Resources) {
  const std::array<std::uint32_t, 3> InputCounts{
      Desc->BufferCount, Desc->ImageCount, Desc->SamplerCount};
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
  // Without a prepared workspace, runtime-sized ranges are laid out directly
  // in their physical heaps, so only the descriptors supplied cost anything.
  bool Sparse = !Workspace && llvm::any_of(Info.BoundRanges, [](auto &Range) {
    return Range.RangeSize == UINT32_MAX;
  });
  if (Sparse) {
    DescriptorCounts = {};
    for (auto [Index, Range] : llvm::enumerate(Info.BoundRanges))
      if (Range.RangeSize != UINT32_MAX)
        DescriptorCounts[static_cast<unsigned>(Range.Class)] +=
            RangeSizes[Index];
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
        (Buffer.Kind == 2 &&
         (Buffer.Stride || !ElementSize || Buffer.SizeInBytes % ElementSize)) ||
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
    Descriptor.Swizzle =
        viewSwizzle(Buffer.Format, Buffer.Shader4ComponentMapping);
    Descriptor.Flags =
        Buffer.Namespace == 2 ? feme::cpu::FEME_DESCRIPTOR_UAV : 0;
    if (Buffer.Namespace == 2 && Buffer.Kind == 2)
      Descriptor.Flags |= feme::cpu::FEME_DESCRIPTOR_SATURATE_INTEGER_STORES;
    Descriptor.Counter = Buffer.CounterData;
    if (Descriptor.Counter)
      Descriptor.Flags |= feme::cpu::FEME_DESCRIPTOR_HAS_COUNTER;
    Descriptor.Residency =
        prepareResidency(Buffer.Residency, Storage.BufferResidency[I]);
    if (Desc->ValidateBufferAccess) {
      AccessContexts[I] = {Desc, I, &AccessFailure, Buffer.SizeInBytes};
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
    Image.Residency =
        prepareResidency(Desc->Images[I].Residency, Storage.ImageResidency[I]);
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
  // SM 6.6 heap-direct indexing reads the FeMeWarpDescriptorHeapSpace entries,
  // one per heap slot, as the logical dynamic heaps.
  auto GatherHeap = [&](auto Inputs, const auto &Converted, auto &Heap,
                        unsigned Class) -> std::int32_t {
    auto &Sources = Storage.HeapSources[Class];
    std::uint32_t Count = 0;
    for (const auto &Input : Inputs)
      Count += Input.DescriptorHeapEntry;
    if (Workspace && Count > Heap.size()) {
      llvm::errs() << "FeMe WARP dispatch: incompatible prepared workspace\n";
      return InvalidArgument;
    }
    if (!Workspace && (!Heap.allocate(Count) || !Sources.allocate(Count))) {
      llvm::errs() << "FeMe WARP dispatch: descriptor heap allocation failed\n";
      return OutOfMemory;
    }
    Storage.HeapEntryCounts[Class] = Count;
    for (std::uint32_t I = 0; I < Count; ++I)
      Sources[I] = UINT32_MAX;
    for (auto [Index, Input] : llvm::enumerate(Inputs)) {
      if (!Input.DescriptorHeapEntry)
        continue;
      if (Input.Register >= Count || Sources[Input.Register] != UINT32_MAX) {
        llvm::errs() << "FeMe WARP dispatch: invalid descriptor heap entry\n";
        return InvalidArgument;
      }
      Sources[Input.Register] = static_cast<std::uint32_t>(Index);
      Heap[Input.Register] = Converted[Index];
    }
    return 0;
  };
  if (auto Result =
          GatherHeap(BufferInputs, InputDescriptors, Storage.HeapBuffers, 0))
    return Result;
  if (auto Result = GatherHeap(ImageInputs, InputImages, Storage.HeapImages, 1))
    return Result;
  if (auto Result =
          GatherHeap(SamplerInputs, InputSamplers, Storage.HeapSamplers, 2))
    return Result;
  Resources.ResourceHeap = {Storage.HeapBuffers.data(),
                            Storage.HeapEntryCounts[0]};
  Resources.ImageHeap = {Storage.HeapImages.data(), Storage.HeapEntryCounts[1]};
  Resources.SamplerHeap = {Storage.HeapSamplers.data(),
                           Storage.HeapEntryCounts[2]};
  std::uint32_t BindingCount = 0, ImageBindingCount = 0,
                SamplerBindingCount = 0;
  if (!bindRanges(Info, feme::cpu::BoundResourceClass::Buffer, RangeSizes,
                  BufferInputs, BufferOrder, InputDescriptors, Descriptors,
                  Bindings, BindingCount, !Sparse) ||
      !bindRanges(Info, feme::cpu::BoundResourceClass::Image, RangeSizes,
                  ImageInputs, ImageOrder, InputImages, Images, ImageBindings,
                  ImageBindingCount, !Sparse) ||
      !bindRanges(Info, feme::cpu::BoundResourceClass::Sampler, RangeSizes,
                  SamplerInputs, SamplerOrder, InputSamplers, Samplers,
                  SamplerBindings, SamplerBindingCount, !Sparse))
    return InvalidArgument;
  Resources.BoundResources = {Bindings.data(), BindingCount};
  if (auto Error = feme::cpu::validateBoundResourceBindings(
          Info, Resources.BoundResources))
    return report(std::move(Error));
  Resources.BoundImages = {ImageBindings.data(), ImageBindingCount};
  if (auto Error =
          feme::cpu::validateBoundImageBindings(Info, Resources.BoundImages))
    return report(std::move(Error));
  Resources.BoundSamplers = {SamplerBindings.data(), SamplerBindingCount};
  if (!Sparse)
    return 0;
  auto &Prepared = Storage.PreparedRanges;
  if (!Prepared.allocate(Info.BoundRanges.size())) {
    llvm::errs() << "FeMe WARP dispatch: range extent allocation failed\n";
    return OutOfMemory;
  }
  auto &Heaps = Storage.SparseStorage;
  if (auto Result = layoutSparseHeap(
          Info, feme::cpu::BoundResourceClass::Buffer,
          Info.ReservedResourceHeapSize, RangeSizes, BufferInputs, BufferOrder,
          InputDescriptors, Descriptors, Resources.ResourceHeap,
          Storage.SparseHeaps[0], Prepared, Heaps.ResourceHeap))
    return Result;
  if (auto Result =
          layoutSparseHeap(Info, feme::cpu::BoundResourceClass::Image,
                           Info.ReservedImageHeapSize, RangeSizes, ImageInputs,
                           ImageOrder, InputImages, Images, Resources.ImageHeap,
                           Storage.SparseHeaps[1], Prepared, Heaps.ImageHeap))
    return Result;
  if (auto Result = layoutSparseHeap(
          Info, feme::cpu::BoundResourceClass::Sampler,
          Info.ReservedSamplerHeapSize, RangeSizes, SamplerInputs, SamplerOrder,
          InputSamplers, Samplers, Resources.SamplerHeap,
          Storage.SparseHeaps[2], Prepared, Heaps.SamplerHeap))
    return Result;
  Heaps.BoundRanges = {Prepared.data(), Prepared.size()};
  Resources.Materialized = &Heaps;
  return 0;
}

struct feme::warp::RayPipelineState {
  /// Each distinct export once; groups name exports by index.
  std::vector<llvm::IntrusiveRefCntPtr<CompiledShader>> Exports;
  std::vector<ComputeBindingRequirement> Bindings;
  struct Group {
    std::uint64_t Identifier;
    std::array<std::int32_t, 4> Shaders; // General, ClosestHit, AnyHit, Is.
    bool LocalArguments;
  };
  std::vector<Group> Groups;
  feme::raytracing::RayPipelineLimits Limits;
  std::uint32_t RayFlags = 0;
  bool AllowOpacityMicromaps = false;
  bool AllowPreSM69OpacityMicromaps = false;
};

namespace {
bool sameRequirement(const ComputeBindingRequirement &A,
                     const ComputeBindingRequirement &B) {
  return A.Root.Class == B.Root.Class && A.Root.Space == B.Root.Space &&
         A.Root.Register == B.Root.Register && A.Root.Count == B.Root.Count &&
         A.Root.RequiredRootFlags == B.Root.RequiredRootFlags &&
         A.Root.IsRawBuffer == B.Root.IsRawBuffer &&
         A.Root.SamplerMode == B.Root.SamplerMode &&
         A.RootBufferAlignment == B.RootBufferAlignment &&
         A.HeapClass == B.HeapClass && A.BufferKind == B.BufferKind &&
         A.ImageKind == B.ImageKind && A.ComponentType == B.ComponentType;
}

class RayRecordResolver final : public feme::raytracing::ShaderRecordResolver {
public:
  explicit RayRecordResolver(const RayPipelineState &State) : State(State) {}
  std::optional<std::uint32_t>
  resolveShaderGroup(const std::uint8_t *Record) const override {
    if (auto Found = RecordGroups.find(Record); Found != RecordGroups.end())
      return Found->second;
    std::uint64_t Key;
    std::memcpy(&Key, Record, sizeof(Key));
    if (!Key)
      return std::nullopt;
    for (auto [Index, Group] : llvm::enumerate(State.Groups))
      if (Group.Identifier == Key)
        // A group taking local root arguments has no bindings without its
        // record's: name no group, which fails the dispatch.
        return Group.LocalArguments ? UINT32_MAX
                                    : static_cast<std::uint32_t>(Index);
    return std::nullopt;
  }
  /// The group index of \p Key, if any.
  std::optional<std::uint32_t> group(std::uint64_t Key) const {
    for (auto [Index, Group] : llvm::enumerate(State.Groups))
      if (Group.Identifier == Key)
        return static_cast<std::uint32_t>(Index);
    return std::nullopt;
  }

  /// Records with their own bindings, each mapped to a copy of its group.
  llvm::DenseMap<const std::uint8_t *, std::uint32_t> RecordGroups;

private:
  const RayPipelineState &State;
};
} // namespace

std::int32_t FeMeWarpCreateRayPipeline(const FeMeWarpRayPipelineDesc *Desc,
                                       void **Pipeline) {
  if (Pipeline)
    *Pipeline = nullptr;
  if (!Desc || !Pipeline || Desc->Size != sizeof(*Desc) ||
      Desc->Version != FeMeWarpCompilerBridgeVersion || !Desc->GroupCount ||
      !Desc->Groups || !Desc->MaxAttributeSize || Desc->MaxAttributeSize > 32 ||
      Desc->MaxRecursionDepth > 31 ||
      (Desc->Flags & ~(FeMeWarpRayPipelineAllowOpacityMicromaps |
                       FeMeWarpRayPipelineRayQueryPreSM69OpacityMicromaps))) {
    llvm::errs() << "FeMe WARP ray pipeline: invalid descriptor or ABI\n";
    return InvalidArgument;
  }
  auto State = std::make_shared<RayPipelineState>();
  State->Limits.MaxRecursionDepth = Desc->MaxRecursionDepth;
  State->Limits.MaxAttributeSize = Desc->MaxAttributeSize;
  State->RayFlags = Desc->RayFlags;
  State->AllowOpacityMicromaps =
      Desc->Flags & FeMeWarpRayPipelineAllowOpacityMicromaps;
  State->AllowPreSM69OpacityMicromaps =
      Desc->Flags & FeMeWarpRayPipelineRayQueryPreSM69OpacityMicromaps;
  bool UsesNativeHeap = false;
  auto AddExport =
      [&](void *Shader,
          std::initializer_list<feme::ShaderStage> Stages) -> std::int32_t {
    if (!Shader)
      return -1;
    auto *Compiled = static_cast<CompiledShader *>(Shader);
    if (!Compiled->Storage || Compiled->Storage->Ray ||
        Compiled->Storage->Graph ||
        llvm::find(Stages, Compiled->Storage->Stage->getStage()) ==
            Stages.end() ||
        Compiled->Storage->Stage->getResourceInfo().RootConstantSize)
      return -2;
    for (auto [Index, Existing] : llvm::enumerate(State->Exports))
      if (Existing->Storage == Compiled->Storage)
        return static_cast<std::int32_t>(Index);
    State->Exports.emplace_back(Compiled);
    UsesNativeHeap |= Compiled->Storage->UsesNativeImageOrSamplerHeap;
    auto Bindings = Compiled->Storage->getBindings();
    for (std::size_t I = 0; I < Bindings.Count; ++I) {
      auto Binding = Bindings.Get(Bindings.Context, I);
      auto Same = [&](const ComputeBindingRequirement &Other) {
        return Other.Root.Class == Binding.Root.Class &&
               Other.Root.Space == Binding.Root.Space &&
               Other.Root.Register == Binding.Root.Register;
      };
      auto Found = llvm::find_if(State->Bindings, Same);
      if (Found == State->Bindings.end())
        State->Bindings.push_back(Binding);
      else if (!sameRequirement(*Found, Binding))
        return -3;
    }
    return static_cast<std::int32_t>(State->Exports.size() - 1);
  };
  using feme::ShaderStage;
  for (const auto &Group : llvm::ArrayRef(Desc->Groups, Desc->GroupCount)) {
    RayPipelineState::Group Linked{
        Group.Identifier,
        {AddExport(Group.General, {ShaderStage::RayGeneration,
                                   ShaderStage::Miss, ShaderStage::Callable}),
         AddExport(Group.ClosestHit, {ShaderStage::ClosestHit}),
         AddExport(Group.AnyHit, {ShaderStage::AnyHit}),
         AddExport(Group.Intersection, {ShaderStage::Intersection})},
        Group.LocalArguments != 0};
    bool General = Linked.Shaders[0] >= 0;
    bool Hit = Linked.Shaders[1] >= 0 || Linked.Shaders[2] >= 0 ||
               Linked.Shaders[3] >= 0;
    if (!Group.Identifier || General == Hit ||
        llvm::any_of(Linked.Shaders, [](auto I) { return I < -1; }) ||
        llvm::any_of(State->Groups, [&](const auto &Other) {
          return Other.Identifier == Group.Identifier;
        })) {
      llvm::errs() << "FeMe WARP ray pipeline: invalid shader group or "
                      "conflicting export bindings\n";
      return InvalidArgument;
    }
    State->Groups.push_back(Linked);
  }
  auto &First = *State->Exports.front()->Storage;
  CompilerMemoryLease StorageCharge, ObjectCharge;
  if (auto Admitted =
          StorageCharge.reserve(First.Charge.callbacks(), sizeof(SharedShader)))
    return Admitted;
  if (auto Admitted = ObjectCharge.reserve(First.Charge.callbacks(),
                                           sizeof(CompiledShader)))
    return Admitted;
  ComputeBindingRequirementsView View{
      State->Bindings.size(), State.get(), [](const void *Context, size_t I) {
        return static_cast<const RayPipelineState *>(Context)->Bindings[I];
      }};
  llvm::IntrusiveRefCntPtr<SharedShader> Shared(new (std::nothrow) SharedShader(
      std::move(StorageCharge), View, UsesNativeHeap, First.Stage->getStage()));
  if (!Shared)
    return OutOfMemory;
  Shared->Stage = First.Stage;
  Shared->Ray = std::move(State);
  auto Object = std::unique_ptr<CompiledShader>(
      new (std::nothrow) CompiledShader(std::move(ObjectCharge), Shared.get()));
  if (!Object)
    return OutOfMemory;
  Object->Retain();
  *Pipeline = Object.release();
  return 0;
}

static std::int32_t dispatchRays(const RayPipelineState &State,
                                 const FeMeWarpDispatchDesc *Desc) {
  const auto *Rays = Desc->Rays;
  if (!Rays || Rays->Size != sizeof(*Rays) ||
      Rays->Version != FeMeWarpCompilerBridgeVersion ||
      std::uint64_t{Rays->Width} * Rays->Height * Rays->Depth > (1u << 30)) {
    llvm::errs() << "FeMe WARP dispatch rays: invalid descriptor or ABI\n";
    return InvalidArgument;
  }
  auto ExecutionStatus = [&] {
    auto Result =
        Desc->ValidateExecutionState
            ? Desc->ValidateExecutionState(Desc->ExecutionStateContext)
            : 0;
    return Result > 0 ? Unexpected : Result;
  };
  if (auto Result = ExecutionStatus())
    return Result;
  // Bindings prepared for one export from one binding set: the dispatch's
  // global bindings, or a record's global and local bindings together.
  struct ExportBindings {
    CompilerDispatchWorkspace Storage;
    std::vector<FeMeWarpRuntimeBindingExtent> Extents;
    FeMeWarpDispatchDesc Desc;
    std::optional<feme::cpu::PreparedDispatch> Prepared;
    feme::cpu::FemeShaderResources Resources;
  };
  std::deque<ExportBindings> Prepared;
  std::atomic<std::int32_t> AccessFailure{0};
  feme::warp::BridgeResolver Resolver(Desc->RayResolver);
  feme::raytracing::RayQueryContext RayQueries(
      &Resolver, State.AllowPreSM69OpacityMicromaps);
  auto Prepare =
      [&](std::size_t Export, const FeMeWarpDispatchDesc &Source,
          const feme::cpu::FemeShaderResources *&Out) -> std::int32_t {
    const auto Info = State.Exports[Export]->Storage->Stage->getResourceInfo();
    auto &Bindings = Prepared.emplace_back();
    Bindings.Desc = Source;
    // Each export receives the runtime extents of its own unbounded ranges.
    for (const auto &Extent :
         llvm::ArrayRef(Source.RuntimeExtents, Source.RuntimeExtentCount))
      if (llvm::any_of(Info.BoundRanges, [&](const auto &Range) {
            auto Namespace =
                Range.Class == feme::cpu::BoundResourceClass::Sampler
                    ? 4u
                    : static_cast<unsigned>(Range.Namespace);
            return Range.RangeSize == UINT32_MAX &&
                   std::tuple{static_cast<unsigned>(Range.Class), Namespace,
                              Range.Space, Range.BaseRegister} ==
                       std::tuple{Extent.Class, Extent.Namespace, Extent.Space,
                                  Extent.Register};
          }))
        Bindings.Extents.push_back(Extent);
    Bindings.Desc.RuntimeExtents = Bindings.Extents.data();
    Bindings.Desc.RuntimeExtentCount =
        static_cast<std::uint32_t>(Bindings.Extents.size());
    feme::cpu::DispatchResources Bound;
    if (auto Result =
            prepareStageBindings(Info, &Bindings.Desc, nullptr,
                                 Bindings.Storage, AccessFailure, Bound))
      return Result;
    Bound.RayContext = RayQueries.get();
    auto Dispatch =
        feme::cpu::PreparedDispatch::createChecked(Info, Bound, {1, 1, 1});
    if (!Dispatch)
      return report(Dispatch.takeError());
    Bindings.Prepared.emplace(std::move(*Dispatch));
    auto Args = Bindings.Prepared->argsFor({0, 0, 0}, {});
    Bindings.Resources = Args.Resources;
    Bindings.Resources.BoundRanges = Args.BoundRanges;
    Bindings.Resources.BoundRangeCount = Args.BoundRangeCount;
    Out = &Bindings.Resources;
    return 0;
  };
  // Exports of groups without local root arguments bind the global set.
  std::vector<const feme::cpu::FemeShaderResources *> Global(
      State.Exports.size());
  for (const auto &Group : State.Groups)
    for (auto Index : Group.Shaders)
      if (Index >= 0 && !Group.LocalArguments && !Global[Index])
        if (auto Result = Prepare(Index, *Desc, Global[Index]))
          return Result;
  RayRecordResolver Records(State);
  feme::raytracing::RayPipeline Pipeline;
  Pipeline.Limits = State.Limits;
  Pipeline.RayFlags = State.RayFlags;
  Pipeline.AllowOpacityMicromaps = State.AllowOpacityMicromaps;
  Pipeline.AllowPreSM69OpacityMicromaps = State.AllowPreSM69OpacityMicromaps;
  auto Link = [&](const RayPipelineState::Group &Group,
                  const FeMeWarpDispatchDesc *Local) -> std::int32_t {
    feme::raytracing::RayShaderGroup Linked;
    std::array<feme::raytracing::RayStageEntryFn *, 4> Entries{
        &Linked.General, &Linked.ClosestHit, &Linked.AnyHit,
        &Linked.Intersection};
    std::array<const feme::cpu::FemeShaderResources **, 4> Bound{
        &Linked.GeneralResources, &Linked.ClosestHitResources,
        &Linked.AnyHitResources, &Linked.IntersectionResources};
    for (unsigned Slot = 0; Slot < 4; ++Slot)
      if (auto Index = Group.Shaders[Slot]; Index >= 0) {
        *Entries[Slot] = reinterpret_cast<feme::raytracing::RayStageEntryFn>(
            State.Exports[Index]->Storage->Stage->EntryFn);
        if (!Local)
          *Bound[Slot] = Global[Index];
        else if (auto Result = Prepare(Index, *Local, *Bound[Slot]))
          return Result;
      }
    Pipeline.Groups.push_back(Linked);
    return 0;
  };
  for (const auto &Group : State.Groups)
    if (auto Result = Link(Group, nullptr))
      return Result;
  for (const auto &Record :
       llvm::ArrayRef(Rays->RecordBindings, Rays->RecordBindingCount)) {
    std::uint64_t Key;
    std::memcpy(&Key, Record.Record, sizeof(Key));
    auto Group = Records.group(Key);
    if (!Group || !Record.Dispatch ||
        Records.RecordGroups.count(Record.Record)) {
      llvm::errs() << "FeMe WARP dispatch rays: invalid record bindings\n";
      return InvalidArgument;
    }
    Records.RecordGroups[Record.Record] =
        static_cast<std::uint32_t>(Pipeline.Groups.size());
    if (auto Result = Link(State.Groups[*Group], Record.Dispatch))
      return Result;
  }
  if (!Rays->Width || !Rays->Height || !Rays->Depth)
    return 0;
  feme::raytracing::PreparedTrace Trace;
  auto Region = [](const FeMeWarpRayTable &Table) {
    return feme::raytracing::ShaderTableRegion{Table.Base, Table.Stride,
                                               Table.Size};
  };
  Trace.RayGen = Region(Rays->RayGeneration);
  Trace.Miss = Region(Rays->Miss);
  Trace.HitGroup = Region(Rays->HitGroup);
  Trace.Callable = Region(Rays->Callable);
  Trace.RecordDataOffset = FeMeWarpRayIdentifierSize;
  Trace.Records = &Records;
  Trace.Resolver = &Resolver;
  if (!Prepared.empty())
    Trace.Resources = Prepared.front().Resources;
  Trace.LaunchSize = {Rays->Width, Rays->Height, Rays->Depth};
  feme::warp::WarpThreadPool Workers;
  if (auto Error = feme::raytracing::dispatchRays(Pipeline, Trace, &Workers))
    return report(std::move(Error));
  if (auto Result = AccessFailure.load()) {
    llvm::errs() << "FeMe WARP dispatch rays: executed shader validation "
                    "failed: "
                 << Result << '\n';
    return Result;
  }
  return ExecutionStatus();
}

namespace node = feme::dxil::node;

struct feme::warp::WorkGraphState {
  struct Output {
    std::uint32_t RecordSize = 0;
    /// Records the group's staging buffer holds (the MaxRecords budget).
    std::uint32_t Capacity = 0;
    /// The output whose budget this output's records count against.
    std::uint32_t Budget = 0;
    std::vector<std::uint32_t> Targets;
    std::uint64_t Staging = 0;
  };
  struct Node {
    llvm::IntrusiveRefCntPtr<CompiledShader> Shader;
    FeMeWarpNodeLaunch Launch = FeMeWarpNodeLaunch::Broadcasting;
    std::uint32_t RecordSize = 0;
    /// Records per launch: the coalescing maximum, otherwise one.
    std::uint32_t LaunchRecords = 1;
    std::array<std::uint32_t, 3> Grid{}, MaxGrid{};
    std::uint32_t GridOffset = 0, GridComponents = 0, GridBits = 32;
    std::uint32_t MaxRecursionDepth = 0;
    std::uint32_t Threads = 1;
    /// Nodes that receive a copy of every record sent to this node.
    std::vector<std::uint32_t> Sharers;
    std::vector<Output> Outputs;
    /// Backing-memory offsets of the launch state and input staging.
    std::uint64_t State = 0, StateSize = 0, Input = 0;
    std::uint32_t ClaimOffset = 0, ClaimCapacity = 0;
    std::uint32_t LogOffset = 0, LogCapacity = 0;
    /// Bytes one group's outputs occupy as batches, copies included.
    std::uint64_t GroupOutputBytes = 0;
    /// A mesh node's retained mesh graphics pipeline.
    std::shared_ptr<void> Graphics;
  };
  std::vector<Node> Nodes;
  std::vector<ComputeBindingRequirement> Bindings;
  std::uint64_t ScratchSize = 0;
  FeMeWarpWorkGraphMemory Memory;
  bool AllowPreSM69OpacityMicromaps = false;
};

namespace {
constexpr std::uint32_t WorkGraphClaimCapacity = 256;
constexpr std::uint32_t WorkGraphMaxLevels = 32;
/// Bounds the validity table every array output keeps per node.
constexpr std::uint64_t WorkGraphMaxArrayEntries = 1u << 20;

std::uint64_t alignTo16(std::uint64_t Value) { return (Value + 15) & ~15ull; }

/// The longest chain of node launches from \p Index, counting each node's
/// recursion levels; nullopt on a cycle through other nodes.
std::optional<std::uint32_t> longestChain(const WorkGraphState &State,
                                          std::uint32_t Index,
                                          std::vector<std::uint8_t> &Mark,
                                          std::vector<std::uint32_t> &Chain) {
  if (Mark[Index] == 2)
    return Chain[Index];
  if (Mark[Index] == 1)
    return std::nullopt;
  Mark[Index] = 1;
  const auto &Node = State.Nodes[Index];
  std::uint32_t Longest = 0;
  auto Visit = [&](std::uint32_t Target) -> bool {
    if (Target == Index)
      return true;
    auto Length = longestChain(State, Target, Mark, Chain);
    if (!Length)
      return false;
    Longest = std::max(Longest, *Length);
    return true;
  };
  for (const auto &Output : Node.Outputs)
    for (auto Target : Output.Targets)
      if (Target != UINT32_MAX)
        if (!Visit(Target) ||
            llvm::any_of(State.Nodes[Target].Sharers,
                         [&](std::uint32_t Sharer) { return !Visit(Sharer); }))
          return std::nullopt;
  Mark[Index] = 2;
  Chain[Index] = std::min<std::uint32_t>(WorkGraphMaxLevels,
                                         Longest + 1 + Node.MaxRecursionDepth);
  return Chain[Index];
}
} // namespace

std::int32_t FeMeWarpCreateWorkGraph(const FeMeWarpWorkGraphDesc *Desc,
                                     void **Pipeline) {
  if (Pipeline)
    *Pipeline = nullptr;
  if (!Desc || !Pipeline || Desc->Size != sizeof(*Desc) ||
      Desc->Version != FeMeWarpCompilerBridgeVersion || !Desc->NodeCount ||
      !Desc->Nodes || (Desc->Flags & ~FeMeWarpPipelineKnownFlags)) {
    llvm::errs() << "FeMe WARP work graph: invalid descriptor or ABI\n";
    return InvalidArgument;
  }
  auto Invalid = [](const char *Why) {
    llvm::errs() << "FeMe WARP work graph: " << Why << '\n';
    return InvalidArgument;
  };
  auto State = std::make_shared<WorkGraphState>();
  State->AllowPreSM69OpacityMicromaps =
      Desc->Flags & FeMeWarpPipelineRayQueryPreSM69OpacityMicromaps;
  bool UsesNativeHeap = false;
  llvm::ArrayRef<FeMeWarpWorkGraphNodeDesc> Nodes(Desc->Nodes, Desc->NodeCount);
  std::uint64_t ArrayEntries = 0;
  for (const auto &In : Nodes) {
    auto *Compiled = static_cast<CompiledShader *>(In.Shader);
    const bool MeshNode = In.Launch == FeMeWarpNodeLaunch::Mesh;
    if (!Compiled || !Compiled->Storage || Compiled->Storage->Ray ||
        Compiled->Storage->Graph ||
        Compiled->Storage->Stage->getStage() !=
            (MeshNode ? feme::ShaderStage::Mesh : feme::ShaderStage::Compute) ||
        Compiled->Storage->Stage->getResourceInfo().RootConstantSize)
      return Invalid("node shader is not a compiled node export");
    const auto *Graphics =
        static_cast<const GraphicsPipelineObject *>(In.GraphicsPipeline);
    if (MeshNode != bool(Graphics) ||
        (Graphics && (Graphics->Mesh.get() != Compiled->Storage.get() ||
                      Graphics->Amplification)))
      return Invalid("mesh node without its mesh pipeline");
    auto &Node = State->Nodes.emplace_back();
    Node.Shader = Compiled;
    Node.Launch = In.Launch;
    Node.RecordSize = In.InputRecordSize;
    auto GroupSize = Compiled->Storage->Stage->getGroupSize();
    Node.Threads = Graphics ? Graphics->MeshThreads
                            : GroupSize[0] * GroupSize[1] * GroupSize[2];
    switch (In.Launch) {
    case FeMeWarpNodeLaunch::Mesh:
      if (In.OutputCount || In.MaxRecursionDepth)
        return Invalid("mesh node with outputs or recursion");
      [[fallthrough]];
    case FeMeWarpNodeLaunch::Broadcasting:
      if (In.GridComponents > 3 ||
          (In.GridComponents && In.GridBits != 16 && In.GridBits != 32) ||
          (In.GridComponents &&
           std::uint64_t{In.GridOffset} + In.GridComponents * In.GridBits / 8 >
               In.InputRecordSize))
        return Invalid("invalid dispatch grid");
      for (unsigned I = 0; I < 3; ++I) {
        Node.Grid[I] = In.DispatchGrid[I];
        Node.MaxGrid[I] = In.MaxDispatchGrid[I];
      }
      Node.GridOffset = In.GridOffset;
      Node.GridComponents = In.GridComponents;
      Node.GridBits = In.GridBits;
      break;
    case FeMeWarpNodeLaunch::Coalescing:
      if (!In.InputMaxRecords || In.InputMaxRecords > 256)
        return Invalid("invalid coalescing record count");
      Node.LaunchRecords = In.InputMaxRecords;
      break;
    case FeMeWarpNodeLaunch::Thread:
      if (Node.Threads != 1)
        return Invalid("thread launch node with more than one thread");
      break;
    default:
      return Invalid("invalid launch type");
    }
    if (In.MaxRecursionDepth >= WorkGraphMaxLevels ||
        (In.OutputCount && !In.Outputs))
      return Invalid("invalid recursion depth or outputs");
    if (Graphics) {
      void *Retained = nullptr;
      if (auto Result =
              FeMeWarpRetainGraphicsPipeline(In.GraphicsPipeline, &Retained))
        return Result;
      Node.Graphics.reset(Retained, FeMeWarpDestroyGraphicsPipeline);
    }
    Node.MaxRecursionDepth = In.MaxRecursionDepth;
    for (const auto &Out : llvm::ArrayRef(In.Outputs, In.OutputCount)) {
      if (!Out.ArraySize || !Out.Targets ||
          (ArrayEntries += Out.ArraySize) > WorkGraphMaxArrayEntries ||
          (Out.SharedWith != UINT32_MAX && Out.SharedWith >= In.OutputCount))
        return Invalid("invalid node output");
      auto &Output = Node.Outputs.emplace_back();
      Output.RecordSize = Out.RecordSize;
      Output.Budget = Out.SharedWith == UINT32_MAX
                          ? static_cast<std::uint32_t>(Node.Outputs.size() - 1)
                          : Out.SharedWith;
      Output.Capacity = Out.SharedWith == UINT32_MAX
                            ? Out.MaxRecords
                            : In.Outputs[Out.SharedWith].MaxRecords;
      Output.Targets.assign(Out.Targets, Out.Targets + Out.ArraySize);
    }
    // Union the nodes' bindings, a mesh node's pixel stage's included,
    // leaving out the scheduler's own.
    for (const SharedShader *Stage :
         {Compiled->Storage.get(),
          Graphics ? Graphics->Pixel.get() : nullptr}) {
      if (!Stage)
        continue;
      UsesNativeHeap |= Stage->UsesNativeImageOrSamplerHeap;
      auto Bindings = Stage->getBindings();
      for (std::size_t I = 0; I < Bindings.Count; ++I) {
        auto Binding = Bindings.Get(Bindings.Context, I);
        if (Binding.Root.Space == node::BindingSpace)
          continue;
        auto Found = llvm::find_if(State->Bindings, [&](const auto &Other) {
          return Other.Root.Class == Binding.Root.Class &&
                 Other.Root.Space == Binding.Root.Space &&
                 Other.Root.Register == Binding.Root.Register;
        });
        if (Found == State->Bindings.end())
          State->Bindings.push_back(Binding);
        else if (!sameRequirement(*Found, Binding))
          return Invalid("conflicting node bindings");
      }
    }
  }
  const auto NodeCount = static_cast<std::uint32_t>(State->Nodes.size());
  for (auto [Index, In] : llvm::enumerate(Nodes)) {
    if (In.ShareInputOf == UINT32_MAX || In.ShareInputOf == Index)
      continue;
    if (In.ShareInputOf >= NodeCount ||
        Nodes[In.ShareInputOf].ShareInputOf != UINT32_MAX ||
        State->Nodes[In.ShareInputOf].RecordSize != In.InputRecordSize)
      return Invalid("invalid input sharing");
    State->Nodes[In.ShareInputOf].Sharers.push_back(
        static_cast<std::uint32_t>(Index));
  }
  // Lay out each node's scratch: launch state, input staging, outputs.
  std::uint64_t Offset = 0, MaxFrame = 0, MaxGroupOutput = 0;
  for (auto &Node : State->Nodes) {
    std::uint64_t Header =
        node::OutputTableOffset + node::OutputEntrySize * Node.Outputs.size();
    for (const auto &Output : Node.Outputs) {
      for (auto Target : Output.Targets)
        if (Target != UINT32_MAX &&
            (Target >= NodeCount ||
             State->Nodes[Target].RecordSize != Output.RecordSize))
          return Invalid("output record size or target mismatch");
      Header += 4 * Output.Targets.size();
    }
    Node.ClaimCapacity = WorkGraphClaimCapacity;
    Node.ClaimOffset = static_cast<std::uint32_t>(alignTo16(Header));
    Node.LogCapacity = 256 + 4 * Node.Threads;
    Node.LogOffset = Node.ClaimOffset + Node.ClaimCapacity * node::ClaimSize;
    Node.StateSize = alignTo16(
        Node.LogOffset + std::uint64_t{Node.LogCapacity} * node::LogEntrySize);
    Node.State = Offset;
    Node.Input = Offset += Node.StateSize;
    std::uint64_t Frame = std::uint64_t{Node.LaunchRecords} * Node.RecordSize;
    Offset += alignTo16(std::max<std::uint64_t>(Frame, 16));
    MaxFrame = std::max(MaxFrame, Frame);
    for (auto &Output : Node.Outputs) {
      std::uint64_t Bytes = std::uint64_t{Output.Capacity} * Output.RecordSize;
      Output.Staging = Offset;
      Offset += alignTo16(std::max<std::uint64_t>(Bytes, 16));
      std::uint64_t Copies = 1;
      for (auto Target : Output.Targets)
        if (Target != UINT32_MAX)
          Copies = std::max<std::uint64_t>(
              Copies, 1 + State->Nodes[Target].Sharers.size());
      Node.GroupOutputBytes += Bytes * Copies;
    }
    MaxGroupOutput = std::max(MaxGroupOutput, Node.GroupOutputBytes);
    if (Offset > (1ull << 40))
      return Invalid("node scratch too large");
  }
  State->ScratchSize = Offset;
  std::vector<std::uint8_t> Mark(NodeCount);
  std::vector<std::uint32_t> Chain(NodeCount);
  std::uint32_t Levels = 0;
  for (std::uint32_t I = 0; I < NodeCount; ++I) {
    auto Length = longestChain(*State, I, Mark, Chain);
    if (!Length)
      return Invalid("node cycle");
    Levels = std::max(Levels, *Length);
  }
  // Every level of the longest chain holds a launch frame and one group's
  // outputs; record copies need no alignment.
  auto Level = MaxFrame + MaxGroupOutput;
  State->Memory.MinSizeInBytes =
      (State->ScratchSize + Levels * Level + 7) & ~7ull;
  State->Memory.MaxSizeInBytes = State->Memory.MinSizeInBytes;
  State->Memory.SizeInBytesGranularity = 8;

  auto &First = *State->Nodes.front().Shader->Storage;
  CompilerMemoryLease StorageCharge, ObjectCharge;
  if (auto Admitted =
          StorageCharge.reserve(First.Charge.callbacks(), sizeof(SharedShader)))
    return Admitted;
  if (auto Admitted = ObjectCharge.reserve(First.Charge.callbacks(),
                                           sizeof(CompiledShader)))
    return Admitted;
  ComputeBindingRequirementsView View{
      State->Bindings.size(), State.get(), [](const void *Context, size_t I) {
        return static_cast<const WorkGraphState *>(Context)->Bindings[I];
      }};
  llvm::IntrusiveRefCntPtr<SharedShader> Shared(new (std::nothrow) SharedShader(
      std::move(StorageCharge), View, UsesNativeHeap, First.Stage->getStage()));
  if (!Shared)
    return OutOfMemory;
  Shared->Stage = First.Stage;
  Shared->Graph = std::move(State);
  auto Object = std::unique_ptr<CompiledShader>(
      new (std::nothrow) CompiledShader(std::move(ObjectCharge), Shared.get()));
  if (!Object)
    return OutOfMemory;
  Object->Retain();
  *Pipeline = Object.release();
  return 0;
}

std::int32_t FeMeWarpGetWorkGraphMemory(void *Pipeline,
                                        FeMeWarpWorkGraphMemory *Memory) {
  if (!Pipeline || !Memory ||
      !static_cast<CompiledShader *>(Pipeline)->Storage->Graph) {
    llvm::errs() << "FeMe WARP work graph: invalid memory query\n";
    return InvalidArgument;
  }
  *Memory = static_cast<CompiledShader *>(Pipeline)->Storage->Graph->Memory;
  return 0;
}

namespace {
/// Forwards buffer validation for the caller's bindings; the scheduler's
/// synthetic buffers, appended after them, live in the backing memory.
struct NodeBufferAccess {
  const FeMeWarpDispatchDesc *Outer;
  std::uint32_t Count;
  static std::int32_t validate(void *Context, std::uint32_t Index,
                               std::uint64_t Offset, std::uint64_t Size,
                               std::uint32_t Flags) {
    auto &Self = *static_cast<NodeBufferAccess *>(Context);
    if (Index >= Self.Count)
      return 0;
    return Self.Outer->ValidateBufferAccess(Self.Outer->BufferAccessContext,
                                            Index, Offset, Size, Flags);
  }
};

/// One node's bindings for a dispatch, prepared at its first launch.
struct NodeLaunchBindings {
  CompilerDispatchWorkspace Storage;
  std::vector<FeMeWarpBufferBinding> Buffers;
  std::vector<FeMeWarpRuntimeBindingExtent> Extents;
  NodeBufferAccess Access{};
  FeMeWarpDispatchDesc Desc;
  /// A mesh node's pixel-stage bindings.
  FeMeWarpDispatchDesc Pixel;
  std::optional<feme::cpu::PreparedDispatch> Prepared;
  std::unique_ptr<std::uint8_t[]> SharedAllocation;
  void *Shared = nullptr;
  std::size_t SharedBytes = 0;
};

/// A run of records for one node (Launch false) or one launch of a node
/// over a frame of records (Launch true). Base is the stack top below it.
struct GraphWork {
  bool Launch = false;
  std::uint32_t Node = 0, Level = 0;
  std::uint64_t Base = 0;
  /// Batch records: borrowed (entry inputs) or at Offset in the backing.
  const std::uint8_t *Borrowed = nullptr;
  std::uint64_t Offset = 0, Stride = 0;
  std::uint32_t Count = 0, Cursor = 0;
  /// Launches: the grid and the next group.
  std::array<std::uint32_t, 3> Grid{1, 1, 1};
  std::uint64_t NextGroup = 0;
};
} // namespace

static std::int32_t dispatchGraph(const WorkGraphState &State,
                                  const FeMeWarpDispatchDesc *Desc) {
  const auto *Graph = Desc->Graph;
  const auto NodeCount = static_cast<std::uint32_t>(State.Nodes.size());
  if (!Graph || Desc->Rays || Graph->Size != sizeof(*Graph) ||
      Graph->Version != FeMeWarpCompilerBridgeVersion ||
      (Graph->InputCount && !Graph->Inputs) ||
      (Graph->NodeBindingCount &&
       (Graph->NodeBindingCount != NodeCount || !Graph->NodeBindings)) ||
      (!Graph->Backing && Graph->BackingSize) ||
      (Graph->Draw &&
       (Graph->Draw->Size != sizeof(*Graph->Draw) ||
        Graph->Draw->Version != FeMeWarpCompilerBridgeVersion))) {
    llvm::errs() << "FeMe WARP dispatch graph: invalid descriptor or ABI\n";
    return InvalidArgument;
  }
  for (const auto &Input : llvm::ArrayRef(Graph->Inputs, Graph->InputCount)) {
    const auto Size =
        Input.Node < NodeCount ? State.Nodes[Input.Node].RecordSize : 0;
    if (Input.Node >= NodeCount ||
        (Input.RecordCount && Size &&
         (!Input.Records || Input.Stride < Size ||
          Input.Stride > (1ull << 32) ||
          (Input.RecordCount - 1) * Input.Stride > (1ull << 40)))) {
      llvm::errs() << "FeMe WARP dispatch graph: invalid node input\n";
      return InvalidArgument;
    }
  }
  for (std::uint32_t I = 0; I < Graph->NodeBindingCount; ++I)
    if (Graph->NodeBindings[I] &&
        !validDispatchInputs(Graph->NodeBindings[I])) {
      llvm::errs() << "FeMe WARP dispatch graph: invalid node bindings\n";
      return InvalidArgument;
    }
  if (Graph->BackingSize < State.ScratchSize) {
    llvm::errs() << "FeMe WARP dispatch graph: backing memory too small\n";
    return OutOfMemory;
  }
  auto ExecutionStatus = [&] {
    auto Result =
        Desc->ValidateExecutionState
            ? Desc->ValidateExecutionState(Desc->ExecutionStateContext)
            : 0;
    return Result > 0 ? Unexpected : Result;
  };
  if (auto Result = ExecutionStatus())
    return Result;
  auto *Backing = static_cast<std::uint8_t *>(Graph->Backing);
  auto Word = [&](std::uint64_t Offset) -> std::uint32_t & {
    return *reinterpret_cast<std::uint32_t *>(Backing + Offset);
  };
  std::atomic<std::int32_t> AccessFailure{0};
  feme::warp::BridgeResolver Resolver(Desc->RayResolver);
  feme::raytracing::RayQueryContext RayQueries(
      &Resolver, State.AllowPreSM69OpacityMicromaps);
  std::vector<std::unique_ptr<NodeLaunchBindings>> Launches(NodeCount);
  auto Prepare = [&](std::uint32_t Index) -> std::int32_t {
    const auto &Node = State.Nodes[Index];
    const auto &Stage = *Node.Shader->Storage->Stage;
    const auto Info = Stage.getResourceInfo();
    auto Bindings = std::make_unique<NodeLaunchBindings>();
    const auto *Source = Graph->NodeBindingCount && Graph->NodeBindings[Index]
                             ? Graph->NodeBindings[Index]
                             : Desc;
    Bindings->Desc = *Source;
    Bindings->Desc.Graph = nullptr;
    Bindings->Buffers.assign(Source->Buffers,
                             Source->Buffers + Source->BufferCount);
    auto Synthetic = [&](std::uint32_t Register, std::uint64_t Offset,
                         std::uint64_t Size) {
      FeMeWarpBufferBinding Buffer;
      Buffer.Data = Backing + Offset;
      Buffer.SizeInBytes = Size;
      Buffer.Space = node::BindingSpace;
      Buffer.Register = Register;
      Bindings->Buffers.push_back(Buffer);
    };
    Synthetic(node::LaunchStateRegister, Node.State, Node.StateSize);
    Synthetic(node::InputRecordsRegister, Node.Input,
              (std::max<std::uint64_t>(
                   std::uint64_t{Node.LaunchRecords} * Node.RecordSize, 4) +
               3) &
                  ~3ull);
    for (auto [Output, Out] : llvm::enumerate(Node.Outputs))
      Synthetic(node::FirstOutputRegister + static_cast<std::uint32_t>(Output),
                Out.Staging,
                (std::max<std::uint64_t>(
                     std::uint64_t{Out.Capacity} * Out.RecordSize, 4) +
                 3) &
                    ~3ull);
    Bindings->Desc.Buffers = Bindings->Buffers.data();
    Bindings->Desc.BufferCount =
        static_cast<std::uint32_t>(Bindings->Buffers.size());
    if (Source->ValidateBufferAccess) {
      Bindings->Access = {Source, Source->BufferCount};
      Bindings->Desc.ValidateBufferAccess = NodeBufferAccess::validate;
      Bindings->Desc.BufferAccessContext = &Bindings->Access;
    }
    for (const auto &Extent :
         llvm::ArrayRef(Source->RuntimeExtents, Source->RuntimeExtentCount))
      if (llvm::any_of(Info.BoundRanges, [&](const auto &Range) {
            auto Namespace =
                Range.Class == feme::cpu::BoundResourceClass::Sampler
                    ? 4u
                    : static_cast<unsigned>(Range.Namespace);
            return Range.RangeSize == UINT32_MAX &&
                   std::tuple{static_cast<unsigned>(Range.Class), Namespace,
                              Range.Space, Range.BaseRegister} ==
                       std::tuple{Extent.Class, Extent.Namespace, Extent.Space,
                                  Extent.Register};
          }))
        Bindings->Extents.push_back(Extent);
    Bindings->Desc.RuntimeExtents = Bindings->Extents.data();
    Bindings->Desc.RuntimeExtentCount =
        static_cast<std::uint32_t>(Bindings->Extents.size());
    // Like ray tracing, node launches poll execution between groups only.
    Bindings->Desc.ExecutionFlags = 0;
    Bindings->Desc.ValidateDescriptorBinding = nullptr;
    Bindings->Desc.DescriptorBindingContext = nullptr;
    if (Node.Graphics) {
      // A mesh node's draw binds and validates its stages itself; its pixel
      // stage takes the node's bindings without the scheduler's.
      Bindings->Pixel = *Source;
      Bindings->Pixel.Graph = nullptr;
      Bindings->Pixel.ExecutionFlags = 0;
      Bindings->Pixel.ValidateDescriptorBinding = nullptr;
      Bindings->Pixel.DescriptorBindingContext = nullptr;
      Bindings->Desc.RuntimeExtents = Source->RuntimeExtents;
      Bindings->Desc.RuntimeExtentCount = Source->RuntimeExtentCount;
      Launches[Index] = std::move(Bindings);
      return 0;
    }
    feme::cpu::DispatchResources Bound;
    if (auto Result =
            prepareStageBindings(Info, &Bindings->Desc, nullptr,
                                 Bindings->Storage, AccessFailure, Bound))
      return Result;
    Bound.RayContext = RayQueries.get();
    std::array<std::uint32_t, 3> Count{1, 1, 1};
    for (unsigned I = 0; I < 3; ++I)
      Count[I] = std::max({1u, Node.Grid[I], Node.MaxGrid[I]});
    auto Dispatch =
        feme::cpu::PreparedDispatch::createChecked(Info, Bound, Count);
    if (!Dispatch)
      return report(Dispatch.takeError());
    Bindings->Prepared.emplace(std::move(*Dispatch));
    std::size_t Space = 0;
    if (auto Result = sharedMemoryExtent(Stage.GroupSharedReqs,
                                         Bindings->SharedBytes, Space))
      return Result;
    if (Space) {
      Bindings->SharedAllocation.reset(new (std::nothrow) std::uint8_t[Space]);
      Bindings->Shared = Bindings->SharedAllocation.get();
      if (!Bindings->Shared ||
          !std::align(static_cast<std::size_t>(Stage.GroupSharedReqs.Alignment),
                      Bindings->SharedBytes, Bindings->Shared, Space))
        return OutOfMemory;
    }
    // Output validity: a slot is valid when it names a node; recursion
    // limits are applied per group.
    std::uint64_t Valid =
        node::OutputTableOffset + node::OutputEntrySize * Node.Outputs.size();
    for (auto [Output, Out] : llvm::enumerate(Node.Outputs)) {
      auto Entry =
          Node.State + node::OutputTableOffset + node::OutputEntrySize * Output;
      Word(Entry + node::OutputArrayCount) =
          static_cast<std::uint32_t>(Out.Targets.size());
      Word(Entry + node::OutputValidOffset) = static_cast<std::uint32_t>(Valid);
      for (auto Target : Out.Targets) {
        Word(Node.State + Valid) = Target != UINT32_MAX;
        Valid += 4;
      }
    }
    Launches[Index] = std::move(Bindings);
    return 0;
  };

  std::vector<GraphWork> Work;
  std::uint64_t Top = State.ScratchSize;
  auto Allocate = [&](std::uint64_t Bytes, std::uint64_t &Offset) {
    if (Bytes > Graph->BackingSize - Top) {
      llvm::errs() << "FeMe WARP dispatch graph: backing memory exhausted\n";
      return false;
    }
    Offset = Top;
    Top += Bytes;
    return true;
  };
  // Entry inputs, last first so the first input runs first.
  for (const auto &Input :
       llvm::reverse(llvm::ArrayRef(Graph->Inputs, Graph->InputCount))) {
    auto Push = [&](std::uint32_t Node) {
      if (!Input.RecordCount)
        return;
      GraphWork Batch;
      Batch.Node = Node;
      Batch.Base = Top;
      Batch.Borrowed = static_cast<const std::uint8_t *>(Input.Records);
      Batch.Stride = Input.Stride;
      Batch.Count = Input.RecordCount;
      Work.push_back(Batch);
    };
    for (auto Sharer : State.Nodes[Input.Node].Sharers)
      Push(Sharer);
    Push(Input.Node);
  }

  struct Pending {
    std::uint32_t Output, First, Count;
  };
  std::vector<Pending> Records;
  std::vector<std::uint32_t> Used;
  while (!Work.empty()) {
    if (!Work.back().Launch) {
      auto &Batch = Work.back();
      if (Batch.Cursor == Batch.Count) {
        Top = Batch.Base;
        Work.pop_back();
        continue;
      }
      const auto &Node = State.Nodes[Batch.Node];
      auto Count = std::min(Node.LaunchRecords, Batch.Count - Batch.Cursor);
      GraphWork Launch;
      Launch.Launch = true;
      Launch.Node = Batch.Node;
      Launch.Level = Batch.Level;
      Launch.Base = Top;
      Launch.Count = Count;
      std::uint64_t Bytes = std::uint64_t{Count} * Node.RecordSize;
      if (!Allocate(Bytes, Launch.Offset))
        return OutOfMemory;
      for (std::uint32_t I = 0; I < Count; ++I) {
        const auto *Record =
            Batch.Borrowed
                ? Batch.Borrowed + (Batch.Cursor + I) * Batch.Stride
                : Backing + Batch.Offset +
                      std::uint64_t{Batch.Cursor + I} * Node.RecordSize;
        std::memcpy(Backing + Launch.Offset +
                        std::uint64_t{I} * Node.RecordSize,
                    Record, Node.RecordSize);
      }
      Batch.Cursor += Count;
      if (Node.Launch == FeMeWarpNodeLaunch::Broadcasting ||
          Node.Launch == FeMeWarpNodeLaunch::Mesh) {
        for (unsigned I = 0; I < 3; ++I) {
          std::uint32_t Size = Node.Grid[I];
          if (I < Node.GridComponents) {
            const auto *Field = Backing + Launch.Offset + Node.GridOffset +
                                I * (Node.GridBits / 8);
            if (Node.GridBits == 16) {
              std::uint16_t Half;
              std::memcpy(&Half, Field, sizeof(Half));
              Size = Half;
            } else {
              std::memcpy(&Size, Field, sizeof(Size));
            }
          } else if (Node.GridComponents) {
            Size = 1;
          }
          // A grid past the node's maximum is clamped (WG-D3).
          if (Node.MaxGrid[I])
            Size = std::min(Size, Node.MaxGrid[I]);
          Launch.Grid[I] = std::min(Size, 65535u);
        }
        // A zero-size grid drops the record.
        if (!Launch.Grid[0] || !Launch.Grid[1] || !Launch.Grid[2]) {
          Top = Launch.Base;
          continue;
        }
      }
      Work.push_back(Launch);
      continue;
    }
    auto &Launch = Work.back();
    const std::uint64_t Groups =
        std::uint64_t{Launch.Grid[0]} * Launch.Grid[1] * Launch.Grid[2];
    if (Launch.NextGroup == Groups) {
      Top = Launch.Base;
      Work.pop_back();
      continue;
    }
    const auto NodeIndex = Launch.Node;
    const auto Level = Launch.Level;
    const auto &Node = State.Nodes[NodeIndex];
    if (!Launches[NodeIndex])
      if (auto Result = Prepare(NodeIndex))
        return Result;
    auto &Bindings = *Launches[NodeIndex];
    const auto Group = Launch.NextGroup++;
    const std::array<std::uint32_t, 3> GroupID{
        static_cast<std::uint32_t>(Group % Launch.Grid[0]),
        static_cast<std::uint32_t>(Group / Launch.Grid[0] % Launch.Grid[1]),
        static_cast<std::uint32_t>(Group / Launch.Grid[0] / Launch.Grid[1])};
    // Reset the launch state and stage the launch's records.
    const auto S = Node.State;
    Word(S + node::InputRecordCount) = Launch.Count;
    Word(S + node::RemainingRecursionLevels) = Node.MaxRecursionDepth - Level;
    Word(S + node::FinishedCrossGroupSharing) = Launch.NextGroup == Groups;
    Word(S + node::ClaimCapacity) = Node.ClaimCapacity;
    Word(S + node::ClaimOffset) = Node.ClaimOffset;
    Word(S + node::LogCapacity) = Node.LogCapacity;
    Word(S + node::LogCount) = 0;
    Word(S + node::LogOffset) = Node.LogOffset;
    Word(S + node::Overflow) = 0;
    std::memset(Backing + S + Node.ClaimOffset, 0,
                std::size_t{Node.ClaimCapacity} * node::ClaimSize);
    for (auto [Output, Out] : llvm::enumerate(Node.Outputs)) {
      auto Entry = S + node::OutputTableOffset + node::OutputEntrySize * Output;
      Word(Entry + node::OutputCounter) = 0;
      // At the last recursion level a node's output to itself is invalid.
      auto Valid = Word(Entry + node::OutputValidOffset);
      for (auto [Slot, Target] : llvm::enumerate(Out.Targets))
        if (Target == NodeIndex)
          Word(S + Valid + 4 * Slot) = Level < Node.MaxRecursionDepth;
    }
    const std::uint64_t FrameBytes =
        std::uint64_t{Launch.Count} * Node.RecordSize;
    const auto Frame = Launch.Offset;
    std::memcpy(Backing + Node.Input, Backing + Frame, FrameBytes);
    if (Node.Graphics) {
      // A mesh node's launch is one DispatchMesh of its grid, rasterized
      // into the dispatch's targets before the graph moves on.
      Launch.NextGroup = Groups;
      FeMeWarpDrawDesc Draw = Graph->Draw ? *Graph->Draw : FeMeWarpDrawDesc{};
      std::copy(Launch.Grid.begin(), Launch.Grid.end(), Draw.MeshGroupCount);
      Draw.MeshBindings = &Bindings.Desc;
      Draw.PixelBindings = &Bindings.Pixel;
      Draw.VertexBindings = Draw.GeometryBindings = Draw.HullBindings =
          Draw.HullPatchConstantBindings = Draw.DomainBindings =
              Draw.AmplificationBindings = nullptr;
      if (auto Result = FeMeWarpDrawGraphics(Node.Graphics.get(), &Draw))
        return Result;
      if (auto Result = ExecutionStatus())
        return Result;
      continue;
    }
    {
      const auto &Stage = *Node.Shader->Storage->Stage;
      if (Bindings.SharedBytes)
        std::memset(Bindings.Shared, 0, Bindings.SharedBytes);
      if (auto Error =
              Stage.invokeGroup(*Bindings.Prepared, GroupID,
                                {static_cast<std::uint8_t *>(Bindings.Shared),
                                 Bindings.SharedBytes}))
        return report(std::move(Error));
    }
    // Read-write records stay shared by the launch's groups.
    std::memcpy(Backing + Frame, Backing + Node.Input, FrameBytes);
    if (Graph->Invocations)
      *Graph->Invocations += Node.Threads;
    if (auto Result = AccessFailure.load()) {
      llvm::errs() << "FeMe WARP dispatch graph: executed shader validation "
                      "failed: "
                   << Result << '\n';
      return Result;
    }
    if (auto Result = ExecutionStatus())
      return Result;
    auto LogCount = Word(S + node::LogCount);
    if (Word(S + node::Overflow) || LogCount > Node.LogCapacity) {
      llvm::errs() << "FeMe WARP dispatch graph: node output log overflow\n";
      return OutOfMemory;
    }
    // Gather the group's records per target, bounded by each output's
    // budget, array and recursion limits (WG-D3).
    Used.assign(Node.Outputs.size(), 0);
    std::vector<std::pair<std::uint32_t, std::vector<Pending>>> Targets;
    for (std::uint32_t I = 0; I < LogCount; ++I) {
      node::LogEntry Entry;
      std::memcpy(&Entry, Backing + S + Node.LogOffset + I * node::LogEntrySize,
                  sizeof(Entry));
      if (Entry.Output >= Node.Outputs.size())
        continue;
      const auto &Out = Node.Outputs[Entry.Output];
      if (Entry.ArrayIndex >= Out.Targets.size())
        continue;
      auto Target = Out.Targets[Entry.ArrayIndex];
      if (Target == UINT32_MAX ||
          (Target == NodeIndex && Level >= Node.MaxRecursionDepth) ||
          Entry.FirstRecord >= Out.Capacity)
        continue;
      auto Count =
          std::min(Entry.RecordCount, Out.Capacity - Entry.FirstRecord);
      Count = std::min(Count, Node.Outputs[Out.Budget].Capacity -
                                  std::min(Node.Outputs[Out.Budget].Capacity,
                                           Used[Out.Budget]));
      if (!Count)
        continue;
      Used[Out.Budget] += Count;
      auto Found = llvm::find_if(
          Targets, [&](const auto &Other) { return Other.first == Target; });
      if (Found == Targets.end()) {
        Targets.emplace_back(Target, std::vector<Pending>{});
        Found = std::prev(Targets.end());
      }
      Found->second.push_back({Entry.Output, Entry.FirstRecord, Count});
    }
    // Push one batch per target and sharing node, deepest work on top.
    for (const auto &[Target, Runs] : llvm::reverse(Targets)) {
      std::uint32_t Total = 0;
      for (const auto &Run : Runs)
        Total += Run.Count;
      const auto Size = State.Nodes[Target].RecordSize;
      auto Push = [&](std::uint32_t Receiver) {
        GraphWork Batch;
        Batch.Node = Receiver;
        Batch.Level = Receiver == NodeIndex ? Level + 1 : 0;
        Batch.Base = Top;
        Batch.Count = Total;
        if (!Allocate(std::uint64_t{Total} * Size, Batch.Offset))
          return false;
        auto *To = Backing + Batch.Offset;
        for (const auto &Run : Runs) {
          const auto &Out = Node.Outputs[Run.Output];
          std::memcpy(To,
                      Backing + Out.Staging +
                          std::uint64_t{Run.First} * Out.RecordSize,
                      std::uint64_t{Run.Count} * Size);
          To += std::uint64_t{Run.Count} * Size;
        }
        Work.push_back(Batch);
        return true;
      };
      for (auto Sharer : State.Nodes[Target].Sharers)
        if (!Push(Sharer))
          return OutOfMemory;
      if (!Push(Target))
        return OutOfMemory;
    }
  }
  return ExecutionStatus();
}

static std::int32_t dispatchCompute(void *Pipeline,
                                    const FeMeWarpDispatchDesc *Desc,
                                    CompilerDispatchWorkspace *Workspace,
                                    bool RequireWorkspace) {
  if (!Pipeline || !validDispatchInputs(Desc)) {
    llvm::errs() << "FeMe WARP dispatch: invalid descriptor or ABI\n";
    return InvalidArgument;
  }
  auto *PipelineObject = static_cast<CompiledShader *>(Pipeline);
  auto *Object = PipelineObject->Storage.get();
  if (Object->Ray)
    return dispatchRays(*Object->Ray, Desc);
  if (Object->Graph)
    return dispatchGraph(*Object->Graph, Desc);
  auto &Stage = *Object->Stage;
  const auto &Info = Stage.getResourceInfo();
  if (Stage.getStage() != feme::ShaderStage::Compute || Info.RootConstantSize) {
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
  // Each dimension holds at most 65535 groups, but a one-dimensional grid
  // may reach Max1DDispatchSize (UINT32_MAX).
  bool OneDimensional = Plan.GroupCount[1] == 1 && Plan.GroupCount[2] == 1;
  bool Empty = false;
  for (auto Count : Plan.GroupCount) {
    if (Count > 65535 && !OneDimensional) {
      llvm::errs() << "FeMe WARP dispatch: group count exceeds D3D12 limit\n";
      return InvalidArgument;
    }
    Empty |= Count == 0;
  }
  if (!Empty)
    if (auto Error = feme::direct3d::validateComputeDispatchPlan(Plan))
      return report(std::move(Error));

  std::atomic<std::int32_t> AccessFailure{0};
  feme::cpu::DispatchResources Resources;
  if (auto Result = prepareStageBindings(Info, Desc, Workspace, Storage,
                                         AccessFailure, Resources))
    return Result;
  if (Empty)
    return 0;
  // Inline ray queries resolve acceleration structures through the UMD.
  feme::warp::BridgeResolver RayResolver(Desc->RayResolver);
  feme::raytracing::RayQueryContext RayQueries(
      &RayResolver, PipelineObject->AllowPreSM69OpacityMicromaps);
  Resources.RayContext = RayQueries.get();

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
  struct ExecutionContext {
    const FeMeWarpDispatchDesc *Desc;
    std::atomic<std::int32_t> *Failure;
    const feme::cpu::ResourceInfoView *Info;
    llvm::ArrayRef<feme::cpu::PreparedBoundResourceRange> Extents;
    llvm::ArrayRef<std::uint32_t> Sizes;
    std::array<llvm::ArrayRef<std::uint32_t>, 3> Orders;
    std::array<llvm::ArrayRef<std::uint32_t>, 3> HeapSources;
  } Execution{Desc,
              &AccessFailure,
              &Info,
              {},
              {Storage.RangeSizes.data(), Storage.RangeSizes.size()},
              {{{Storage.BufferOrder.data(), Storage.BufferOrder.size()},
                {Storage.ImageOrder.data(), Storage.ImageOrder.size()},
                {Storage.SamplerOrder.data(), Storage.SamplerOrder.size()}}},
              {{{Storage.HeapSources[0].data(), Storage.HeapEntryCounts[0]},
                {Storage.HeapSources[1].data(), Storage.HeapEntryCounts[1]},
                {Storage.HeapSources[2].data(), Storage.HeapEntryCounts[2]}}}};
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
            State.Orders[0], State.Info->ReservedResourceHeapSize,
            State.HeapSources[0]);
        break;
      case 1:
        Source = descriptorSourceIndex(
            *State.Info, State.Extents, State.Sizes, Class, Index,
            llvm::ArrayRef(State.Desc->Images, State.Desc->ImageCount),
            State.Orders[1], State.Info->ReservedImageHeapSize,
            State.HeapSources[1]);
        break;
      case 2:
        Source = descriptorSourceIndex(
            *State.Info, State.Extents, State.Sizes, Class, Index,
            llvm::ArrayRef(State.Desc->Samplers, State.Desc->SamplerCount),
            State.Orders[2], State.Info->ReservedSamplerHeapSize,
            State.HeapSources[2]);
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
  std::uint64_t Total = std::uint64_t(Plan.GroupCount[0]) * Plan.GroupCount[1] *
                        Plan.GroupCount[2];
  // The caller decides whether its callbacks tolerate concurrent groups.
  unsigned Workers = Desc->ExecutionFlags & FeMeWarpDispatchConcurrentGroups
                         ? static_cast<unsigned>(std::min<std::uint64_t>(
                               feme::warp::commandWorkerCount(), Total))
                         : 1u;
  // Each extra worker needs its own groupshared storage, charged like the
  // pipeline's. Without the allowance the dispatch runs serially.
  CompilerMemoryLease WorkerSharedCharge;
  std::unique_ptr<std::uint8_t[]> WorkerShared;
  if (Workers > 1 && Space) {
    if (Space > std::numeric_limits<std::size_t>::max() / (Workers - 1))
      Workers = 1;
    else if (const auto *Callbacks = Object->Charge.callbacks();
             Callbacks &&
             WorkerSharedCharge.reserve(Callbacks, Space * (Workers - 1)))
      Workers = 1;
    else {
      WorkerShared.reset(new (std::nothrow)
                             std::uint8_t[Space * (Workers - 1)]);
      if (!WorkerShared)
        Workers = 1;
    }
  }
  if (Workers > 1) {
    std::unique_lock<std::mutex> SharedLock;
    if (OwnedShared)
      SharedLock = std::unique_lock<std::mutex>(OwnedShared->Mutex);
    std::atomic<std::uint64_t> Cursor{0};
    std::atomic<bool> Stop{false};
    std::mutex ResultMutex;
    std::int32_t FirstResult = 0;
    auto Fail = [&](std::int32_t Result) {
      Stop.store(true);
      std::lock_guard<std::mutex> Lock(ResultMutex);
      if (!FirstResult)
        FirstResult = Result;
    };
    feme::warp::WarpThreadPool Pool(Workers);
    llvm::ThreadPoolTaskGroup Group(Pool);
    for (unsigned Worker = 0; Worker != Workers; ++Worker)
      Group.async(
          [&, Worker] {
            void *WorkerMemory = Memory;
            if (Worker && Space) {
              WorkerMemory = WorkerShared.get() + Space * (Worker - 1);
              std::size_t Available = Space;
              std::size_t Extent = Bytes;
              if (!std::align(static_cast<std::size_t>(Shared.Alignment),
                              Extent, WorkerMemory, Available))
                return Fail(InvalidArgument);
            }
            for (;;) {
              std::uint64_t I = Cursor.fetch_add(1);
              if (I >= Total || Stop.load())
                return;
              if (auto Result = ExecutionStatus())
                return Fail(Result);
              if (Bytes)
                std::memset(WorkerMemory, 0, Bytes);
              std::array<std::uint32_t, 3> Id{
                  static_cast<std::uint32_t>(I % Plan.GroupCount[0]),
                  static_cast<std::uint32_t>(I / Plan.GroupCount[0] %
                                             Plan.GroupCount[1]),
                  static_cast<std::uint32_t>(
                      I / (std::uint64_t(Plan.GroupCount[0]) *
                           Plan.GroupCount[1]))};
              if (auto Error = Stage.invokeGroup(
                      *Prepared, Id,
                      {static_cast<std::uint8_t *>(WorkerMemory), Bytes}))
                return Fail(report(std::move(Error)));
              if (auto Result = AccessFailure.load()) {
                llvm::errs()
                    << "FeMe WARP dispatch: executed shader validation failed: "
                    << Result << '\n';
                return Fail(Result);
              }
            }
          });
    Group.wait();
    if (FirstResult)
      return FirstResult;
    return ExecutionStatus();
  }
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
