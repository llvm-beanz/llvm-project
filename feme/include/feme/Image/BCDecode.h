//===- BCDecode.h - BC1-5 (S3TC/RGTC) block decoder --------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// WARP roadmap WS1(a) (feme/docs/WARPRoadmap.md): the BC1-5 block decoder
// `feme::vulkan::BCDecode.*` already implemented (roadmap H8i) never
// actually examined a `VkFormat` or any other Vulkan type -- like WS0's own
// block-geometry/subresource-layout extractions, it is a pure bitstream
// decoder shared verbatim by any future Direct3D frontend (DXGI's own
// `DXGI_FORMAT_BC{1,2,3,4,5}_*` name the identical S3TC/RGTC bitstreams).
// This header moves it into `FeMeImage` unchanged; `feme::vulkan::BCDecode.h`
// now forwards to it so every existing Vulkan caller is unaffected.
//
// Roadmap H8i (deferred from H8c's own scoping pass): a real decoder for
// the five S3TC/RGTC block-compressed formats collectively named "BC1"
// through "BC5" -- `decodeBC1Block` (opaque or 1-bit-punchthrough-alpha
// RGB, `VK_FORMAT_BC1_RGB(A)_{UNORM,SRGB}_BLOCK`, 4 formats),
// `decodeBC2Block`/`decodeBC3Block` (RGBA with explicit or interpolated
// alpha, `VK_FORMAT_BC{2,3}_{UNORM,SRGB}_BLOCK`, 2 formats each), and
// `decodeBC4Block`/`decodeBC5Block` (one or two independent
// interpolated-single-channel blocks, `VK_FORMAT_BC{4,5}_{UNORM,SNORM}
// _BLOCK`, 2 formats each) -- covering 12 of the 16 `VK_FORMAT_BC*`
// formats. This file implements the algorithm the Khronos S3TC/RGTC
// bitstream specification defines
// (`https://github.com/KhronosGroup/DataFormat/blob/master/s3tc.txt`/
// `rgtc.txt`) -- the same specification (and, cross-checked directly
// against its own reference decoder while writing this,
// `VK-GL-CTS`'s own `tcuCompressedTexture.cpp`) a compliant
// hardware/software decoder anywhere must follow to produce the one
// correct answer for a given block; there is no FeMe-specific design
// choice here.
//
// BC6H (`VK_FORMAT_BC6H_*`, HDR half-float endpoint interpolation) and
// BC7 (`VK_FORMAT_BC7_*`, 8 modes with a large per-mode
// partition/rotation/index-selection space) -- the other 4 of the 16
// `VK_FORMAT_BC*` formats -- are dramatically more complex than BC1-5
// and are not attempted in this file at all; see `BC6HDecode.h`/
// `BC7Decode.h`.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_IMAGE_BCDECODE_H
#define FEME_IMAGE_BCDECODE_H

#include <cstdint>

namespace feme::image {

enum class BC3AlphaRounding { Truncate, Nearest };
enum class BCColorInterpolation { Exact, Fixed8 };
enum class BC45Precision { Packed8, Normalized16 };

/// Decodes one 8-byte (64-bit) BC1 block -- a `color0`/`color1` RGB565
/// pair plus a 2-bit-per-texel index -- into 16 RGBA8 texels, written
/// row-major (row 0 first, left to right) to \p Output as 4 bytes (R, G,
/// B, A) per texel; \p Output must have room for 64 bytes. Whether the
/// block is in 4-color (opaque) or 3-color-plus-black mode is
/// determined purely by comparing the block's own raw `color1`/`color0`
/// 16-bit words (`color1 > color0`, matching this project's own
/// reference, `VK-GL-CTS`'s `tcuCompressedTexture.cpp`'s
/// `decompressBc1`, exactly -- a corner case at `color0 == color1` that
/// the Khronos specification's own prose describes slightly
/// differently, see `BCDecode.cpp`'s own comment on this). When
/// \p HasAlpha is true (`VK_FORMAT_BC1_RGBA_*_BLOCK`) and the block is
/// in 3-color mode, a texel whose own index is exactly 3 decodes to
/// fully transparent (RGBA = `{0, 0, 0, 0}`); when \p HasAlpha is false
/// (`VK_FORMAT_BC1_RGB_*_BLOCK`), that same texel instead decodes to
/// opaque black (RGBA = `{0, 0, 0, 255}`). Every other texel is fully
/// opaque.
/// Fixed8 selects WARP color interpolation and its strict color0 > color1
/// four-color test; Exact preserves the existing Khronos-reference behavior.
void decodeBC1Block(
    const uint8_t Block[8], bool HasAlpha, uint8_t *Output,
    BCColorInterpolation ColorInterpolation = BCColorInterpolation::Exact);

/// Decodes one 16-byte (128-bit) BC2 block -- 64 bits of explicit 4-bit-
/// per-texel alpha followed by a 64-bit BC1-shaped color block, always
/// treated as 4-color (opaque) mode regardless of the color block's own
/// `color0`/`color1` comparison -- into 16 RGBA8 texels, same row-major
/// output convention as \c decodeBC1Block; \p Output must have room for
/// 64 bytes. Exact retains integer thirds; Fixed8 uses WARP's 85/256 fraction.
void decodeBC2Block(
    const uint8_t Block[16], uint8_t *Output,
    BCColorInterpolation ColorInterpolation = BCColorInterpolation::Exact);

/// Decodes one 16-byte (128-bit) BC3 block -- 64 bits of interpolated
/// (BC4-shaped) alpha followed by a 64-bit BC1-shaped color block,
/// always treated as 4-color (opaque) mode regardless of the color
/// block's own `color0`/`color1` comparison -- into 16 RGBA8 texels,
/// same row-major output convention as \c decodeBC1Block; \p Output
/// must have room for 64 bytes. The default preserves Khronos-reference
/// truncation; Nearest selects WARP-compatible UNORM alpha interpolation.
void decodeBC3Block(
    const uint8_t Block[16], uint8_t *Output,
    BC3AlphaRounding AlphaRounding = BC3AlphaRounding::Truncate,
    BCColorInterpolation ColorInterpolation = BCColorInterpolation::Exact);

/// Decodes one 8-byte (64-bit) BC4 block -- an `endpoint0`/`endpoint1`
/// pair plus a 3-bit-per-texel index selecting one of 8 interpolated
/// (or, in the "3-bit-index, endpoint0 <= endpoint1" case, min/max)
/// values between them -- into 16 single-channel texels, written
/// row-major to \p Output (which must have room for 16 bytes). For
/// \p Signed == false, each output byte is an unsigned `[0, 255]` UNORM
/// value; for \p Signed == true, each output byte, reinterpreted as
/// `int8_t`, is a signed `[-127, 127]` SNORM value (an endpoint byte of
/// exactly -128 is not a valid encoder output per the specification,
/// but is still handled, per the specification's own explicit rule,
/// identically to -127).
/// Normalized16 instead writes sixteen native-endian 16-bit UNORM/SNORM
/// values (32 bytes), truncating once after scaled endpoint interpolation.
/// Its SNORM mode comparison uses the original signed endpoint bytes before
/// clamping -128 to -127, matching WARP.
void decodeBC4Block(const uint8_t Block[8], bool Signed, uint8_t *Output,
                    BC45Precision Precision = BC45Precision::Packed8);

/// Decodes one 16-byte (128-bit) BC5 block -- two independent BC4-shaped
/// 64-bit sub-blocks, the first decoding to a red channel and the
/// second to a green channel -- into 16 two-channel (R, G) texels,
/// written row-major to \p Output (which must have room for 32 bytes,
/// R then G per texel), using the same UNORM/SNORM output convention as
/// \c decodeBC4Block for each channel independently.
/// Normalized16 writes two 16-bit channels per texel (64 bytes).
void decodeBC5Block(const uint8_t Block[16], bool Signed, uint8_t *Output,
                    BC45Precision Precision = BC45Precision::Packed8);

} // namespace feme::image

#endif // FEME_IMAGE_BCDECODE_H
