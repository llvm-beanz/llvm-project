//===- YcbcrConversion.h - Explicit YCbCr sampling reconstruction -*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_LIB_VULKAN_YCBCRCONVERSION_H
#define FEME_LIB_VULKAN_YCBCRCONVERSION_H

#include "feme/Target/CPU/RuntimeABI.h"
#include "llvm/Support/Error.h"
#include <array>
#include <vector>
#include <vulkan/vulkan_core.h>

namespace feme::vulkan {
class Image;

struct DecodedYcbcrImage {
  std::vector<uint8_t> Texels;
  std::vector<cpu::FemeImageSubresourceLayout> MipLayouts;
};

/// Converts logical (Cr, Y, Cb, A) UNORM8 components after applying the
/// conversion's mapping, without clamping the resulting RGB values.
std::array<double, 4>
convertYcbcrColor(std::array<double, 4> Color,
                  const VkSamplerYcbcrConversionCreateInfo &Conversion);

/// Explicit nearest reconstruction of the supported 8-bit 4:2:0 planes.
llvm::Expected<DecodedYcbcrImage> decodeYcbcrImageForSampling(
    const Image &Img, uint32_t Mip, uint32_t Layer,
    const VkSamplerYcbcrConversionCreateInfo &Conversion);
} // namespace feme::vulkan

#endif
