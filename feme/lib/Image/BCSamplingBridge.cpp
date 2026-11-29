//===- BCSamplingBridge.cpp - BC decode-on-read bridge
//----------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "feme/Image/BCSamplingBridge.h"
#include "feme/Image/BC6HDecode.h"
#include "feme/Image/BC7Decode.h"
#include "feme/Image/BCDecode.h"
#include "feme/Image/BlockGeometry.h"
#include "feme/Image/SubresourceLayout.h"

#include "llvm/Support/ErrorHandling.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <limits>
#include <new>

using namespace feme::cpu;

feme::image::BCSamplingTarget
feme::image::bcSamplingTarget(ResourceFormat Format, BC45Precision Precision) {
  switch (Format) {
  case ResourceFormat::BC1_RGB_UNORM:
  case ResourceFormat::BC1_RGBA_UNORM:
  case ResourceFormat::BC2_UNORM:
  case ResourceFormat::BC3_UNORM:
  case ResourceFormat::BC7_UNORM:
    return {ResourceFormat::R8G8B8A8_UNORM, 4};
  case ResourceFormat::BC1_RGB_SRGB:
  case ResourceFormat::BC1_RGBA_SRGB:
  case ResourceFormat::BC2_SRGB:
  case ResourceFormat::BC3_SRGB:
  case ResourceFormat::BC7_SRGB:
    return {ResourceFormat::R8G8B8A8_UNORM_SRGB, 4};
  case ResourceFormat::BC4_UNORM:
    if (Precision == BC45Precision::Normalized16)
      return {ResourceFormat::R16_UNORM, 2};
    return {ResourceFormat::R8_UNORM, 1};
  case ResourceFormat::BC4_SNORM:
    if (Precision == BC45Precision::Normalized16)
      return {ResourceFormat::R16_SNORM, 2};
    return {ResourceFormat::R8_SNORM, 1};
  case ResourceFormat::BC5_UNORM:
    if (Precision == BC45Precision::Normalized16)
      return {ResourceFormat::R16G16_UNORM, 4};
    return {ResourceFormat::R8G8_UNORM, 2};
  case ResourceFormat::BC5_SNORM:
    if (Precision == BC45Precision::Normalized16)
      return {ResourceFormat::R16G16_SNORM, 4};
    return {ResourceFormat::R8G8_SNORM, 2};
  case ResourceFormat::BC6H_UFLOAT:
  case ResourceFormat::BC6H_SFLOAT:
    return {ResourceFormat::R16G16B16A16_FLOAT, 8};
  default:
    llvm_unreachable("not a BC ResourceFormat");
  }
}

void feme::image::decodeBCBlock(ResourceFormat Format, const uint8_t *Block,
                                uint8_t *Output, BC3AlphaRounding AlphaRounding,
                                BCColorInterpolation ColorInterpolation,
                                BC45Precision Precision) {
  switch (Format) {
  case ResourceFormat::BC1_RGB_UNORM:
  case ResourceFormat::BC1_RGB_SRGB:
    decodeBC1Block(Block, false, Output, ColorInterpolation);
    return;
  case ResourceFormat::BC1_RGBA_UNORM:
  case ResourceFormat::BC1_RGBA_SRGB:
    decodeBC1Block(Block, true, Output, ColorInterpolation);
    return;
  case ResourceFormat::BC2_UNORM:
  case ResourceFormat::BC2_SRGB:
    decodeBC2Block(Block, Output, ColorInterpolation);
    return;
  case ResourceFormat::BC3_UNORM:
  case ResourceFormat::BC3_SRGB:
    decodeBC3Block(Block, Output, AlphaRounding, ColorInterpolation);
    return;
  case ResourceFormat::BC7_UNORM:
  case ResourceFormat::BC7_SRGB:
    decodeBC7Block(Block, Output);
    return;
  case ResourceFormat::BC4_UNORM:
    decodeBC4Block(Block, false, Output, Precision);
    return;
  case ResourceFormat::BC4_SNORM:
    decodeBC4Block(Block, true, Output, Precision);
    return;
  case ResourceFormat::BC5_UNORM:
    decodeBC5Block(Block, false, Output, Precision);
    return;
  case ResourceFormat::BC5_SNORM:
    decodeBC5Block(Block, true, Output, Precision);
    return;
  case ResourceFormat::BC6H_UFLOAT:
  case ResourceFormat::BC6H_SFLOAT: {
    uint16_t RGB[16 * 3];
    decodeBC6HBlock(Block, Format == ResourceFormat::BC6H_SFLOAT, RGB);
    auto *Out16 = reinterpret_cast<uint16_t *>(Output);
    for (uint32_t T = 0; T != 16; ++T) {
      Out16[T * 4] = RGB[T * 3];
      Out16[T * 4 + 1] = RGB[T * 3 + 1];
      Out16[T * 4 + 2] = RGB[T * 3 + 2];
      Out16[T * 4 + 3] = 0x3c00;
    }
    return;
  }
  default:
    llvm_unreachable("not a BC ResourceFormat");
  }
}

bool feme::image::allocateBCImageForSampling(const FemeImageDescriptor &Image,
                                             DecodedBCImage &Result,
                                             BC45Precision Precision) {
  auto Format = static_cast<ResourceFormat>(Image.Format);
  assert(isBCFormat(Format) && Image.Data && Image.MipLayouts &&
         Image.MipLayoutCount == Image.MipLevels);
  auto Target = bcSamplingTarget(Format, Precision);
  bool Volume =
      Image.Dimension == static_cast<uint32_t>(ImageDimension::Texture3D);
  auto Layouts = computeSubresourceLayouts(
      Volume, Image.Width, Image.Height, Image.Depth, Image.MipLevels,
      Image.ArrayLayers, 1, 1, 1, Target.BytesPerTexel);
  if (Layouts.second > std::numeric_limits<size_t>::max())
    return false;
  auto Texels =
      std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[Layouts.second]);
  if (!Texels)
    return false;
  Result.Texels = std::move(Texels);
  Result.SizeInBytes = Layouts.second;
  Result.MipLayouts = std::move(Layouts.first);
  return true;
}

void feme::image::decodeBCImageBlockForSampling(
    const FemeImageDescriptor &Image, DecodedBCImage &Result, uint32_t Level,
    uint32_t Slice, uint32_t X, uint32_t Y, BC3AlphaRounding AlphaRounding,
    BCColorInterpolation ColorInterpolation, BC45Precision Precision) {
  auto Format = static_cast<ResourceFormat>(Image.Format);
  auto Target = bcSamplingTarget(Format, Precision);
  uint32_t Width = std::max(1u, Image.Width >> Level);
  uint32_t Height = std::max(1u, Image.Height >> Level);
  assert(X < Width && Y < Height && X % 4 == 0 && Y % 4 == 0);
  alignas(uint16_t) std::array<uint8_t, 128> Block{};
  const auto &Source = Image.MipLayouts[Level];
  const auto &Destination = Result.MipLayouts[Level];
  const auto *Input = static_cast<const uint8_t *>(Image.Data) + Source.Offset +
                      uint64_t(Slice) * Source.SlicePitch +
                      uint64_t(Y / 4) * Source.RowPitch +
                      uint64_t(X / 4) * bytesPerBlock(Format);
  decodeBCBlock(Format, Input, Block.data(), AlphaRounding, ColorInterpolation,
                Precision);
  uint32_t CopyWidth = std::min(4u, Width - X);
  uint32_t CopyHeight = std::min(4u, Height - Y);
  for (uint32_t Row = 0; Row < CopyHeight; ++Row)
    std::memcpy(Result.Texels.get() + Destination.Offset +
                    uint64_t(Slice) * Destination.SlicePitch +
                    uint64_t(Y + Row) * Destination.RowPitch +
                    uint64_t(X) * Target.BytesPerTexel,
                Block.data() + Row * 4 * Target.BytesPerTexel,
                CopyWidth * Target.BytesPerTexel);
}

bool feme::image::decodeBCImageForSampling(
    const FemeImageDescriptor &Image, DecodedBCImage &Result,
    BC3AlphaRounding AlphaRounding, BCColorInterpolation ColorInterpolation,
    BC45Precision Precision) {
  if (!allocateBCImageForSampling(Image, Result, Precision))
    return false;
  bool Volume =
      Image.Dimension == static_cast<uint32_t>(ImageDimension::Texture3D);
  for (uint32_t L = 0; L < Image.MipLevels; ++L) {
    uint32_t Width = std::max(1u, Image.Width >> L);
    uint32_t Height = std::max(1u, Image.Height >> L);
    uint32_t Slices =
        Volume ? std::max(1u, Image.Depth >> L) : Image.ArrayLayers;
    for (uint32_t S = 0; S < Slices; ++S)
      for (uint32_t Y = 0; Y < Height; Y += 4)
        for (uint32_t X = 0; X < Width; X += 4)
          decodeBCImageBlockForSampling(Image, Result, L, S, X, Y,
                                        AlphaRounding, ColorInterpolation,
                                        Precision);
  }
  return true;
}
