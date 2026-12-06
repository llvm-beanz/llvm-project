//===- YcbcrConversion.cpp - Explicit YCbCr sampling reconstruction
//--------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "YcbcrConversion.h"
#include "Format.h"
#include "Image.h"
#include <algorithm>
#include <cstring>

using namespace feme;
using namespace feme::vulkan;
using namespace llvm;

std::array<double, 4> feme::vulkan::convertYcbcrColor(
    std::array<double, 4> Color,
    const VkSamplerYcbcrConversionCreateInfo &Conversion) {
  std::array<VkComponentSwizzle, 4> Mapping{
      Conversion.components.r, Conversion.components.g, Conversion.components.b,
      Conversion.components.a};
  auto Original = Color;
  for (unsigned C = 0; C != 4; ++C) {
    if (Mapping[C] == VK_COMPONENT_SWIZZLE_ZERO)
      Color[C] = 0;
    else if (Mapping[C] == VK_COMPONENT_SWIZZLE_ONE)
      Color[C] = 1;
    else {
      unsigned Source = Mapping[C] == VK_COMPONENT_SWIZZLE_IDENTITY
                            ? C
                            : unsigned(Mapping[C] - VK_COMPONENT_SWIZZLE_R);
      Color[C] = Original[Source];
    }
  }
  if (Conversion.ycbcrModel == VK_SAMPLER_YCBCR_MODEL_CONVERSION_RGB_IDENTITY)
    return Color;
  for (unsigned C = 0; C != 3; ++C) {
    if (Conversion.ycbcrRange == VK_SAMPLER_YCBCR_RANGE_ITU_NARROW) {
      Color[C] = (Color[C] * 255 - (C == 1 ? 16 : 128)) / (C == 1 ? 219 : 224);
    } else if (C != 1) {
      Color[C] -= 128. / 255;
    }
  }
  if (Conversion.ycbcrModel == VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_IDENTITY)
    return Color;
  double Kr, Kb;
  switch (Conversion.ycbcrModel) {
  case VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601:
    Kr = 0.299;
    Kb = 0.114;
    break;
  case VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709:
    Kr = 0.2126;
    Kb = 0.0722;
    break;
  case VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_2020:
    Kr = 0.2627;
    Kb = 0.0593;
    break;
  default:
    llvm_unreachable("conversion model validated at creation");
  }
  double Cr = Color[0], Y = Color[1], Cb = Color[2], Kg = 1 - Kr - Kb;
  return {Y + 2 * (1 - Kr) * Cr,
          Y - 2 * Kb * (1 - Kb) / Kg * Cb - 2 * Kr * (1 - Kr) / Kg * Cr,
          Y + 2 * (1 - Kb) * Cb, Color[3]};
}

Expected<DecodedYcbcrImage> feme::vulkan::decodeYcbcrImageForSampling(
    const Image &Img, uint32_t Mip, uint32_t Layer,
    const VkSamplerYcbcrConversionCreateInfo &Conversion) {
  if (Mip >= Img.mipLevels() || Layer >= Img.arrayLayers() ||
      !Img.dataForRange(0, Img.sizeInBytes()))
    return createStringError(
        inconvertibleErrorCode(),
        "YCbCr sampling source is unbound or out of range");
  auto Format = mapVkFormat(Conversion.format);
  if (!Format || !cpu::isYcbcrFormat(*Format) || *Format != Img.format() ||
      Conversion.chromaFilter != VK_FILTER_NEAREST)
    return createStringError(inconvertibleErrorCode(),
                             "unsupported YCbCr sampling format");
  uint32_t Width = std::max(1u, Img.width() >> Mip);
  uint32_t Height = std::max(1u, Img.height() >> Mip);
  DecodedYcbcrImage Result;
  Result.Texels.resize(uint64_t(Width) * Height * 16);
  Result.MipLayouts.push_back(
      {0, uint64_t(Width) * 16, uint64_t(Width) * Height * 16, 0});
  for (uint32_t Y = 0; Y != Height; ++Y)
    for (uint32_t X = 0; X != Width; ++X) {
      std::array<double, 4> Color{};
      auto Read = [&](unsigned Plane, int PX, int PY, unsigned Component) {
        uint32_t W = Plane ? (Width + 1) / 2 : Width;
        uint32_t H = Plane ? (Height + 1) / 2 : Height;
        PX = std::clamp(PX, 0, int(W) - 1);
        PY = std::clamp(PY, 0, int(H) - 1);
        auto *P = static_cast<const uint8_t *>(Img.planePointer(Plane, PX, PY));
        return double(P[Component]) / 255;
      };
      auto Chroma = [&](unsigned Plane, unsigned Component) {
        // Explicit nearest uses one chroma sample per 2x2 luma group,
        // including odd coordinates (not round-to-next at cosited ties).
        return Read(Plane, X / 2, Y / 2, Component);
      };
      bool TwoPlane =
          Img.format() == cpu::ResourceFormat::G8_B8R8_2PLANE_420_UNORM;
      Color = {Chroma(TwoPlane ? 1 : 2, TwoPlane ? 1 : 0), Read(0, X, Y, 0),
               Chroma(1, 0), 1};
      auto Converted = convertYcbcrColor(Color, Conversion);
      std::array<float, 4> Texel{};
      for (unsigned C = 0; C != 4; ++C)
        Texel[C] = Converted[C];
      std::memcpy(Result.Texels.data() + (uint64_t(Y) * Width + X) * 16,
                  Texel.data(), 16);
    }
  return Result;
}
