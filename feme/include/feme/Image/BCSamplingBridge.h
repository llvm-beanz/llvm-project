//===- BCSamplingBridge.h - BC decode-on-read bridge ------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_IMAGE_BCSAMPLINGBRIDGE_H
#define FEME_IMAGE_BCSAMPLINGBRIDGE_H

#include "feme/Image/BCDecode.h"
#include "feme/Target/CPU/RuntimeABI.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace feme::image {

struct BCSamplingTarget {
  feme::cpu::ResourceFormat Format;
  uint32_t BytesPerTexel;
};

/// Format must be a BC format. Output must hold sixteen target texels.
BCSamplingTarget
bcSamplingTarget(feme::cpu::ResourceFormat Format,
                 BC45Precision Precision = BC45Precision::Packed8);
void decodeBCBlock(
    feme::cpu::ResourceFormat Format, const uint8_t *Block, uint8_t *Output,
    BC3AlphaRounding AlphaRounding = BC3AlphaRounding::Truncate,
    BCColorInterpolation ColorInterpolation = BCColorInterpolation::Exact,
    BC45Precision Precision = BC45Precision::Packed8);

struct DecodedBCImage {
  std::unique_ptr<uint8_t[]> Texels;
  uint64_t SizeInBytes = 0;
  std::vector<feme::cpu::FemeImageSubresourceLayout> MipLayouts;
};

/// Allocate packed texels/layouts without reading any compressed source data.
/// Texels must be decoded before use. Returns false on allocation failure.
bool allocateBCImageForSampling(
    const feme::cpu::FemeImageDescriptor &Image, DecodedBCImage &Result,
    BC45Precision Precision = BC45Precision::Packed8);

/// Decode one block of an already span-validated image into allocated Result.
/// X/Y are block-aligned texel coordinates; logical tail texels are clipped.
void decodeBCImageBlockForSampling(
    const feme::cpu::FemeImageDescriptor &Image, DecodedBCImage &Result,
    uint32_t Level, uint32_t Slice, uint32_t X, uint32_t Y,
    BC3AlphaRounding AlphaRounding = BC3AlphaRounding::Truncate,
    BCColorInterpolation ColorInterpolation = BCColorInterpolation::Exact,
    BC45Precision Precision = BC45Precision::Packed8);

/// Decode an already span-validated, non-null BC descriptor into packed texels.
/// Returns false on allocation failure. The caller retains Result through use
/// of its texels/layouts and applies bcSamplingTarget and the original format's
/// compressedFormatBorderComponentMask to its runtime descriptor.
bool decodeBCImageForSampling(
    const feme::cpu::FemeImageDescriptor &Image, DecodedBCImage &Result,
    BC3AlphaRounding AlphaRounding = BC3AlphaRounding::Truncate,
    BCColorInterpolation ColorInterpolation = BCColorInterpolation::Exact,
    BC45Precision Precision = BC45Precision::Packed8);

} // namespace feme::image

#endif
