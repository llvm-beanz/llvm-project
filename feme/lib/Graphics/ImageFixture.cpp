//===- ImageFixture.cpp - Textual image fixture read/write --------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Two encodings are used for one texel, chosen per format (see
// "getFormatInfo"'s own comment): a single concatenated hex integer -- one
// zero-padded chunk of `ComponentBytes * 2` hex digits per component, most
// significant component first, matching feme/docs/Design.md's own
// `r8g8b8a8-unorm` example -- for integer/normalized formats, or a
// comma-joined, per-component fixed-precision decimal for floating-point
// ones (a single decimal token cannot hold more than one component, so a
// multi-component float texel is still exactly one whitespace-delimited
// token, just an internally-delimited one). Each hex/decimal component is
// the component's raw bit pattern / value, stored into (or read from) the
// image's backing bytes in the host's native layout -- the same layout
// `feme::cpu::FemeImageDescriptor::Data` already uses -- so a parsed
// fixture is usable directly as image heap storage.
//
//===----------------------------------------------------------------------===//

#include "feme/Graphics/ImageFixture.h"
#include "feme/Target/CPU/RuntimeABI.h"

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <cmath>
#include <cstring>

using namespace llvm;
using namespace feme::cpu;

namespace feme::graphics {

namespace {

/// Converts one IEEE-754 binary16 ("half float") bit pattern to a `float`.
/// (Roadmap H8o) Used by the generic float pack/unpack path below for any
/// 2-byte-per-component float format (`R16G16B16A16_FLOAT`, and so
/// `BC6HDecode.h`'s own decoded shape once blitted) -- mirrors
/// `Executor.cpp`'s own private `halfBitsToFloat`, reimplemented here
/// rather than shared since that copy is local to vertex-attribute fetch
/// and this file has no dependency on `Executor.cpp`.
float halfBitsToFloat(uint16_t Bits) {
  APFloat Half(APFloat::IEEEhalf(), APInt(16, Bits));
  bool LosesInfo;
  Half.convert(APFloat::IEEEsingle(), APFloat::rmNearestTiesToEven,
               &LosesInfo);
  return Half.convertToFloat();
}

/// The inverse of `halfBitsToFloat`: rounds \p F to the nearest binary16
/// value and returns its bit pattern.
uint16_t floatToHalfBits(float F) {
  bool LosesInfo;
  APFloat Value(F);
  Value.convert(APFloat::IEEEhalf(), APFloat::rmNearestTiesToEven,
                &LosesInfo);
  return static_cast<uint16_t>(Value.bitcastToAPInt().getZExtValue());
}

/// (Roadmap L260) Rounds \p V to the nearest integer using "round to
/// nearest, ties to even" -- the rounding mode the Vulkan spec's own
/// fixed-point conversion formulas require (see e.g. 46.2 "Conversion
/// from Floating-Point to Normalized Fixed-Point"), *not*
/// `std::lround`'s "ties away from zero" (a C-standard-mandated
/// behavior that ignores the current floating-point rounding-direction
/// mode entirely). `std::llrint` instead honors that mode, which
/// defaults to `FE_TONEAREST` (round-to-nearest-even) in every
/// environment this ICD runs in. The difference is invisible for wide
/// channels (a tie is astronomically rare once divided down into a
/// 16-/10-/8-bit field), but `R10G10B10A2_SNORM`'s 2-bit alpha channel
/// has so few representable values that a tie (`V == 0.5`) is common in
/// practice -- `std::lround` rounding it up to `1` when the spec (and
/// every other conformant driver) rounds it down to the even `0` is
/// exactly the CTS `a2b10g10r10_snorm_pack32` off-by-one-ULP alpha
/// mismatch this fixes.
int64_t roundTiesToEven(double V) { return std::llrint(V); }

/// (Roadmap H8q) Returns `floor(log2(X))` for a finite, positive `double`
/// `X`, via `std::frexp` (which returns a mantissa in `[0.5, 1.0)` and an
/// exponent `E` such that `X == mantissa * 2^E`, so `E - 1` is the floor)
/// rather than `std::log2`, matching the Khronos
/// `EXT_texture_shared_exponent` spec's own reference "FloorLog2" helper
/// exactly (that helper is itself defined in terms of an IEEE-754
/// exponent-field extraction, which `std::frexp` computes portably here).
int32_t floorLog2(double X) {
  int Exp;
  std::frexp(X, &Exp);
  return Exp - 1;
}

/// Decodes one sRGB-encoded component (`[0, 1]`) to linear light, the IEC
/// 61966-2-1 piecewise transfer function "Texture layout and formats"
/// calls for -- the read/blend-side counterpart of `linearToSRGB` below.
/// Mirrors `FeMeRuntimeCPU.c`'s own `femeRTSRGBToLinear` (used there for
/// sampling an `_UNORM_SRGB`-format texture); reimplemented here since
/// this file has no dependency on that runtime translation unit. Alpha is
/// never sRGB-encoded by convention, so callers apply this to color
/// channels only.
double srgbToLinear(double C) {
  return C <= 0.04045 ? C / 12.92 : std::pow((C + 0.055) / 1.055, 2.4);
}

/// The inverse of `srgbToLinear`: encodes one linear-light component
/// (`[0, 1]`) to its sRGB-encoded representation -- needed when *writing*
/// a fragment's linear-space color to an `_UNORM_SRGB`-format color
/// attachment (roadmap L125x), matching `srgbToLinear`'s own "alpha is
/// never sRGB-encoded" convention.
double linearToSRGB(double C) {
  return C <= 0.0031308 ? C * 12.92
                       : 1.055 * std::pow(C, 1.0 / 2.4) - 0.055;
}

/// (Roadmap H8q) Encodes an RGB triple (`Clear[0..2]`, each expected
/// non-negative -- `packClearColor`'s caller clamps below) into
/// `VK_FORMAT_E5B9G9R9_UFLOAT_PACK32`'s shared-exponent word: three
/// independent 9-bit unsigned mantissas (R, G, B, packed LSB-up) sharing
/// one 5-bit exponent field (bias 15) at the top. Mirrors the Khronos
/// `EXT_texture_shared_exponent` spec's own reference `FloatsToRGB9E5`
/// algorithm: clamp each channel to `[0, MAX_RGB9E5]`, choose the
/// smallest shared exponent `ExpShared` that can represent the single
/// largest channel without mantissa overflow, round each channel to that
/// exponent's own 9-bit mantissa, then bump `ExpShared` once more and
/// re-round if rounding overflowed the mantissa field.
uint32_t encodeRGB9E5(double R, double G, double B) {
  constexpr int32_t Bias = 15;
  constexpr int32_t MantissaBits = 9;
  constexpr int32_t MaxExp = 31; // 5-bit field, max biased exponent.
  const double MaxValue = (511.0 / 512.0) * std::ldexp(1.0, MaxExp - Bias);
  R = std::clamp(R, 0.0, MaxValue);
  G = std::clamp(G, 0.0, MaxValue);
  B = std::clamp(B, 0.0, MaxValue);
  double MaxRGB = std::max({R, G, B});
  int32_t ExpShared;
  if (MaxRGB <= 0.0) {
    ExpShared = 0;
  } else {
    int32_t Floor = std::max(floorLog2(MaxRGB), -Bias - 1);
    ExpShared = std::min(Floor + 1 + Bias, MaxExp);
  }
  double Denom = std::ldexp(1.0, ExpShared - Bias - MantissaBits);
  auto Round = [](double V, double D) -> uint32_t {
    return static_cast<uint32_t>(std::lround(V / D));
  };
  uint32_t Rm = Round(R, Denom), Gm = Round(G, Denom), Bm = Round(B, Denom);
  uint32_t MaxM = std::max({Rm, Gm, Bm});
  if (MaxM > 511u && ExpShared < MaxExp) {
    // Rounding pushed the mantissa one bit too wide for this exponent --
    // bump the shared exponent once more and re-round every channel, per
    // the reference algorithm's own overflow handling.
    ++ExpShared;
    Denom = std::ldexp(1.0, ExpShared - Bias - MantissaBits);
    Rm = Round(R, Denom), Gm = Round(G, Denom), Bm = Round(B, Denom);
  }
  Rm = std::min(Rm, 511u);
  Gm = std::min(Gm, 511u);
  Bm = std::min(Bm, 511u);
  return (Rm & 0x1FFu) | ((Gm & 0x1FFu) << 9) | ((Bm & 0x1FFu) << 18) |
         (static_cast<uint32_t>(ExpShared) << 27);
}

/// (Roadmap H8q) The inverse of `encodeRGB9E5` above: decodes
/// `VK_FORMAT_E5B9G9R9_UFLOAT_PACK32`'s shared-exponent word into an RGB
/// triple, each channel equal to `mantissa * 2^(exponent - 15 - 9)`.
void decodeRGB9E5(uint32_t Word, double &R, double &G, double &B) {
  uint32_t ExpBits = (Word >> 27) & 0x1Fu;
  double Scale = std::ldexp(1.0, static_cast<int32_t>(ExpBits) - 15 - 9);
  R = static_cast<double>(Word & 0x1FFu) * Scale;
  G = static_cast<double>((Word >> 9) & 0x1FFu) * Scale;
  B = static_cast<double>((Word >> 18) & 0x1FFu) * Scale;
}

/// (Roadmap L411b) Rounds a non-negative \p Value directly to an
/// unsigned minifloat field with a 5-bit exponent (binary16's own bias,
/// 15) and \p MantissaBits mantissa bits, in a single round-to-nearest-
/// ties-to-even step from \p Value's full `double` precision -- mirrors
/// `runtime/CPU/FeMeRuntimeCPU.c`'s `packUnsignedMinifloat`.
///
/// This replaces the previous two-step approach (round to binary16 via
/// `floatToHalfBits`, then right-shift that *already-rounded* 10-bit
/// mantissa down to this field's narrower one): rounding twice -- once
/// to 10 mantissa bits, again to this field's 5 or 6 -- is a classic
/// "double rounding" bug, and can disagree with a single correctly-
/// rounded conversion in roughly 1.5-3% of inputs (verified with a
/// standalone Python simulation against this project's own two-step
/// code before writing this). dEQP-VK's reference renderer
/// (`tcuFloat.hpp`'s `Float<..>` template) converts directly from
/// `float`/`double` in one step, so `b10g11r11_ufloat_pack32`'s
/// multi-pass dual-source-blend tests -- which round-trip every pixel
/// through this encode on every blended draw via `Executor.cpp`'s
/// `mergeColor` -- can compound a handful of these disagreements across
/// four overlapping draws into a visible image-comparison Fail, even
/// after L411's own truncate-vs-round-to-nearest fix (which only fixed
/// the *bias direction* of the second rounding step, not the double
/// rounding itself).
uint32_t packUnsignedMinifloat(double Value, unsigned MantissaBits) {
  constexpr int ExpBits = 5;
  constexpr int Bias = 15;
  if (!(Value > 0.0)) // Also catches NaN (propagates as 0, same as the
                       // existing `std::max(X, 0.0)` callers below did).
    return 0;
  if (std::isinf(Value))
    return ((1u << ExpBits) - 1u) << MantissaBits;

  uint64_t Bits;
  std::memcpy(&Bits, &Value, sizeof(Bits));
  int Exp = static_cast<int>((Bits >> 52) & 0x7FFu) - 1023;
  uint64_t Mantissa = Bits & ((1ull << 52) - 1);
  uint64_t Full = (1ull << 52) | Mantissa; // 53-bit significand, implicit
                                           // leading 1 included.

  const int EMin = 1 - Bias;
  const int EMax = ((1 << ExpBits) - 2) - Bias;

  int Shift = (Exp < EMin) ? (EMin - Exp) + (52 - static_cast<int>(MantissaBits))
                           : (52 - static_cast<int>(MantissaBits));
  if (Shift <= 0) // Overflow: Value's exponent is already far beyond
                  // what any double-rounding could have reached.
    return ((1u << ExpBits) - 1u) << MantissaBits;
  // Underflow: `Full` is always a 53-bit significand (bit 52 set, plus up
  // to 52 mantissa bits), so once `Shift >= 54` the entire significand
  // shifts out and `Full` (< 2^53 <= 2^(Shift-1)) can never reach the
  // halfway-rounding point either -- the correctly-rounded result is
  // always a flat zero. Values this far below the format's own smallest
  // denormal (e.g. a blit's bilinear blend producing a double on the
  // order of 1e-18, far smaller than an 11-bit minifloat's ~1e-7 denormal
  // floor) previously fell through to `Half = 1ull << (Shift - 1)` with
  // `Shift - 1 >= 64`, a 64-bit shift-by-overflow that is undefined
  // behavior in C++ and was observed (CTS `blit_image.all_formats.color`,
  // roadmap L419(e)) to produce a garbage, non-zero result that corrupted
  // not just this channel's own field but its neighbors' once OR'd
  // together in `encodeR11G11B10Float`.
  if (Shift >= 54)
    return 0;

  uint64_t Half = 1ull << (Shift - 1);
  uint64_t Trunc = Full >> Shift;
  uint64_t Rem = Full & ((1ull << Shift) - 1);
  if (Rem > Half || (Rem == Half && (Trunc & 1)))
    ++Trunc; // Round to nearest, ties to even.

  uint32_t ExpField, MantField;
  if (Exp < EMin) {
    ExpField = 0;
    MantField = static_cast<uint32_t>(Trunc);
    if (MantField >= (1u << MantissaBits)) {
      // Rounded up into the smallest normal value.
      ExpField = 1;
      MantField -= (1u << MantissaBits);
    }
  } else if (Trunc >= (1ull << (MantissaBits + 1))) {
    // Rounding carried past the (already-present) implicit leading 1.
    ExpField = static_cast<uint32_t>(Exp + Bias) + 1;
    MantField = 0;
  } else {
    ExpField = static_cast<uint32_t>(Exp + Bias);
    MantField = static_cast<uint32_t>(Trunc - (1ull << MantissaBits));
  }
  if (ExpField > static_cast<uint32_t>(EMax + Bias))
    return ((1u << ExpBits) - 1u) << MantissaBits; // Overflow to infinity.
  return (ExpField << MantissaBits) | MantField;
}

/// (Roadmap L134(i)) Encodes an RGB triple into
/// `VK_FORMAT_B10G11R11_UFLOAT_PACK32`'s packed word: from the LSB up, an
/// 11-bit unsigned float for R (6-bit mantissa, 5-bit exponent), another
/// 11-bit float for G, then a 10-bit unsigned float for B (5-bit
/// mantissa, 5-bit exponent) -- mirrors
/// `runtime/CPU/FeMeRuntimeCPU.c`'s `femeRTPackR11G11B10Float`: clamp
/// each channel non-negative, then round directly to that field's own
/// 6- or 5-bit mantissa via `packUnsignedMinifloat` (Roadmap L411b).
uint32_t encodeR11G11B10Float(double R, double G, double B) {
  uint32_t R11 = packUnsignedMinifloat(std::max(R, 0.0), 6);
  uint32_t G11 = packUnsignedMinifloat(std::max(G, 0.0), 6);
  uint32_t B10 = packUnsignedMinifloat(std::max(B, 0.0), 5);
  return R11 | (G11 << 11) | (B10 << 22);
}

/// The inverse of `encodeR11G11B10Float` above: decodes
/// `VK_FORMAT_B10G11R11_UFLOAT_PACK32`'s packed word into an RGB triple
/// (each field's own narrower exponent+mantissa bit pattern is
/// left-shifted back up into binary16's own layout before decoding via
/// `halfBitsToFloat`, mirroring
/// `femeRTUnpackR11G11B10Float`'s own shift amounts).
void decodeR11G11B10Float(uint32_t Word, double &R, double &G, double &B) {
  uint32_t R10 = ((Word & 0x7FFu) << 4) & 0xFFFFu;
  uint32_t G10 = (((Word >> 11) & 0x7FFu) << 4) & 0xFFFFu;
  uint32_t B10 = (((Word >> 22) & 0x3FFu) << 5) & 0xFFFFu;
  R = halfBitsToFloat(static_cast<uint16_t>(R10));
  G = halfBitsToFloat(static_cast<uint16_t>(G10));
  B = halfBitsToFloat(static_cast<uint16_t>(B10));
}

/// The component count/width and encoding (hex vs. decimal) one
/// `ResourceFormat` uses in a fixture. Only the formats
/// `runtime/CPU/FeMeRuntimeCPU.c`'s image helpers and feme-run's own
/// heap-image support already cover are implemented; every other format is
/// a mechanical, on-demand addition to this switch (the same "Additional
/// formats extend one helper implementation" pattern
/// feme/docs/FeMeCPUDesign.md's "Descriptor formats" already establishes),
/// not a fixture-format limitation.
struct FormatInfo {
  uint32_t Components = 0;
  uint32_t ComponentBytes = 0;
  bool IsFloat = false;
};

Expected<FormatInfo> getFormatInfo(ResourceFormat Format) {
  switch (Format) {
  case ResourceFormat::R32_FLOAT:
    return FormatInfo{1, 4, true};
  case ResourceFormat::R32G32_FLOAT:
    return FormatInfo{2, 4, true};
  case ResourceFormat::R32G32B32_FLOAT:
    return FormatInfo{3, 4, true};
  case ResourceFormat::R32G32B32A32_FLOAT:
    return FormatInfo{4, 4, true};
  case ResourceFormat::R32_UINT:
  case ResourceFormat::R32_SINT:
    return FormatInfo{1, 4, false};
  case ResourceFormat::R32G32_UINT:
  case ResourceFormat::R32G32_SINT:
    return FormatInfo{2, 4, false};
  case ResourceFormat::R32G32B32_UINT:
  case ResourceFormat::R32G32B32_SINT:
    return FormatInfo{3, 4, false};
  case ResourceFormat::R32G32B32A32_UINT:
  case ResourceFormat::R32G32B32A32_SINT:
    return FormatInfo{4, 4, false};
  case ResourceFormat::R8G8B8A8_UNORM:
  case ResourceFormat::R8G8B8A8_SNORM:
  case ResourceFormat::R8G8B8A8_UINT:
  case ResourceFormat::R8G8B8A8_SINT:
  case ResourceFormat::R8G8B8A8_UNORM_SRGB:
    return FormatInfo{4, 1, false};
  case ResourceFormat::B8G8R8A8_UNORM:
    // Same 4-byte-per-texel, 1-byte-per-component layout as
    // `R8G8B8A8_UNORM`, just with the red and blue components swapped in
    // memory (`packClearColor`/`unpackColor` handle the swap; roadmap C1).
    return FormatInfo{4, 1, false};
  // (Roadmap H8r) `B8G8R8A8_UNORM_SRGB`: the sRGB sibling of
  // `B8G8R8A8_UNORM` above, same shape.
  case ResourceFormat::B8G8R8A8_UNORM_SRGB:
    return FormatInfo{4, 1, false};
  case ResourceFormat::R16G16B16A16_FLOAT:
    return FormatInfo{4, 2, true};
  case ResourceFormat::R16G16B16A16_UNORM:
  case ResourceFormat::R16G16B16A16_SNORM:
  case ResourceFormat::R16G16B16A16_UINT:
  case ResourceFormat::R16G16B16A16_SINT:
    return FormatInfo{4, 2, false};
  case ResourceFormat::R11G11B10_FLOAT:
    // Packed into a single 4-byte word; not a per-component layout, so it
    // is described as a single opaque 4-byte "component" here (see
    // `packClearColor`/`decodeAttribute`'s own dedicated packing code for
    // this format).
    return FormatInfo{1, 4, false};
  case ResourceFormat::R10G10B10A2_UNORM:
  case ResourceFormat::R10G10B10A2_UINT:
    return FormatInfo{1, 4, false};
  // (Roadmap L234) `R10G10B10A2_SNORM`: same opaque single-packed-4-byte-
  // word shape as `R10G10B10A2_UNORM`/`_UINT` above -- H19o only added
  // this format's *name* (for diagnostics) without a `FormatInfo` entry;
  // needed now that `packClearColor`/`unpackColor` gained real support for
  // it (found via a real CTS hang, see those functions' own comments).
  case ResourceFormat::R10G10B10A2_SNORM:
    return FormatInfo{1, 4, false};
  // (Roadmap L251) `R10G10B10A2_SINT`: same opaque single-packed-4-byte-
  // word shape as `R10G10B10A2_UNORM`/`_UINT`/`_SNORM` above -- H19o only
  // added this format's *name* (for diagnostics) without a `FormatInfo`
  // entry, exactly the gap `L234` already closed for `_SNORM`; needed
  // now that `packClearColor`/`unpackColor` gained real support for it
  // below (found via a real CTS `DeviceLost`, `dEQP-VK.api.
  // image_clearing.core.clear_color_image.1d.linear.multiple_layers.
  // a2b10g10r10_sint_pack32`: this format already has a real
  // `femeRTUnpackR10G10B10A2Sint`/`femeRTPackR10G10B10A2Sint` pair in
  // the production shader-sampling runtime, `FeMeRuntimeCPU.c` -- only
  // this test-fixture layer, reached by `vkCmdClearColorImage`'s own
  // `getFixtureFormatElementSize`/`packClearColor` call chain, was
  // missing support, previously hitting `getFormatInfo`'s `default` case
  // and turning a normal transfer-usage clear into an unrecoverable
  // fatal error instead of a `VkResult` failure or a graceful clear).
  case ResourceFormat::R10G10B10A2_SINT:
    return FormatInfo{1, 4, false};
  case ResourceFormat::E5B9G9R9_UFLOAT:
    // (Roadmap H8q) Also packed into a single opaque 4-byte word, the
    // same convention `R11G11B10_FLOAT` above uses -- see
    // `packClearColor`/`unpackColor`'s own dedicated shared-exponent
    // packing code for this format.
    return FormatInfo{1, 4, false};
  case ResourceFormat::D16_UNORM:
    return FormatInfo{1, 2, false};
  case ResourceFormat::D32_FLOAT:
    return FormatInfo{1, 4, true};
  case ResourceFormat::X8_D24_UNORM:
    return FormatInfo{1, 4, false};
  case ResourceFormat::D24_UNORM_S8_UINT:
    // Depth (24 bits, stored in the low 24 bits of a 32-bit word) and
    // stencil (8 bits, the high byte) packed into one 4-byte word.
    return FormatInfo{1, 4, false};
  case ResourceFormat::D32_FLOAT_S8X24_UINT:
    // Depth (32-bit float) and stencil (8 bits, in the low byte of the
    // second word) stored as two 4-byte words.
    return FormatInfo{2, 4, false};
  case ResourceFormat::S8_UINT:
    return FormatInfo{1, 1, false};
  case ResourceFormat::A8_UNORM:
    // A single 8-bit alpha component (roadmap E5); still described as a
    // 4-logical-component clear color by `packClearColor`/`unpackColor`
    // below, exactly like `R10G10B10A2_UNORM`'s own opaque-word case.
    return FormatInfo{1, 1, false};
  case ResourceFormat::A1B5G5R5_UNORM:
    // Packed into a single 2-byte word (roadmap E5); not a per-component
    // layout, so it is described as one opaque 2-byte "component" here,
    // the same convention `R10G10B10A2_UNORM` above uses.
    return FormatInfo{1, 2, false};
  // (Roadmap L252) `VK_EXT_4444_formats`'s two formats
  // (`A4R4G4B4_UNORM`/`A4B4G4R4_UNORM`): the same name-only-diagnostic
  // gap `L251` found and fixed for `R10G10B10A2_SINT` -- roadmap E19
  // added `bytesPerBlockFor` (`Format.cpp`) support and a diagnostic
  // name for both, but never a `FormatInfo`/`packClearColor`/
  // `unpackColor` case, so any real clear/copy fatally erred instead of
  // failing gracefully (found via a real CTS `DeviceLost`, `dEQP-VK.api.
  // image_clearing.core.clear_color_image.1d.linear.multiple_layers.
  // a4b4g4r4_unorm_pack16`). Packed into a single opaque 2-byte word,
  // same convention as `A1B5G5R5_UNORM` immediately above.
  case ResourceFormat::A4R4G4B4_UNORM:
  case ResourceFormat::A4B4G4R4_UNORM:
    return FormatInfo{1, 2, false};
  case ResourceFormat::R4G4B4A4_UNORM:
  case ResourceFormat::B4G4R4A4_UNORM:
  case ResourceFormat::R5G6B5_UNORM:
  case ResourceFormat::B5G6R5_UNORM:
  case ResourceFormat::R5G5B5A1_UNORM:
  case ResourceFormat::B5G5R5A1_UNORM:
  case ResourceFormat::A1R5G5B5_UNORM:
    // (Roadmap H7r) The remaining core-1.0 packed 16-bit formats: also a
    // single opaque 2-byte word each, the same convention as
    // `A1B5G5R5_UNORM` immediately above.
    return FormatInfo{1, 2, false};
  case ResourceFormat::R16_UINT:
  case ResourceFormat::R16_SINT:
    // (Roadmap H8p) A real integer color-attachment format, same
    // rationale as `R16_UNORM`/`_SNORM` below -- needs a real
    // `FormatInfo` entry here since `getFixtureFormatElementSize` (used
    // by `executeDraws`'s own attachment-extent validation) reaches this
    // table, unlike `packClearColor`/`unpackColor`'s own dedicated
    // `if`-block for this format, which returns before ever reaching it.
    return FormatInfo{1, 2, false};
  case ResourceFormat::R16G16_UINT:
  case ResourceFormat::R16G16_SINT:
    // (Roadmap H8p) The two-channel sibling of `R16_UINT`/`_SINT` above,
    // same rationale.
    return FormatInfo{2, 2, false};
  case ResourceFormat::R16_UNORM:
  case ResourceFormat::R16_SNORM:
    // (Roadmap L125(q)) H8j's own note that this pair is "an `EAC_R11`
    // sampling-bridge target only, never a color attachment" is now
    // stale: `dEQP-VK.pipeline.monolithic.sampler.border_swizzle.
    // r16_snorm.*` samples a real `VkImage` in this format directly (not
    // through an EAC decode bridge), and `parseFixtureFormat` above
    // already accepts `"r16-unorm"`/`"r16-snorm"` as ordinary fixture
    // spellings -- only `getFormatInfo` itself, reached by
    // `getFixtureFormatElementSize`, was missing an entry, unlike
    // `packClearColor`/`unpackColor`'s own dedicated `if`-blocks for this
    // format (both already handle it, see their own H8j comments), which
    // return before ever reaching this switch. Same 2-byte-per-component,
    // non-float shape as `R16_UINT`/`_SINT` above.
    return FormatInfo{1, 2, false};
  case ResourceFormat::R16G16_UNORM:
  case ResourceFormat::R16G16_SNORM:
    // (Roadmap L125(q)) The two-channel sibling of `R16_UNORM`/`_SNORM`
    // above, same rationale.
    return FormatInfo{2, 2, false};
  case ResourceFormat::R8_UNORM:
  case ResourceFormat::R8_SNORM:
    // (Roadmap H98a) A real color-attachment format, unlike its
    // `BC4Decode`-sampling-bridge-only use elsewhere in this file --
    // needs a real `FormatInfo` entry here since `getFixtureFormatElementSize`
    // (used by `CommandBuffer.cpp`'s render-pass/dynamic-rendering
    // attachment-clear path) reaches this table, unlike
    // `packClearColor`/`unpackColor`'s own dedicated `if`-block for this
    // format (above `getFormatInfo` in `packClearColor`'s own body),
    // which returns before ever reaching it -- the same rationale
    // `R16_UINT`/`_SINT` above already established for their own
    // otherwise-sampling-bridge-only siblings.
    return FormatInfo{1, 1, false};
  case ResourceFormat::R8_UINT:
  case ResourceFormat::R8_SINT:
    // (Roadmap H170) A real integer color-attachment format, same
    // rationale as `R16_UINT`/`_SINT` above -- needed since
    // `getFixtureFormatElementSize` reaches this table even though
    // `packClearColor`/`unpackColor` have their own dedicated `if`-block.
    return FormatInfo{1, 1, false};
  case ResourceFormat::R8G8_UNORM:
  case ResourceFormat::R8G8_SNORM:
    // (Roadmap H98a) The two-channel sibling of `R8_UNORM`/`_SNORM`
    // above, same rationale.
    return FormatInfo{2, 1, false};
  case ResourceFormat::R8G8_UINT:
  case ResourceFormat::R8G8_SINT:
    // (Roadmap H170) The two-channel sibling of `R8_UINT`/`_SINT` above,
    // same rationale.
    return FormatInfo{2, 1, false};
  case ResourceFormat::R16_FLOAT:
    // (Roadmap H99a) A real color-attachment format, needed since
    // `getFixtureFormatElementSize` reaches this table.
    return FormatInfo{1, 2, true};
  case ResourceFormat::R16G16_FLOAT:
    // (Roadmap H99a) The two-channel sibling of `R16_FLOAT` above, same
    // rationale.
    return FormatInfo{2, 2, true};
  default:
    return createStringError(inconvertibleErrorCode(),
                             "image fixture format is not yet supported "
                             "(mechanical, added on demand -- see 'Texture "
                             "layout and formats' in "
                             "feme/docs/FeMeGraphicsDesign.md)");
  }
}

} // namespace

/// Parses a fixture's `format` field, the hyphen-separated spelling
/// feme/docs/Design.md's own example uses (`r8g8b8a8-unorm`) -- distinct
/// from feme-run's underscore-separated heap YAML spelling, since each is
/// literally what its own spec already shows.
Expected<ResourceFormat> parseFixtureFormat(StringRef Format) {
  ResourceFormat Result =
      StringSwitch<ResourceFormat>(Format)
          .Case("r32-float", ResourceFormat::R32_FLOAT)
          .Case("r32g32-float", ResourceFormat::R32G32_FLOAT)
          .Case("r32g32b32-float", ResourceFormat::R32G32B32_FLOAT)
          .Case("r32g32b32a32-float", ResourceFormat::R32G32B32A32_FLOAT)
          .Case("r32-uint", ResourceFormat::R32_UINT)
          .Case("r32g32-uint", ResourceFormat::R32G32_UINT)
          .Case("r32g32b32-uint", ResourceFormat::R32G32B32_UINT)
          .Case("r32g32b32a32-uint", ResourceFormat::R32G32B32A32_UINT)
          .Case("r32-sint", ResourceFormat::R32_SINT)
          .Case("r32g32-sint", ResourceFormat::R32G32_SINT)
          .Case("r32g32b32-sint", ResourceFormat::R32G32B32_SINT)
          .Case("r32g32b32a32-sint", ResourceFormat::R32G32B32A32_SINT)
          .Case("r8g8b8a8-unorm", ResourceFormat::R8G8B8A8_UNORM)
          .Case("r8g8b8a8-snorm", ResourceFormat::R8G8B8A8_SNORM)
          .Case("r8g8b8a8-uint", ResourceFormat::R8G8B8A8_UINT)
          .Case("r8g8b8a8-sint", ResourceFormat::R8G8B8A8_SINT)
          .Case("r8g8b8a8-unorm-srgb", ResourceFormat::R8G8B8A8_UNORM_SRGB)
          .Case("b8g8r8a8-unorm", ResourceFormat::B8G8R8A8_UNORM)
          .Case("b8g8r8a8-unorm-srgb", ResourceFormat::B8G8R8A8_UNORM_SRGB)
          .Case("r16g16b16a16-float", ResourceFormat::R16G16B16A16_FLOAT)
          .Case("r16g16b16a16-unorm", ResourceFormat::R16G16B16A16_UNORM)
          .Case("r16g16b16a16-snorm", ResourceFormat::R16G16B16A16_SNORM)
          .Case("r16g16b16a16-uint", ResourceFormat::R16G16B16A16_UINT)
          .Case("r16g16b16a16-sint", ResourceFormat::R16G16B16A16_SINT)
          .Case("r11g11b10-float", ResourceFormat::R11G11B10_FLOAT)
          .Case("r10g10b10a2-unorm", ResourceFormat::R10G10B10A2_UNORM)
          .Case("r10g10b10a2-uint", ResourceFormat::R10G10B10A2_UINT)
          .Case("e5b9g9r9-ufloat", ResourceFormat::E5B9G9R9_UFLOAT)
          .Case("d16-unorm", ResourceFormat::D16_UNORM)
          .Case("d32-float", ResourceFormat::D32_FLOAT)
          .Case("d24-unorm-s8-uint", ResourceFormat::D24_UNORM_S8_UINT)
          .Case("x8-d24-unorm", ResourceFormat::X8_D24_UNORM)
          .Case("d32-float-s8x24-uint", ResourceFormat::D32_FLOAT_S8X24_UINT)
          .Case("s8-uint", ResourceFormat::S8_UINT)
          .Case("a8-unorm", ResourceFormat::A8_UNORM)
          .Case("a1b5g5r5-unorm", ResourceFormat::A1B5G5R5_UNORM)
          .Case("a4r4g4b4-unorm", ResourceFormat::A4R4G4B4_UNORM)
          .Case("a4b4g4r4-unorm", ResourceFormat::A4B4G4R4_UNORM)
          .Case("r4g4b4a4-unorm", ResourceFormat::R4G4B4A4_UNORM)
          .Case("b4g4r4a4-unorm", ResourceFormat::B4G4R4A4_UNORM)
          .Case("r5g6b5-unorm", ResourceFormat::R5G6B5_UNORM)
          .Case("b5g6r5-unorm", ResourceFormat::B5G6R5_UNORM)
          .Case("r5g5b5a1-unorm", ResourceFormat::R5G5B5A1_UNORM)
          .Case("b5g5r5a1-unorm", ResourceFormat::B5G5R5A1_UNORM)
          .Case("a1r5g5b5-unorm", ResourceFormat::A1R5G5B5_UNORM)
          .Case("r8-unorm", ResourceFormat::R8_UNORM)
          .Case("r8-snorm", ResourceFormat::R8_SNORM)
          .Case("r8-uint", ResourceFormat::R8_UINT)
          .Case("r8-sint", ResourceFormat::R8_SINT)
          .Case("r8g8-unorm", ResourceFormat::R8G8_UNORM)
          .Case("r8g8-snorm", ResourceFormat::R8G8_SNORM)
          .Case("r8g8-uint", ResourceFormat::R8G8_UINT)
          .Case("r8g8-sint", ResourceFormat::R8G8_SINT)
          .Case("r16-float", ResourceFormat::R16_FLOAT)
          .Case("r16-unorm", ResourceFormat::R16_UNORM)
          .Case("r16-snorm", ResourceFormat::R16_SNORM)
          .Case("r16-uint", ResourceFormat::R16_UINT)
          .Case("r16-sint", ResourceFormat::R16_SINT)
          .Case("r16g16-float", ResourceFormat::R16G16_FLOAT)
          .Case("r16g16-unorm", ResourceFormat::R16G16_UNORM)
          .Case("r16g16-snorm", ResourceFormat::R16G16_SNORM)
          .Case("r16g16-uint", ResourceFormat::R16G16_UINT)
          .Case("r16g16-sint", ResourceFormat::R16G16_SINT)
          .Default(ResourceFormat::Unknown);
  if (Result == ResourceFormat::Unknown)
    return createStringError(inconvertibleErrorCode(),
                             "unknown image fixture format '%s'",
                             Format.str().c_str());
  return Result;
}

Expected<uint32_t> getFixtureFormatElementSize(ResourceFormat Format) {
  Expected<FormatInfo> Info = getFormatInfo(Format);
  if (!Info)
    return Info.takeError();
  return Info->Components * Info->ComponentBytes;
}

Expected<bool> isFixtureFormatFloat(ResourceFormat Format) {
  Expected<FormatInfo> Info = getFormatInfo(Format);
  if (!Info)
    return Info.takeError();
  return Info->IsFloat;
}

std::array<unsigned, 4> unormChannelBits(ResourceFormat Format) {
  std::array<unsigned, 4> Bits{};
  switch (Format) {
  case ResourceFormat::R8G8B8A8_UNORM:
  case ResourceFormat::B8G8R8A8_UNORM:
  case ResourceFormat::A8_UNORM:
  case ResourceFormat::R8_UNORM:
  case ResourceFormat::R8G8_UNORM:
    Bits = {8, 8, 8, 8};
    break;
  case ResourceFormat::R16G16B16A16_UNORM:
  case ResourceFormat::R16_UNORM:
  case ResourceFormat::R16G16_UNORM:
    Bits = {16, 16, 16, 16};
    break;
  case ResourceFormat::R10G10B10A2_UNORM:
    Bits = {10, 10, 10, 2};
    break;
  case ResourceFormat::A1B5G5R5_UNORM:
  case ResourceFormat::R5G5B5A1_UNORM:
  case ResourceFormat::B5G5R5A1_UNORM:
  case ResourceFormat::A1R5G5B5_UNORM:
    Bits = {5, 5, 5, 1};
    break;
  case ResourceFormat::R5G6B5_UNORM:
  case ResourceFormat::B5G6R5_UNORM:
    Bits = {5, 6, 5, 0};
    break;
  case ResourceFormat::A4R4G4B4_UNORM:
  case ResourceFormat::A4B4G4R4_UNORM:
  case ResourceFormat::R4G4B4A4_UNORM:
  case ResourceFormat::B4G4R4A4_UNORM:
    Bits = {4, 4, 4, 4};
    break;
  default:
    break;
  }
  return Bits;
}

void quantizeUnormSinglePrecision(ResourceFormat Format,
                                  MutableArrayRef<double> Color) {
  std::array<unsigned, 4> Bits = unormChannelBits(Format);
  for (size_t C = 0; C < Color.size() && C < Bits.size(); ++C) {
    if (!Bits[C])
      continue;
    float Max = float((1u << Bits[C]) - 1u);
    double V = std::isnan(Color[C]) ? 0.0 : std::clamp(Color[C], 0.0, 1.0);
    // Scale in single precision, then round to nearest even.
    float Scaled = float(V) * Max;
    Color[C] = double(std::nearbyint(Scaled)) / double(Max);
  }
}

/// Rounds the magnitude of \p Value toward zero to a float with a five-bit
/// exponent and \p MantissaBits mantissa bits. Magnitudes at or above 2^16
/// keep the default packing.
static double truncateMinifloat(double Value, unsigned MantissaBits) {
  double Magnitude = std::fabs(Value);
  if (!(Magnitude > 0) || Magnitude >= 65536.0)
    return Value;
  int Exp = 0;
  std::frexp(Magnitude, &Exp);
  // Magnitude lies in [2^(Exp - 1), 2^Exp); denormals share the smallest
  // normal step.
  int Step = std::max(Exp - 1, -14) - int(MantissaBits);
  return std::copysign(
      std::ldexp(std::trunc(std::ldexp(Magnitude, -Step)), Step), Value);
}

void truncateSmallFloats(ResourceFormat Format, MutableArrayRef<double> Color) {
  switch (Format) {
  case ResourceFormat::R11G11B10_FLOAT:
    for (size_t C = 0; C < Color.size() && C < 3; ++C)
      Color[C] = truncateMinifloat(Color[C], C == 2 ? 5 : 6);
    break;
  case ResourceFormat::R16_FLOAT:
  case ResourceFormat::R16G16_FLOAT:
  case ResourceFormat::R16G16B16A16_FLOAT:
    for (double &C : Color)
      C = truncateMinifloat(C, 10);
    break;
  default:
    break;
  }
}

Error packClearColor(ResourceFormat Format, ArrayRef<double> Clear,
                     MutableArrayRef<uint8_t> Texel) {
  // `R10G10B10A2_UNORM` is a single packed 32-bit word in the fixture/
  // clear-color table (`getFormatInfo`'s `Components == 1`, matching its
  // opaque hex-text representation), but a clear color is still four
  // logical components; special-cased here rather than forced through
  // `getFormatInfo`'s generic per-component loop.
  if (Format == ResourceFormat::R10G10B10A2_UNORM) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "clear color has %zu component(s), expected 4",
                               Clear.size());
    auto Norm = [](double V) -> uint32_t {
      return static_cast<uint32_t>(std::lround(std::clamp(V, 0.0, 1.0) * 1023.0));
    };
    // VK_FORMAT_A2B10G10R10_UNORM_PACK32: from the MSB down, 2 bits of A,
    // 10 bits of B, 10 bits of G, 10 bits of R.
    uint32_t Word = (static_cast<uint32_t>(std::lround(
                         std::clamp(Clear[3], 0.0, 1.0) * 3.0))
                     << 30) |
                    (Norm(Clear[2]) << 20) | (Norm(Clear[1]) << 10) |
                    Norm(Clear[0]);
    memcpy(Texel.data(), &Word, sizeof(Word));
    return Error::success();
  }

  // (Roadmap L234) `R10G10B10A2_SNORM` (`VK_FORMAT_A2B10G10R10_SNORM_PACK32`
  // maps onto this same `ResourceFormat`, `Format.cpp`): the signed sibling
  // of `R10G10B10A2_UNORM` above, same packed-word layout, but each
  // channel's `[-1, 1]` value rounds to a signed magnitude (511 for the
  // 10-bit RGB channels, 1 for the 2-bit alpha channel -- the usual
  // `2^(bits-1)-1` SNORM convention every other format here already
  // follows, e.g. `R16G16B16A16_SNORM`'s `32767 == 2^15-1` below) before
  // being masked down to its field's own bit width for two's-complement
  // packing. (Roadmap L260) Uses `roundTiesToEven`, not `std::lround`:
  // the 2-bit alpha channel's own tie (`V == 0.5`) is common enough in
  // practice (e.g. a blit's bilinear blend landing exactly halfway
  // between two source texels' alpha) to be the dominant real-world
  // case, unlike the 10-bit RGB channels' own effectively-unreachable
  // tie -- both channels use the spec-mandated rounding mode here for
  // consistency, even though only the 2-bit one is ever observable.
  if (Format == ResourceFormat::R10G10B10A2_SNORM) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "clear color has %zu component(s), expected 4",
                               Clear.size());
    auto Norm10 = [](double V) -> uint32_t {
      int32_t Signed = static_cast<int32_t>(
          roundTiesToEven(std::clamp(V, -1.0, 1.0) * 511.0));
      return static_cast<uint32_t>(Signed) & 0x3FFu;
    };
    auto Norm2 = [](double V) -> uint32_t {
      int32_t Signed = static_cast<int32_t>(
          roundTiesToEven(std::clamp(V, -1.0, 1.0) * 1.0));
      return static_cast<uint32_t>(Signed) & 0x3u;
    };
    // VK_FORMAT_A2B10G10R10_SNORM_PACK32: from the MSB down, 2 bits of A,
    // 10 bits of B, 10 bits of G, 10 bits of R.
    uint32_t Word = (Norm2(Clear[3]) << 30) | (Norm10(Clear[2]) << 20) |
                    (Norm10(Clear[1]) << 10) | Norm10(Clear[0]);
    memcpy(Texel.data(), &Word, sizeof(Word));
    return Error::success();
  }

  // (Roadmap E5) `VK_FORMAT_A1B5G5R5_UNORM_PACK16`: the same
  // single-packed-word special case as `R10G10B10A2_UNORM` above, just
  // 16 bits wide with alpha at the MSB rather than the LSB.
  if (Format == ResourceFormat::A1B5G5R5_UNORM) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "clear color has %zu component(s), expected 4",
                               Clear.size());
    auto Norm5 = [](double V) -> uint16_t {
      return static_cast<uint16_t>(std::lround(std::clamp(V, 0.0, 1.0) * 31.0));
    };
    // From the MSB down: 1 bit of A, 5 bits of B, 5 bits of G, 5 bits of R.
    uint16_t Word = static_cast<uint16_t>(
        (static_cast<uint16_t>(std::lround(std::clamp(Clear[3], 0.0, 1.0)))
         << 15) |
        (Norm5(Clear[2]) << 10) | (Norm5(Clear[1]) << 5) | Norm5(Clear[0]));
    memcpy(Texel.data(), &Word, sizeof(Word));
    return Error::success();
  }

  // (Roadmap L252) `VK_EXT_4444_formats`'s two formats
  // (`A4R4G4B4_UNORM`/`A4B4G4R4_UNORM`): the same
  // single-packed-word special case as `A1B5G5R5_UNORM` above, just with
  // 4 bits per component and alpha at the MSB (see the Vulkan spec's own
  // "Packed Formats" section). Fixed alongside `L251`'s own
  // `R10G10B10A2_SINT` fix -- same name-only-diagnostic gap, found via a
  // real CTS `DeviceLost` on the `A4B4G4R4_UNORM_PACK16` sibling.
  if (Format == ResourceFormat::A4R4G4B4_UNORM ||
      Format == ResourceFormat::A4B4G4R4_UNORM) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "clear color has %zu component(s), expected 4",
                               Clear.size());
    auto Norm4 = [](double V) -> uint16_t {
      return static_cast<uint16_t>(std::lround(std::clamp(V, 0.0, 1.0) * 15.0));
    };
    // A4R4G4B4: A[15:12] R[11:8] G[7:4] B[3:0]. A4B4G4R4: the same, with
    // R and B swapped.
    unsigned SecondIdx = Format == ResourceFormat::A4R4G4B4_UNORM ? 0 : 2;
    unsigned FourthIdx = Format == ResourceFormat::A4R4G4B4_UNORM ? 2 : 0;
    uint16_t Word = static_cast<uint16_t>(
        (Norm4(Clear[3]) << 12) | (Norm4(Clear[SecondIdx]) << 8) |
        (Norm4(Clear[1]) << 4) | Norm4(Clear[FourthIdx]));
    memcpy(Texel.data(), &Word, sizeof(Word));
    return Error::success();
  }

  // (Roadmap H7r) The remaining core-1.0 packed 16-bit formats: the same
  // single-packed-word special case as `A1B5G5R5_UNORM` above, just with
  // each format's own bit widths/ordering (see the Vulkan spec's own
  // "Packed Formats" section) and, for the two 3-component formats below
  // (`R5G6B5_UNORM`/`B5G6R5_UNORM`), a `Clear` alpha component that is
  // simply ignored -- neither format has any bits to store it in.
  if (Format == ResourceFormat::R4G4B4A4_UNORM ||
      Format == ResourceFormat::B4G4R4A4_UNORM) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "clear color has %zu component(s), expected 4",
                               Clear.size());
    auto Norm4 = [](double V) -> uint16_t {
      return static_cast<uint16_t>(std::lround(std::clamp(V, 0.0, 1.0) * 15.0));
    };
    // R4G4B4A4: R[15:12] G[11:8] B[7:4] A[3:0]. B4G4R4A4: the same, with
    // R and B swapped.
    unsigned FirstIdx = Format == ResourceFormat::R4G4B4A4_UNORM ? 0 : 2;
    unsigned ThirdIdx = Format == ResourceFormat::R4G4B4A4_UNORM ? 2 : 0;
    uint16_t Word = static_cast<uint16_t>(
        (Norm4(Clear[FirstIdx]) << 12) | (Norm4(Clear[1]) << 8) |
        (Norm4(Clear[ThirdIdx]) << 4) | Norm4(Clear[3]));
    memcpy(Texel.data(), &Word, sizeof(Word));
    return Error::success();
  }
  if (Format == ResourceFormat::R5G6B5_UNORM ||
      Format == ResourceFormat::B5G6R5_UNORM) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "clear color has %zu component(s), expected 4",
                               Clear.size());
    auto Norm5 = [](double V) -> uint16_t {
      return static_cast<uint16_t>(std::lround(std::clamp(V, 0.0, 1.0) * 31.0));
    };
    auto Norm6 = [](double V) -> uint16_t {
      return static_cast<uint16_t>(std::lround(std::clamp(V, 0.0, 1.0) * 63.0));
    };
    // R5G6B5: R[15:11] G[10:5] B[4:0]. B5G6R5: the same, with R and B
    // swapped. Neither has an alpha bit -- `Clear[3]` is ignored.
    unsigned FirstIdx = Format == ResourceFormat::R5G6B5_UNORM ? 0 : 2;
    unsigned ThirdIdx = Format == ResourceFormat::R5G6B5_UNORM ? 2 : 0;
    uint16_t Word = static_cast<uint16_t>((Norm5(Clear[FirstIdx]) << 11) |
                                          (Norm6(Clear[1]) << 5) |
                                          Norm5(Clear[ThirdIdx]));
    memcpy(Texel.data(), &Word, sizeof(Word));
    return Error::success();
  }
  if (Format == ResourceFormat::R5G5B5A1_UNORM ||
      Format == ResourceFormat::B5G5R5A1_UNORM) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "clear color has %zu component(s), expected 4",
                               Clear.size());
    auto Norm5 = [](double V) -> uint16_t {
      return static_cast<uint16_t>(std::lround(std::clamp(V, 0.0, 1.0) * 31.0));
    };
    // R5G5B5A1: R[15:11] G[10:6] B[5:1] A[0]. B5G5R5A1: the same, with R
    // and B swapped.
    unsigned FirstIdx = Format == ResourceFormat::R5G5B5A1_UNORM ? 0 : 2;
    unsigned ThirdIdx = Format == ResourceFormat::R5G5B5A1_UNORM ? 2 : 0;
    uint16_t Word = static_cast<uint16_t>(
        (Norm5(Clear[FirstIdx]) << 11) | (Norm5(Clear[1]) << 6) |
        (Norm5(Clear[ThirdIdx]) << 1) |
        static_cast<uint16_t>(std::lround(std::clamp(Clear[3], 0.0, 1.0))));
    memcpy(Texel.data(), &Word, sizeof(Word));
    return Error::success();
  }
  if (Format == ResourceFormat::A1R5G5B5_UNORM) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "clear color has %zu component(s), expected 4",
                               Clear.size());
    auto Norm5 = [](double V) -> uint16_t {
      return static_cast<uint16_t>(std::lround(std::clamp(V, 0.0, 1.0) * 31.0));
    };
    // A1R5G5B5: A[15] R[14:10] G[9:5] B[4:0].
    uint16_t Word = static_cast<uint16_t>(
        (static_cast<uint16_t>(std::lround(std::clamp(Clear[3], 0.0, 1.0)))
         << 15) |
        (Norm5(Clear[0]) << 10) | (Norm5(Clear[1]) << 5) | Norm5(Clear[2]));
    memcpy(Texel.data(), &Word, sizeof(Word));
    return Error::success();
  }

  // (Roadmap E5) `VK_FORMAT_A8_UNORM`: a single alpha byte -- the clear
  // color's other three (unused) components are simply ignored.
  if (Format == ResourceFormat::A8_UNORM) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "clear color has %zu component(s), expected 4",
                               Clear.size());
    Texel[0] = static_cast<uint8_t>(
        std::lround(std::clamp(Clear[3], 0.0, 1.0) * 255.0));
    return Error::success();
  }

  // (Roadmap H8o) `R8_UNORM`/`R8_SNORM`: `BC4Decode`'s own single-channel
  // sampling-bridge target (`bcSamplingTarget`, BCSamplingBridge.h) --
  // like `A8_UNORM` above, a 1-component format still represented as a
  // 4-logical-component clear color here, with the other three (unused)
  // components simply ignored.
  if (Format == ResourceFormat::R8_UNORM ||
      Format == ResourceFormat::R8_SNORM) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "clear color has %zu component(s), expected 4",
                               Clear.size());
    bool Signed = Format == ResourceFormat::R8_SNORM;
    double Clamped =
        Signed ? std::clamp(Clear[0], -1.0, 1.0) : std::clamp(Clear[0], 0.0, 1.0);
    Texel[0] = Signed ? static_cast<uint8_t>(static_cast<int8_t>(
                            std::lround(Clamped * 127.0)))
                      : static_cast<uint8_t>(std::lround(Clamped * 255.0));
    return Error::success();
  }

  // (Roadmap H8o) `R8G8_UNORM`/`R8G8_SNORM`: `BC5Decode`'s own two-channel
  // sampling-bridge target, the same convention as `R8_UNORM`/`_SNORM`
  // above with a second stored channel.
  if (Format == ResourceFormat::R8G8_UNORM ||
      Format == ResourceFormat::R8G8_SNORM) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "clear color has %zu component(s), expected 4",
                               Clear.size());
    bool Signed = Format == ResourceFormat::R8G8_SNORM;
    for (unsigned I = 0; I != 2; ++I) {
      double Clamped =
          Signed ? std::clamp(Clear[I], -1.0, 1.0) : std::clamp(Clear[I], 0.0, 1.0);
      Texel[I] = Signed ? static_cast<uint8_t>(static_cast<int8_t>(
                              std::lround(Clamped * 127.0)))
                        : static_cast<uint8_t>(std::lround(Clamped * 255.0));
    }
    return Error::success();
  }

  // (Roadmap H8j) `R16_UNORM`/`R16_SNORM`: `EAC_R11_{UNORM,SNORM}`'s own
  // single-channel sampling-bridge target (`etc2SamplingTarget`,
  // ETC2SamplingBridge.h) -- the 16-bit analogue of `R8_UNORM`/`_SNORM`
  // above, same "4-logical-component clear color, others ignored"
  // convention.
  if (Format == ResourceFormat::R16_UNORM ||
      Format == ResourceFormat::R16_SNORM) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "clear color has %zu component(s), expected 4",
                               Clear.size());
    bool Signed = Format == ResourceFormat::R16_SNORM;
    double Clamped =
        Signed ? std::clamp(Clear[0], -1.0, 1.0) : std::clamp(Clear[0], 0.0, 1.0);
    if (Signed) {
      int16_t V = static_cast<int16_t>(std::lround(Clamped * 32767.0));
      memcpy(Texel.data(), &V, 2);
    } else {
      uint16_t V = static_cast<uint16_t>(std::lround(Clamped * 65535.0));
      memcpy(Texel.data(), &V, 2);
    }
    return Error::success();
  }

  // (Roadmap H8j) `R16G16_UNORM`/`R16G16_SNORM`: `EAC_R11G11_
  // {UNORM,SNORM}`'s own two-channel sampling-bridge target, the same
  // convention as `R16_UNORM`/`_SNORM` above with a second stored
  // channel.
  if (Format == ResourceFormat::R16G16_UNORM ||
      Format == ResourceFormat::R16G16_SNORM) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "clear color has %zu component(s), expected 4",
                               Clear.size());
    bool Signed = Format == ResourceFormat::R16G16_SNORM;
    for (unsigned I = 0; I != 2; ++I) {
      double Clamped =
          Signed ? std::clamp(Clear[I], -1.0, 1.0) : std::clamp(Clear[I], 0.0, 1.0);
      if (Signed) {
        int16_t V = static_cast<int16_t>(std::lround(Clamped * 32767.0));
        memcpy(Texel.data() + I * 2, &V, 2);
      } else {
        uint16_t V = static_cast<uint16_t>(std::lround(Clamped * 65535.0));
        memcpy(Texel.data() + I * 2, &V, 2);
      }
    }
    return Error::success();
  }

  // (Roadmap H8p) `R16_UINT`/`R16_SINT`: a genuine, real integer color-
  // attachment write (unlike `R16_UNORM`/`_SNORM` above, whose stored
  // value is a normalized fraction) -- `Clear` holds the raw integer
  // reference value directly, the same "not a normalized fraction"
  // convention `S8_UINT` below already established for a clear-color
  // integer component.
  if (Format == ResourceFormat::R16_UINT ||
      Format == ResourceFormat::R16_SINT) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "clear color has %zu component(s), expected 4",
                               Clear.size());
    if (Format == ResourceFormat::R16_SINT) {
      int16_t V = static_cast<int16_t>(std::clamp(Clear[0], -32768.0, 32767.0));
      memcpy(Texel.data(), &V, 2);
    } else {
      uint16_t V = static_cast<uint16_t>(std::clamp(Clear[0], 0.0, 65535.0));
      memcpy(Texel.data(), &V, 2);
    }
    return Error::success();
  }

  // (Roadmap H170) `R8_UINT`/`R8_SINT`: same raw-integer-reference-value
  // convention as `R16_UINT`/`_SINT` above, one byte per component --
  // needs its own branch here (rather than the generic
  // `isIntegerColorAttachmentFormat` catch-all further below) because a
  // single-component format's `FormatInfo` (`getFormatInfo` above) has
  // only 1 `Components`, not the 4-element `Clear` array every clear
  // color (`VkClearColorValue`) actually arrives as.
  if (Format == ResourceFormat::R8_UINT ||
      Format == ResourceFormat::R8_SINT) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "clear color has %zu component(s), expected 4",
                               Clear.size());
    if (Format == ResourceFormat::R8_SINT) {
      int8_t V = static_cast<int8_t>(std::clamp(Clear[0], -128.0, 127.0));
      memcpy(Texel.data(), &V, 1);
    } else {
      uint8_t V = static_cast<uint8_t>(std::clamp(Clear[0], 0.0, 255.0));
      memcpy(Texel.data(), &V, 1);
    }
    return Error::success();
  }

  // (Roadmap H170) `R8G8_UINT`/`R8G8_SINT`: the two-channel sibling of
  // `R8_UINT`/`_SINT` above, same rationale and convention.
  if (Format == ResourceFormat::R8G8_UINT ||
      Format == ResourceFormat::R8G8_SINT) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "clear color has %zu component(s), expected 4",
                               Clear.size());
    bool Signed = Format == ResourceFormat::R8G8_SINT;
    for (unsigned I = 0; I != 2; ++I) {
      if (Signed) {
        int8_t V = static_cast<int8_t>(std::clamp(Clear[I], -128.0, 127.0));
        memcpy(Texel.data() + I, &V, 1);
      } else {
        uint8_t V = static_cast<uint8_t>(std::clamp(Clear[I], 0.0, 255.0));
        memcpy(Texel.data() + I, &V, 1);
      }
    }
    return Error::success();
  }

  // (Roadmap H8p) `R16G16_UINT`/`R16G16_SINT`: the two-channel sibling of
  // `R16_UINT`/`_SINT` above, same raw-integer convention.
  if (Format == ResourceFormat::R16G16_UINT ||
      Format == ResourceFormat::R16G16_SINT) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "clear color has %zu component(s), expected 4",
                               Clear.size());
    bool Signed = Format == ResourceFormat::R16G16_SINT;
    for (unsigned I = 0; I != 2; ++I) {
      if (Signed) {
        int16_t V =
            static_cast<int16_t>(std::clamp(Clear[I], -32768.0, 32767.0));
        memcpy(Texel.data() + I * 2, &V, 2);
      } else {
        uint16_t V = static_cast<uint16_t>(std::clamp(Clear[I], 0.0, 65535.0));
        memcpy(Texel.data() + I * 2, &V, 2);
      }
    }
    return Error::success();
  }

  // (Roadmap H8p) `R8G8B8A8_UINT`/`R8G8B8A8_SINT`: same raw-integer
  // convention as `R16_UINT`/`_SINT` above, one byte per component.
  if (Format == ResourceFormat::R8G8B8A8_UINT ||
      Format == ResourceFormat::R8G8B8A8_SINT) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "clear color has %zu component(s), expected 4",
                               Clear.size());
    bool Signed = Format == ResourceFormat::R8G8B8A8_SINT;
    for (unsigned I = 0; I != 4; ++I) {
      if (Signed)
        Texel[I] = static_cast<uint8_t>(
            static_cast<int8_t>(std::clamp(Clear[I], -128.0, 127.0)));
      else
        Texel[I] = static_cast<uint8_t>(std::clamp(Clear[I], 0.0, 255.0));
    }
    return Error::success();
  }

  // (Roadmap H98a) `R32_FLOAT`/`R32G32_FLOAT`: real color-attachment
  // formats (unlike `R32G32B32A32_FLOAT`, whose `Info->Components == 4`
  // already matches `Clear`'s own always-4-component shape and so never
  // needed special-casing) previously missing here entirely, the exact
  // same "spurious 'expected 1'/'expected 2' error" gap `R32_UINT`/
  // `R32G32_UINT` below were already fixed for (roadmap H70) -- a clear
  // (or, via `CommandBuffer.cpp`'s render-pass/dynamic-rendering
  // attachment-clear path, a `VK_ATTACHMENT_LOAD_OP_CLEAR` load) of one
  // of these single-/two-channel 32-bit float color attachments (the
  // `dEQP-VK.image.host_image_copy.large_images`/`draw_r32g32_sfloat_*`
  // shapes this row's own triage found) fell through to the generic
  // `Info->Components`-sized path below and failed with exactly that
  // spurious error.
  if (Format == ResourceFormat::R32_FLOAT) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "clear color has %zu component(s), expected 4",
                               Clear.size());
    float F = static_cast<float>(Clear[0]);
    memcpy(Texel.data(), &F, 4);
    return Error::success();
  }
  if (Format == ResourceFormat::R32G32_FLOAT) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "clear color has %zu component(s), expected 4",
                               Clear.size());
    for (unsigned I = 0; I != 2; ++I) {
      float F = static_cast<float>(Clear[I]);
      memcpy(Texel.data() + I * 4, &F, 4);
    }
    return Error::success();
  }

  // (Roadmap H99a) `R32G32B32_FLOAT`: the three-channel sibling of
  // `R32_FLOAT`/`R32G32_FLOAT` above -- the same "spurious 'expected 3'
  // error" gap those were fixed for (roadmap H98a), just never extended
  // to this three-channel format (found via
  // `dEQP-VK.pipeline.fast_linked_library.blend.dual_source`'s own
  // `format.r32g32b32_sfloat.*` cases).
  if (Format == ResourceFormat::R32G32B32_FLOAT) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "clear color has %zu component(s), expected 4",
                               Clear.size());
    for (unsigned I = 0; I != 3; ++I) {
      float F = static_cast<float>(Clear[I]);
      memcpy(Texel.data() + I * 4, &F, 4);
    }
    return Error::success();
  }

  // (Roadmap H99a) `R16_FLOAT`/`R16G16_FLOAT`: the 2-byte-per-component
  // sibling of `R32_FLOAT`/`R32G32_FLOAT` above -- same "spurious
  // 'expected 1'/'expected 2' error" gap, plus a binary16 (not binary32)
  // encode, the same convention the generic `Info->IsFloat` path below
  // already uses for `R16G16B16A16_FLOAT` (found via this row's own
  // `dual_source.format.r16_sfloat`/`r16g16_sfloat.*` cases).
  if (Format == ResourceFormat::R16_FLOAT) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "clear color has %zu component(s), expected 4",
                               Clear.size());
    uint16_t Bits = floatToHalfBits(static_cast<float>(Clear[0]));
    memcpy(Texel.data(), &Bits, 2);
    return Error::success();
  }
  if (Format == ResourceFormat::R16G16_FLOAT) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "clear color has %zu component(s), expected 4",
                               Clear.size());
    for (unsigned I = 0; I != 2; ++I) {
      uint16_t Bits = floatToHalfBits(static_cast<float>(Clear[I]));
      memcpy(Texel.data() + I * 2, &Bits, 2);
    }
    return Error::success();
  }

  // (Roadmap H70) `R32_UINT`/`R32_SINT`: the 32-bit-wide sibling of
  // `R16_UINT`/`_SINT` above, same raw-integer (not normalized-fraction)
  // convention -- previously missing here entirely, so a clear of one of
  // these single-channel 32-bit integer formats (e.g. the `VK_FORMAT_
  // R32_UINT` storage image `dEQP-VK.mesh_shader.ext.synchronization.*`
  // uses as its cross-stage-visible resource) fell through to the
  // generic `Info->Components`-sized path below, which rejects `Clear`'s
  // always-4-component shape (`VkClearColorValue`'s own union always has
  // all 4 members populated by every caller, regardless of the
  // destination format's real channel count) with a spurious "expected
  // 1" error.
  if (Format == ResourceFormat::R32_UINT ||
      Format == ResourceFormat::R32_SINT) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                                "clear color has %zu component(s), expected 4",
                                Clear.size());
    if (Format == ResourceFormat::R32_SINT) {
      int32_t V = static_cast<int32_t>(
          std::clamp(Clear[0], -2147483648.0, 2147483647.0));
      memcpy(Texel.data(), &V, 4);
    } else {
      uint32_t V =
          static_cast<uint32_t>(std::clamp(Clear[0], 0.0, 4294967295.0));
      memcpy(Texel.data(), &V, 4);
    }
    return Error::success();
  }

  // (Roadmap H70) `R32G32_UINT`/`R32G32_SINT`: the two-channel sibling of
  // `R32_UINT`/`_SINT` above, same raw-integer convention.
  if (Format == ResourceFormat::R32G32_UINT ||
      Format == ResourceFormat::R32G32_SINT) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                                "clear color has %zu component(s), expected 4",
                                Clear.size());
    bool Signed = Format == ResourceFormat::R32G32_SINT;
    for (unsigned I = 0; I != 2; ++I) {
      if (Signed) {
        int32_t V = static_cast<int32_t>(
            std::clamp(Clear[I], -2147483648.0, 2147483647.0));
        memcpy(Texel.data() + I * 4, &V, 4);
      } else {
        uint32_t V =
            static_cast<uint32_t>(std::clamp(Clear[I], 0.0, 4294967295.0));
        memcpy(Texel.data() + I * 4, &V, 4);
      }
    }
    return Error::success();
  }

  // (Roadmap H70) `R32G32B32_UINT`/`R32G32B32_SINT`: the three-channel
  // sibling of `R32_UINT`/`_SINT` above, same raw-integer convention.
  if (Format == ResourceFormat::R32G32B32_UINT ||
      Format == ResourceFormat::R32G32B32_SINT) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                                "clear color has %zu component(s), expected 4",
                                Clear.size());
    bool Signed = Format == ResourceFormat::R32G32B32_SINT;
    for (unsigned I = 0; I != 3; ++I) {
      if (Signed) {
        int32_t V = static_cast<int32_t>(
            std::clamp(Clear[I], -2147483648.0, 2147483647.0));
        memcpy(Texel.data() + I * 4, &V, 4);
      } else {
        uint32_t V =
            static_cast<uint32_t>(std::clamp(Clear[I], 0.0, 4294967295.0));
        memcpy(Texel.data() + I * 4, &V, 4);
      }
    }
    return Error::success();
  }

  // (Roadmap H8p) `R10G10B10A2_UINT`: the integer sibling of
  // `R10G10B10A2_UNORM`'s own special case above -- same packed-word
  // layout, but each field holds its raw integer reference value (R/G/B
  // in `[0, 1023]`, A in `[0, 3]`) rather than a normalized fraction.
  if (Format == ResourceFormat::R10G10B10A2_UINT) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "clear color has %zu component(s), expected 4",
                               Clear.size());
    auto Comp10 = [](double V) -> uint32_t {
      return static_cast<uint32_t>(std::clamp(V, 0.0, 1023.0));
    };
    uint32_t Word =
        (static_cast<uint32_t>(std::clamp(Clear[3], 0.0, 3.0)) << 30) |
        (Comp10(Clear[2]) << 20) | (Comp10(Clear[1]) << 10) | Comp10(Clear[0]);
    memcpy(Texel.data(), &Word, sizeof(Word));
    return Error::success();
  }

  // (Roadmap L251) `R10G10B10A2_SINT`: the signed-integer sibling of
  // `R10G10B10A2_UINT` above -- same packed-word layout and each field
  // still holds its raw integer reference value, just over a signed
  // range (R/G/B in `[-512, 511]`, A in `[-2, 1]`) rather than `_UINT`'s
  // unsigned one. A direct `static_cast<uint32_t>` of a negative `double`
  // is undefined behavior (unlike `_UINT`'s own unsigned-range clamp
  // above), so this clamps/rounds through a signed `int32_t` first --
  // the same two-step conversion `R10G10B10A2_SNORM`'s own `Norm10`/
  // `Norm2` lambdas above already use -- before reinterpreting as
  // unsigned and masking down to each field's own bit width (truncating
  // a two's-complement value to its field width produces the same bit
  // pattern regardless of signedness, the same
  // `femeRTPackR10G10B10A2Sint` == `femeRTPackR10G10B10A2Uint`
  // precedent `FeMeRuntimeCPU.c`'s own pack side already relies on).
  if (Format == ResourceFormat::R10G10B10A2_SINT) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "clear color has %zu component(s), expected 4",
                               Clear.size());
    auto Comp10 = [](double V) -> uint32_t {
      int32_t Signed = static_cast<int32_t>(std::clamp(V, -512.0, 511.0));
      return static_cast<uint32_t>(Signed) & 0x3FFu;
    };
    auto Comp2 = [](double V) -> uint32_t {
      int32_t Signed = static_cast<int32_t>(std::clamp(V, -2.0, 1.0));
      return static_cast<uint32_t>(Signed) & 0x3u;
    };
    uint32_t Word = (Comp2(Clear[3]) << 30) | (Comp10(Clear[2]) << 20) |
                    (Comp10(Clear[1]) << 10) | Comp10(Clear[0]);
    memcpy(Texel.data(), &Word, sizeof(Word));
    return Error::success();
  }

  // (Roadmap H8q) `E5B9G9R9_UFLOAT`: a single packed 32-bit word, the
  // same "one opaque word, still a 4-logical-component clear color"
  // convention `R10G10B10A2_UNORM`'s own special case above uses, but
  // with a real shared-exponent encode (`encodeRGB9E5` above) rather
  // than an independent per-channel bitfield -- alpha (`Clear[3]`) is
  // simply ignored, this format has no alpha channel to store it in.
  if (Format == ResourceFormat::E5B9G9R9_UFLOAT) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "clear color has %zu component(s), expected 4",
                               Clear.size());
    uint32_t Word = encodeRGB9E5(std::max(Clear[0], 0.0),
                                 std::max(Clear[1], 0.0),
                                 std::max(Clear[2], 0.0));
    memcpy(Texel.data(), &Word, sizeof(Word));
    return Error::success();
  }

  // (Roadmap L134(i)) `R11G11B10_FLOAT` (`VK_FORMAT_B10G11R11_UFLOAT_
  // PACK32`): the same single-packed-word convention as `E5B9G9R9_UFLOAT`
  // just above, but with `encodeR11G11B10Float`'s independent
  // per-channel minifloat encode rather than a shared exponent -- alpha
  // (`Clear[3]`) is likewise ignored, this format has no alpha channel.
  if (Format == ResourceFormat::R11G11B10_FLOAT) {
    if (Clear.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "clear color has %zu component(s), expected 4",
                               Clear.size());
    uint32_t Word = encodeR11G11B10Float(Clear[0], Clear[1], Clear[2]);
    memcpy(Texel.data(), &Word, sizeof(Word));
    return Error::success();
  }

  Expected<FormatInfo> Info = getFormatInfo(Format);
  if (!Info)
    return Info.takeError();
  if (Clear.size() != Info->Components)
    return createStringError(inconvertibleErrorCode(),
                             "clear color has %zu component(s), expected %u",
                             Clear.size(), Info->Components);

  if (Info->IsFloat) {
    for (unsigned I = 0; I != Info->Components; ++I) {
      if (Info->ComponentBytes == 2) {
        // (Roadmap H8o) A 2-byte float component (`R16G16B16A16_FLOAT`,
        // and so `BC6HDecode.h`'s own decoded shape once blitted) is a
        // binary16 value, not a truncated binary32 one -- round-convert
        // through `llvm::APFloat` rather than `memcpy`-ing only half of a
        // `float`'s own bytes (that silently corrupted every value this
        // path had never actually been exercised with before this row).
        uint16_t Bits = floatToHalfBits(static_cast<float>(Clear[I]));
        memcpy(Texel.data() + I * Info->ComponentBytes, &Bits,
              Info->ComponentBytes);
        continue;
      }
      float F = static_cast<float>(Clear[I]);
      memcpy(Texel.data() + I * Info->ComponentBytes, &F, Info->ComponentBytes);
    }
    return Error::success();
  }

  if (Format == ResourceFormat::R8G8B8A8_UNORM ||
      Format == ResourceFormat::R8G8B8A8_UNORM_SRGB) {
    bool IsSRGB = Format == ResourceFormat::R8G8B8A8_UNORM_SRGB;
    for (unsigned I = 0; I != Info->Components; ++I) {
      double Clamped = std::clamp(Clear[I], 0.0, 1.0);
      // (Roadmap L125x) Alpha (component 3) is never sRGB-encoded, per
      // `linearToSRGB`'s own convention (mirroring `_UNORM_SRGB`'s
      // sampling-side `femeRTSRGBToLinear` decode, `FeMeRuntimeCPU.c`).
      if (IsSRGB && I != 3)
        Clamped = linearToSRGB(Clamped);
      Texel[I] = static_cast<uint8_t>(std::lround(Clamped * 255.0));
    }
    return Error::success();
  }

  // (Roadmap L234) `R8G8B8A8_SNORM` (`VK_FORMAT_A8B8G8R8_SNORM_PACK32` maps
  // onto this same `ResourceFormat`, `Format.cpp`): same `[-1, 1]`,
  // `2^(bits-1)-1`-scaled convention as `R16G16B16A16_SNORM` below, just
  // 8 bits per component instead of 16. Found via a real CTS hang:
  // `dEQP-VK.pipeline.monolithic.sampler.border_swizzle.*` clears an
  // `R8G8B8A8_SNORM` (or its `A8B8G8R8_SNORM_PACK32`/
  // `A2B10G10R10_SNORM_PACK32` siblings, the latter -> `R10G10B10A2_SNORM`
  // above) attachment before sampling it; hitting this function's
  // fallback "not yet supported" error marked the device lost inside
  // `vkQueueSubmit`'s deferred `QueueExecutor` task, and -- since
  // `vkWaitForFences` only checked device-lost once, before starting its
  // own blocking `Fence::wait` -- that race left the case blocked for
  // the full `getSafetyNetTimeoutNs()` (`Sync.h`) before reporting a
  // misleading `VK_TIMEOUT` instead of `VK_ERROR_DEVICE_LOST`.
  if (Format == ResourceFormat::R8G8B8A8_SNORM) {
    for (unsigned I = 0; I != Info->Components; ++I) {
      double Clamped = std::clamp(Clear[I], -1.0, 1.0);
      Texel[I] = static_cast<uint8_t>(
          static_cast<int8_t>(std::lround(Clamped * 127.0)));
    }
    return Error::success();
  }

  if (Format == ResourceFormat::B8G8R8A8_UNORM ||
      Format == ResourceFormat::B8G8R8A8_UNORM_SRGB) {
    // Same encoding as `R8G8B8A8_UNORM`, but memory order is B, G, R, A:
    // `Clear` is always logical [R, G, B, A] (matching
    // `VkClearColorValue::float32`).
    static const unsigned Swizzle[4] = {2, 1, 0, 3};
    bool IsSRGB = Format == ResourceFormat::B8G8R8A8_UNORM_SRGB;
    for (unsigned I = 0; I != Info->Components; ++I) {
      double Clamped = std::clamp(Clear[Swizzle[I]], 0.0, 1.0);
      // (Roadmap L125x) `Swizzle[I] == 3` is alpha (logical index 3,
      // regardless of memory position `I`), never sRGB-encoded.
      if (IsSRGB && Swizzle[I] != 3)
        Clamped = linearToSRGB(Clamped);
      Texel[I] = static_cast<uint8_t>(std::lround(Clamped * 255.0));
    }
    return Error::success();
  }

  if (Format == ResourceFormat::R16G16B16A16_UNORM) {
    for (unsigned I = 0; I != Info->Components; ++I) {
      double Clamped = std::clamp(Clear[I], 0.0, 1.0);
      uint16_t V = static_cast<uint16_t>(std::lround(Clamped * 65535.0));
      memcpy(Texel.data() + I * 2, &V, 2);
    }
    return Error::success();
  }

  if (Format == ResourceFormat::R16G16B16A16_SNORM) {
    for (unsigned I = 0; I != Info->Components; ++I) {
      double Clamped = std::clamp(Clear[I], -1.0, 1.0);
      int16_t V = static_cast<int16_t>(std::lround(Clamped * 32767.0));
      memcpy(Texel.data() + I * 2, &V, 2);
    }
    return Error::success();
  }

  if (Format == ResourceFormat::D16_UNORM) {
    double Clamped = std::clamp(Clear[0], 0.0, 1.0);
    uint16_t V = static_cast<uint16_t>(std::lround(Clamped * 65535.0));
    memcpy(Texel.data(), &V, sizeof(V));
    return Error::success();
  }

  if (Format == ResourceFormat::S8_UINT) {
    // Stencil clear values are an integer reference value, not a
    // normalized fraction (matching `VkClearDepthStencilValue::stencil`).
    Texel[0] = static_cast<uint8_t>(std::clamp(Clear[0], 0.0, 255.0));
    return Error::success();
  }

  // (Roadmap H170) `R16G16B16A16_{UINT,SINT}`/`R32G32B32A32_{UINT,SINT}`:
  // two of the remaining `isIntegerColorAttachmentFormat`'s (RuntimeABI.h)
  // real integer color-attachment formats without their own dedicated
  // branch above (`R16_{UINT,SINT}`/`R16G16_{UINT,SINT}`/
  // `R8G8B8A8_{UINT,SINT}`/`R32_{UINT,SINT}`/`R32G32_{UINT,SINT}`/
  // `R10G10B10A2_UINT` all already have one) -- same
  // raw-integer-reference-value convention as those, clamped to each
  // component's own width/signedness range rather than wrapping or
  // invoking UB on an out-of-range `double`. `R8_{UINT,SINT}`/
  // `R8G8_{UINT,SINT}` need their own earlier branch instead (below,
  // alongside `R16_UINT`/`_SINT`), since their single/two-component
  // `FormatInfo` shape does not match the 4-component `Clear` array every
  // other integer format's clear color arrives as. Found via a real CTS
  // run: `dEQP-VK.glsl.derivate.*.{fbo_float,texture.float}.*` clears a
  // `R32G32B32A32_UINT` attachment (deqp's own "RGBA32UI, since FP
  // rendertargets are not in core spec" `fbo_float` comment) and hit this
  // function's fallback "not yet supported" error, failing
  // `vkQueueSubmit` with `VK_ERROR_INITIALIZATION_FAILED` before a single
  // pixel was ever rendered.
  if (Format == ResourceFormat::R16G16B16A16_UINT ||
      Format == ResourceFormat::R16G16B16A16_SINT ||
      Format == ResourceFormat::R32G32B32A32_UINT ||
      Format == ResourceFormat::R32G32B32A32_SINT) {
    bool Signed = !isUnsignedIntegerColorAttachmentFormat(Format);
    for (unsigned I = 0; I != Info->Components; ++I) {
      if (Signed) {
        double Lo = Info->ComponentBytes == 2 ? -32768.0 : -2147483648.0;
        double Hi = Info->ComponentBytes == 2 ? 32767.0 : 2147483647.0;
        if (Info->ComponentBytes == 2) {
          auto V = static_cast<int16_t>(std::clamp(Clear[I], Lo, Hi));
          memcpy(Texel.data() + I * 2, &V, 2);
        } else {
          auto V = static_cast<int32_t>(std::clamp(Clear[I], Lo, Hi));
          memcpy(Texel.data() + I * 4, &V, 4);
        }
      } else {
        double Hi = Info->ComponentBytes == 2 ? 65535.0 : 4294967295.0;
        if (Info->ComponentBytes == 2) {
          auto V = static_cast<uint16_t>(std::clamp(Clear[I], 0.0, Hi));
          memcpy(Texel.data() + I * 2, &V, 2);
        } else {
          auto V = static_cast<uint32_t>(std::clamp(Clear[I], 0.0, Hi));
          memcpy(Texel.data() + I * 4, &V, 4);
        }
      }
    }
    return Error::success();
  }

  return createStringError(inconvertibleErrorCode(),
                           "attachment clear color is not yet supported "
                           "for this format");
}

Error unpackColor(ResourceFormat Format, ArrayRef<uint8_t> Texel,
                  MutableArrayRef<double> Out) {
  if (Format == ResourceFormat::R10G10B10A2_UNORM) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "unpack destination has %zu component(s), "
                               "expected 4",
                               Out.size());
    uint32_t Word;
    memcpy(&Word, Texel.data(), sizeof(Word));
    Out[0] = (Word & 0x3FF) / 1023.0;
    Out[1] = ((Word >> 10) & 0x3FF) / 1023.0;
    Out[2] = ((Word >> 20) & 0x3FF) / 1023.0;
    Out[3] = ((Word >> 30) & 0x3) / 3.0;
    return Error::success();
  }

  // (Roadmap L234) `R10G10B10A2_SNORM`: the inverse of `packClearColor`'s
  // own special case above -- sign-extend each field from its own bit
  // width before dividing by that field's `2^(bits-1)-1` scale.
  if (Format == ResourceFormat::R10G10B10A2_SNORM) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "unpack destination has %zu component(s), "
                               "expected 4",
                               Out.size());
    uint32_t Word;
    memcpy(&Word, Texel.data(), sizeof(Word));
    auto SignExtend10 = [](uint32_t Field) -> double {
      int32_t Signed = static_cast<int32_t>(Field << 22) >> 22;
      return std::clamp(Signed / 511.0, -1.0, 1.0);
    };
    auto SignExtend2 = [](uint32_t Field) -> double {
      int32_t Signed = static_cast<int32_t>(Field << 30) >> 30;
      return std::clamp(static_cast<double>(Signed), -1.0, 1.0);
    };
    Out[0] = SignExtend10(Word & 0x3FF);
    Out[1] = SignExtend10((Word >> 10) & 0x3FF);
    Out[2] = SignExtend10((Word >> 20) & 0x3FF);
    Out[3] = SignExtend2((Word >> 30) & 0x3);
    return Error::success();
  }

  // (Roadmap E5) `VK_FORMAT_A1B5G5R5_UNORM_PACK16`: the inverse of
  // `packClearColor`'s special case above.
  if (Format == ResourceFormat::A1B5G5R5_UNORM) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "unpack destination has %zu component(s), "
                               "expected 4",
                               Out.size());
    uint16_t Word;
    memcpy(&Word, Texel.data(), sizeof(Word));
    Out[0] = (Word & 0x1F) / 31.0;
    Out[1] = ((Word >> 5) & 0x1F) / 31.0;
    Out[2] = ((Word >> 10) & 0x1F) / 31.0;
    Out[3] = ((Word >> 15) & 0x1) / 1.0;
    return Error::success();
  }

  // (Roadmap L252) `VK_EXT_4444_formats`'s two formats: the inverse of
  // `packClearColor`'s special case above.
  if (Format == ResourceFormat::A4R4G4B4_UNORM ||
      Format == ResourceFormat::A4B4G4R4_UNORM) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "unpack destination has %zu component(s), "
                               "expected 4",
                               Out.size());
    uint16_t Word;
    memcpy(&Word, Texel.data(), sizeof(Word));
    unsigned SecondIdx = Format == ResourceFormat::A4R4G4B4_UNORM ? 0 : 2;
    unsigned FourthIdx = Format == ResourceFormat::A4R4G4B4_UNORM ? 2 : 0;
    Out[3] = ((Word >> 12) & 0xF) / 15.0;
    Out[SecondIdx] = ((Word >> 8) & 0xF) / 15.0;
    Out[1] = ((Word >> 4) & 0xF) / 15.0;
    Out[FourthIdx] = (Word & 0xF) / 15.0;
    return Error::success();
  }

  // (Roadmap H7r) The remaining core-1.0 packed 16-bit formats: the
  // inverse of `packClearColor`'s special cases above.
  if (Format == ResourceFormat::R4G4B4A4_UNORM ||
      Format == ResourceFormat::B4G4R4A4_UNORM) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "unpack destination has %zu component(s), "
                               "expected 4",
                               Out.size());
    uint16_t Word;
    memcpy(&Word, Texel.data(), sizeof(Word));
    unsigned FirstIdx = Format == ResourceFormat::R4G4B4A4_UNORM ? 0 : 2;
    unsigned ThirdIdx = Format == ResourceFormat::R4G4B4A4_UNORM ? 2 : 0;
    Out[FirstIdx] = ((Word >> 12) & 0xF) / 15.0;
    Out[1] = ((Word >> 8) & 0xF) / 15.0;
    Out[ThirdIdx] = ((Word >> 4) & 0xF) / 15.0;
    Out[3] = (Word & 0xF) / 15.0;
    return Error::success();
  }
  if (Format == ResourceFormat::R5G6B5_UNORM ||
      Format == ResourceFormat::B5G6R5_UNORM) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "unpack destination has %zu component(s), "
                               "expected 4",
                               Out.size());
    uint16_t Word;
    memcpy(&Word, Texel.data(), sizeof(Word));
    unsigned FirstIdx = Format == ResourceFormat::R5G6B5_UNORM ? 0 : 2;
    unsigned ThirdIdx = Format == ResourceFormat::R5G6B5_UNORM ? 2 : 0;
    Out[FirstIdx] = ((Word >> 11) & 0x1F) / 31.0;
    Out[1] = ((Word >> 5) & 0x3F) / 63.0;
    Out[ThirdIdx] = (Word & 0x1F) / 31.0;
    // Neither format has an alpha channel -- read back as opaque, matching
    // `A8_UNORM`'s own "missing channel reads as its identity value" style
    // precedent below (there `0`, here `1.0` since color reads default to
    // fully opaque).
    Out[3] = 1.0;
    return Error::success();
  }
  if (Format == ResourceFormat::R5G5B5A1_UNORM ||
      Format == ResourceFormat::B5G5R5A1_UNORM) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "unpack destination has %zu component(s), "
                               "expected 4",
                               Out.size());
    uint16_t Word;
    memcpy(&Word, Texel.data(), sizeof(Word));
    unsigned FirstIdx = Format == ResourceFormat::R5G5B5A1_UNORM ? 0 : 2;
    unsigned ThirdIdx = Format == ResourceFormat::R5G5B5A1_UNORM ? 2 : 0;
    Out[FirstIdx] = ((Word >> 11) & 0x1F) / 31.0;
    Out[1] = ((Word >> 6) & 0x1F) / 31.0;
    Out[ThirdIdx] = ((Word >> 1) & 0x1F) / 31.0;
    Out[3] = (Word & 0x1) / 1.0;
    return Error::success();
  }
  if (Format == ResourceFormat::A1R5G5B5_UNORM) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "unpack destination has %zu component(s), "
                               "expected 4",
                               Out.size());
    uint16_t Word;
    memcpy(&Word, Texel.data(), sizeof(Word));
    Out[0] = ((Word >> 10) & 0x1F) / 31.0;
    Out[1] = ((Word >> 5) & 0x1F) / 31.0;
    Out[2] = (Word & 0x1F) / 31.0;
    Out[3] = ((Word >> 15) & 0x1) / 1.0;
    return Error::success();
  }

  // (Roadmap E5) `VK_FORMAT_A8_UNORM`: the inverse of `packClearColor`'s
  // special case above -- the color components read back as `0`, matching
  // this format's lack of any.
  if (Format == ResourceFormat::A8_UNORM) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "unpack destination has %zu component(s), "
                               "expected 4",
                               Out.size());
    Out[0] = Out[1] = Out[2] = 0.0;
    Out[3] = Texel[0] / 255.0;
    return Error::success();
  }

  // (Roadmap H8o) `R8_UNORM`/`R8_SNORM`: the inverse of `packClearColor`'s
  // special case above -- `BC4Decode`'s own sampling-bridge target
  // (BCSamplingBridge.h), read back into logical red with green/blue at
  // their identity value (`0`) and alpha fully opaque, the same
  // "missing channel reads as its identity value" precedent
  // `R5G6B5_UNORM` above already established for a missing alpha.
  if (Format == ResourceFormat::R8_UNORM ||
      Format == ResourceFormat::R8_SNORM) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "unpack destination has %zu component(s), "
                               "expected 4",
                               Out.size());
    bool Signed = Format == ResourceFormat::R8_SNORM;
    Out[0] = Signed ? std::clamp(static_cast<int8_t>(Texel[0]) / 127.0, -1.0, 1.0)
                    : Texel[0] / 255.0;
    Out[1] = Out[2] = 0.0;
    Out[3] = 1.0;
    return Error::success();
  }

  // (Roadmap H8o) `R8G8_UNORM`/`R8G8_SNORM`: the inverse of
  // `packClearColor`'s special case above -- `BC5Decode`'s own
  // sampling-bridge target, the same convention as `R8_UNORM`/`_SNORM`
  // above with a second stored channel.
  if (Format == ResourceFormat::R8G8_UNORM ||
      Format == ResourceFormat::R8G8_SNORM) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "unpack destination has %zu component(s), "
                               "expected 4",
                               Out.size());
    bool Signed = Format == ResourceFormat::R8G8_SNORM;
    for (unsigned I = 0; I != 2; ++I)
      Out[I] = Signed
                  ? std::clamp(static_cast<int8_t>(Texel[I]) / 127.0, -1.0, 1.0)
                  : Texel[I] / 255.0;
    Out[2] = 0.0;
    Out[3] = 1.0;
    return Error::success();
  }

  // (Roadmap H8j) `R16_UNORM`/`R16_SNORM`: the inverse of
  // `packClearColor`'s special case above -- `EAC_R11_{UNORM,SNORM}`'s
  // own sampling-bridge target (ETC2SamplingBridge.h), read back into
  // logical red with green/blue at their identity value and alpha fully
  // opaque, the same convention `R8_UNORM`/`_SNORM` above already
  // established.
  if (Format == ResourceFormat::R16_UNORM ||
      Format == ResourceFormat::R16_SNORM) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "unpack destination has %zu component(s), "
                               "expected 4",
                               Out.size());
    bool Signed = Format == ResourceFormat::R16_SNORM;
    if (Signed) {
      int16_t V;
      memcpy(&V, Texel.data(), 2);
      Out[0] = std::clamp(V / 32767.0, -1.0, 1.0);
    } else {
      uint16_t V;
      memcpy(&V, Texel.data(), 2);
      Out[0] = V / 65535.0;
    }
    Out[1] = Out[2] = 0.0;
    Out[3] = 1.0;
    return Error::success();
  }

  // (Roadmap H8j) `R16G16_UNORM`/`R16G16_SNORM`: the inverse of
  // `packClearColor`'s special case above -- `EAC_R11G11_
  // {UNORM,SNORM}`'s own sampling-bridge target, the same convention as
  // `R16_UNORM`/`_SNORM` above with a second stored channel.
  if (Format == ResourceFormat::R16G16_UNORM ||
      Format == ResourceFormat::R16G16_SNORM) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "unpack destination has %zu component(s), "
                               "expected 4",
                               Out.size());
    bool Signed = Format == ResourceFormat::R16G16_SNORM;
    for (unsigned I = 0; I != 2; ++I) {
      if (Signed) {
        int16_t V;
        memcpy(&V, Texel.data() + I * 2, 2);
        Out[I] = std::clamp(V / 32767.0, -1.0, 1.0);
      } else {
        uint16_t V;
        memcpy(&V, Texel.data() + I * 2, 2);
        Out[I] = V / 65535.0;
      }
    }
    Out[2] = 0.0;
    Out[3] = 1.0;
    return Error::success();
  }

  // (Roadmap H8p) `R16_UINT`/`R16_SINT`: the inverse of `packClearColor`'s
  // own raw-integer special case above -- `Out` holds the raw integer
  // value directly, not a normalized fraction (unlike `R16_UNORM`/
  // `_SNORM` above).
  if (Format == ResourceFormat::R16_UINT ||
      Format == ResourceFormat::R16_SINT) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "unpack destination has %zu component(s), "
                               "expected 4",
                               Out.size());
    if (Format == ResourceFormat::R16_SINT) {
      int16_t V;
      memcpy(&V, Texel.data(), 2);
      Out[0] = V;
    } else {
      uint16_t V;
      memcpy(&V, Texel.data(), 2);
      Out[0] = V;
    }
    Out[1] = Out[2] = 0.0;
    Out[3] = 1.0;
    return Error::success();
  }

  // (Roadmap H8p) `R16G16_UINT`/`R16G16_SINT`: the two-channel sibling of
  // `R16_UINT`/`_SINT` above, same raw-integer convention.
  if (Format == ResourceFormat::R16G16_UINT ||
      Format == ResourceFormat::R16G16_SINT) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "unpack destination has %zu component(s), "
                               "expected 4",
                               Out.size());
    bool Signed = Format == ResourceFormat::R16G16_SINT;
    for (unsigned I = 0; I != 2; ++I) {
      if (Signed) {
        int16_t V;
        memcpy(&V, Texel.data() + I * 2, 2);
        Out[I] = V;
      } else {
        uint16_t V;
        memcpy(&V, Texel.data() + I * 2, 2);
        Out[I] = V;
      }
    }
    Out[2] = 0.0;
    Out[3] = 1.0;
    return Error::success();
  }

  // (Roadmap H170) `R8_UINT`/`R8_SINT`: the inverse of `packClearColor`'s
  // own raw-integer special case above -- same convention as
  // `R16_UINT`/`_SINT` above, one byte wide.
  if (Format == ResourceFormat::R8_UINT ||
      Format == ResourceFormat::R8_SINT) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "unpack destination has %zu component(s), "
                               "expected 4",
                               Out.size());
    if (Format == ResourceFormat::R8_SINT) {
      int8_t V;
      memcpy(&V, Texel.data(), 1);
      Out[0] = V;
    } else {
      uint8_t V;
      memcpy(&V, Texel.data(), 1);
      Out[0] = V;
    }
    Out[1] = Out[2] = 0.0;
    Out[3] = 1.0;
    return Error::success();
  }

  // (Roadmap H170) `R8G8_UINT`/`R8G8_SINT`: the two-channel sibling of
  // `R8_UINT`/`_SINT` above, same rationale and convention.
  if (Format == ResourceFormat::R8G8_UINT ||
      Format == ResourceFormat::R8G8_SINT) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "unpack destination has %zu component(s), "
                               "expected 4",
                               Out.size());
    bool Signed = Format == ResourceFormat::R8G8_SINT;
    for (unsigned I = 0; I != 2; ++I) {
      if (Signed) {
        int8_t V;
        memcpy(&V, Texel.data() + I, 1);
        Out[I] = V;
      } else {
        uint8_t V;
        memcpy(&V, Texel.data() + I, 1);
        Out[I] = V;
      }
    }
    Out[2] = 0.0;
    Out[3] = 1.0;
    return Error::success();
  }

  // (Roadmap H8p) `R8G8B8A8_UINT`/`R8G8B8A8_SINT`: same raw-integer
  // convention as `R16_UINT`/`_SINT` above, one byte per component.
  if (Format == ResourceFormat::R8G8B8A8_UINT ||
      Format == ResourceFormat::R8G8B8A8_SINT) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "unpack destination has %zu component(s), "
                               "expected 4",
                               Out.size());
    bool Signed = Format == ResourceFormat::R8G8B8A8_SINT;
    for (unsigned I = 0; I != 4; ++I)
      Out[I] = Signed ? static_cast<double>(static_cast<int8_t>(Texel[I]))
                      : static_cast<double>(Texel[I]);
    return Error::success();
  }

  // (Roadmap H98a) `R32_FLOAT`/`R32G32_FLOAT`: the inverse of
  // `packClearColor`'s own special case above -- previously missing here
  // too (same generic `Info->Components`-sized-`Out` gap `R32_UINT`/
  // `R32G32_UINT` below were already fixed for, roadmap H70), so any
  // real read-back of one of these narrower-than-4-component color
  // attachments (e.g. this row's own `host_image_copy` MSAA-resolve/
  // read-back paths) failed with a spurious "expected 1"/"expected 2"
  // error.
  if (Format == ResourceFormat::R32_FLOAT) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "unpack destination has %zu component(s), "
                               "expected 4",
                               Out.size());
    float V;
    memcpy(&V, Texel.data(), 4);
    Out[0] = V;
    Out[1] = Out[2] = 0.0;
    Out[3] = 1.0;
    return Error::success();
  }
  if (Format == ResourceFormat::R32G32_FLOAT) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "unpack destination has %zu component(s), "
                               "expected 4",
                               Out.size());
    for (unsigned I = 0; I != 2; ++I) {
      float V;
      memcpy(&V, Texel.data() + I * 4, 4);
      Out[I] = V;
    }
    Out[2] = 0.0;
    Out[3] = 1.0;
    return Error::success();
  }

  // (Roadmap H99a) `R32G32B32_FLOAT`: the inverse of `packClearColor`'s
  // own special case above -- the three-channel sibling of
  // `R32_FLOAT`/`R32G32_FLOAT`'s own inverses immediately above.
  if (Format == ResourceFormat::R32G32B32_FLOAT) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "unpack destination has %zu component(s), "
                               "expected 4",
                               Out.size());
    for (unsigned I = 0; I != 3; ++I) {
      float V;
      memcpy(&V, Texel.data() + I * 4, 4);
      Out[I] = V;
    }
    Out[3] = 1.0;
    return Error::success();
  }

  // (Roadmap H99a) `R16_FLOAT`/`R16G16_FLOAT`: the inverse of
  // `packClearColor`'s own special case above -- a binary16 (not
  // binary32) decode via `halfBitsToFloat`, the same convention the
  // generic `Info->IsFloat` path below already uses for
  // `R16G16B16A16_FLOAT`.
  if (Format == ResourceFormat::R16_FLOAT) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "unpack destination has %zu component(s), "
                               "expected 4",
                               Out.size());
    uint16_t Bits;
    memcpy(&Bits, Texel.data(), 2);
    Out[0] = halfBitsToFloat(Bits);
    Out[1] = Out[2] = 0.0;
    Out[3] = 1.0;
    return Error::success();
  }
  if (Format == ResourceFormat::R16G16_FLOAT) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "unpack destination has %zu component(s), "
                               "expected 4",
                               Out.size());
    for (unsigned I = 0; I != 2; ++I) {
      uint16_t Bits;
      memcpy(&Bits, Texel.data() + I * 2, 2);
      Out[I] = halfBitsToFloat(Bits);
    }
    Out[2] = 0.0;
    Out[3] = 1.0;
    return Error::success();
  }

  // (Roadmap H70) `R32_UINT`/`R32_SINT`: the inverse of `packClearColor`'s
  // own raw-integer special case above -- `Out` holds the raw integer
  // value directly, not a normalized fraction.
  if (Format == ResourceFormat::R32_UINT ||
      Format == ResourceFormat::R32_SINT) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                                "unpack destination has %zu component(s), "
                                "expected 4",
                                Out.size());
    if (Format == ResourceFormat::R32_SINT) {
      int32_t V;
      memcpy(&V, Texel.data(), 4);
      Out[0] = V;
    } else {
      uint32_t V;
      memcpy(&V, Texel.data(), 4);
      Out[0] = V;
    }
    Out[1] = Out[2] = 0.0;
    Out[3] = 1.0;
    return Error::success();
  }

  // (Roadmap H70) `R32G32_UINT`/`R32G32_SINT`: the two-channel sibling of
  // `R32_UINT`/`_SINT` above, same raw-integer convention.
  if (Format == ResourceFormat::R32G32_UINT ||
      Format == ResourceFormat::R32G32_SINT) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                                "unpack destination has %zu component(s), "
                                "expected 4",
                                Out.size());
    bool Signed = Format == ResourceFormat::R32G32_SINT;
    for (unsigned I = 0; I != 2; ++I) {
      if (Signed) {
        int32_t V;
        memcpy(&V, Texel.data() + I * 4, 4);
        Out[I] = V;
      } else {
        uint32_t V;
        memcpy(&V, Texel.data() + I * 4, 4);
        Out[I] = V;
      }
    }
    Out[2] = 0.0;
    Out[3] = 1.0;
    return Error::success();
  }

  // (Roadmap H70) `R32G32B32_UINT`/`R32G32B32_SINT`: the three-channel
  // sibling of `R32_UINT`/`_SINT` above, same raw-integer convention.
  if (Format == ResourceFormat::R32G32B32_UINT ||
      Format == ResourceFormat::R32G32B32_SINT) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                                "unpack destination has %zu component(s), "
                                "expected 4",
                                Out.size());
    bool Signed = Format == ResourceFormat::R32G32B32_SINT;
    for (unsigned I = 0; I != 3; ++I) {
      if (Signed) {
        int32_t V;
        memcpy(&V, Texel.data() + I * 4, 4);
        Out[I] = V;
      } else {
        uint32_t V;
        memcpy(&V, Texel.data() + I * 4, 4);
        Out[I] = V;
      }
    }
    Out[3] = 1.0;
    return Error::success();
  }

  // (Roadmap H8p) `R10G10B10A2_UINT`: the inverse of `packClearColor`'s
  // own raw-integer special case above -- each field's raw integer value
  // (R/G/B in `[0, 1023]`, A in `[0, 3]`), not a normalized fraction.
  if (Format == ResourceFormat::R10G10B10A2_UINT) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "unpack destination has %zu component(s), "
                               "expected 4",
                               Out.size());
    uint32_t Word;
    memcpy(&Word, Texel.data(), sizeof(Word));
    Out[0] = Word & 0x3FF;
    Out[1] = (Word >> 10) & 0x3FF;
    Out[2] = (Word >> 20) & 0x3FF;
    Out[3] = (Word >> 30) & 0x3u;
    return Error::success();
  }

  // (Roadmap L251) `R10G10B10A2_SINT`: the inverse of `packClearColor`'s
  // own raw-integer special case above -- unlike `R10G10B10A2_SNORM`'s
  // own unpack (which divides by each field's scale after sign-
  // extending), this reads each field's raw signed integer value
  // directly (R/G/B in `[-512, 511]`, A in `[-2, 1]`), the same
  // sign-extend-without-scaling shape `femeRTUnpackR10G10B10A2Sint`
  // (`FeMeRuntimeCPU.c`) already uses for the production sampling path.
  if (Format == ResourceFormat::R10G10B10A2_SINT) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "unpack destination has %zu component(s), "
                               "expected 4",
                               Out.size());
    uint32_t Word;
    memcpy(&Word, Texel.data(), sizeof(Word));
    auto SignExtend10 = [](uint32_t Field) -> double {
      return static_cast<double>(static_cast<int32_t>(Field << 22) >> 22);
    };
    auto SignExtend2 = [](uint32_t Field) -> double {
      return static_cast<double>(static_cast<int32_t>(Field << 30) >> 30);
    };
    Out[0] = SignExtend10(Word & 0x3FF);
    Out[1] = SignExtend10((Word >> 10) & 0x3FF);
    Out[2] = SignExtend10((Word >> 20) & 0x3FF);
    Out[3] = SignExtend2((Word >> 30) & 0x3);
    return Error::success();
  }

  // (Roadmap H8q) `E5B9G9R9_UFLOAT`: the inverse of `packClearColor`'s
  // own `encodeRGB9E5` special case above, via `decodeRGB9E5`. Alpha
  // always reads `1.0` (this format carries no alpha channel).
  if (Format == ResourceFormat::E5B9G9R9_UFLOAT) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "unpack destination has %zu component(s), "
                               "expected 4",
                               Out.size());
    uint32_t Word;
    memcpy(&Word, Texel.data(), sizeof(Word));
    decodeRGB9E5(Word, Out[0], Out[1], Out[2]);
    Out[3] = 1.0;
    return Error::success();
  }

  // (Roadmap L134(i)) `R11G11B10_FLOAT`: the inverse of `packClearColor`'s
  // own `encodeR11G11B10Float` special case above, via
  // `decodeR11G11B10Float`. Alpha always reads `1.0` (this format
  // carries no alpha channel either).
  if (Format == ResourceFormat::R11G11B10_FLOAT) {
    if (Out.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "unpack destination has %zu component(s), "
                               "expected 4",
                               Out.size());
    uint32_t Word;
    memcpy(&Word, Texel.data(), sizeof(Word));
    decodeR11G11B10Float(Word, Out[0], Out[1], Out[2]);
    Out[3] = 1.0;
    return Error::success();
  }

  Expected<FormatInfo> Info = getFormatInfo(Format);
  if (!Info)
    return Info.takeError();
  if (Out.size() != Info->Components)
    return createStringError(inconvertibleErrorCode(),
                             "unpack destination has %zu component(s), "
                             "expected %u",
                             Out.size(), Info->Components);

  if (Info->IsFloat) {
    for (unsigned I = 0; I != Info->Components; ++I) {
      if (Info->ComponentBytes == 2) {
        // (Roadmap H8o) See `packClearColor`'s identical comment above:
        // a 2-byte float component is a binary16 value, converted
        // through `llvm::APFloat` rather than `memcpy`-ed into a `float`
        // directly.
        uint16_t Bits;
        memcpy(&Bits, Texel.data() + I * Info->ComponentBytes,
              Info->ComponentBytes);
        Out[I] = halfBitsToFloat(Bits);
        continue;
      }
      float F;
      memcpy(&F, Texel.data() + I * Info->ComponentBytes, Info->ComponentBytes);
      Out[I] = F;
    }
    return Error::success();
  }

  // (Roadmap H170) The inverse of `packClearColor`'s own identical
  // integer-format branch above, for the same still-missing formats
  // (`R16G16B16A16_{UINT,SINT}`/`R32G32B32A32_{UINT,SINT}` -- `R8_{UINT,
  // SINT}`/`R8G8_{UINT,SINT}` have their own earlier branch above,
  // alongside `R16_UINT`/`_SINT`, for the same `Out.size()` mismatch
  // reason `packClearColor`'s own comment there explains): read each
  // component's raw bit pattern for its own width/signedness back out as
  // a plain reference numeric value, no scaling.
  if (Format == ResourceFormat::R16G16B16A16_UINT ||
      Format == ResourceFormat::R16G16B16A16_SINT ||
      Format == ResourceFormat::R32G32B32A32_UINT ||
      Format == ResourceFormat::R32G32B32A32_SINT) {
    bool Signed = !isUnsignedIntegerColorAttachmentFormat(Format);
    for (unsigned I = 0; I != Info->Components; ++I) {
      switch (Info->ComponentBytes) {
      case 2: {
        if (Signed) {
          int16_t V;
          memcpy(&V, Texel.data() + I * 2, 2);
          Out[I] = V;
        } else {
          uint16_t V;
          memcpy(&V, Texel.data() + I * 2, 2);
          Out[I] = V;
        }
        break;
      }
      case 4: {
        if (Signed) {
          int32_t V;
          memcpy(&V, Texel.data() + I * 4, 4);
          Out[I] = V;
        } else {
          uint32_t V;
          memcpy(&V, Texel.data() + I * 4, 4);
          Out[I] = V;
        }
        break;
      }
      default:
        return createStringError(inconvertibleErrorCode(),
                                 "unexpected integer component width %u",
                                 Info->ComponentBytes);
      }
    }
    return Error::success();
  }

  if (Format == ResourceFormat::R8G8B8A8_UNORM ||
      Format == ResourceFormat::R8G8B8A8_UNORM_SRGB) {
    bool IsSRGB = Format == ResourceFormat::R8G8B8A8_UNORM_SRGB;
    for (unsigned I = 0; I != Info->Components; ++I) {
      double V = Texel[I] / 255.0;
      // (Roadmap L125x) Alpha (component 3) is never sRGB-encoded, so it
      // is never decoded here either -- mirrors `packClearColor`'s own
      // convention above.
      Out[I] = (IsSRGB && I != 3) ? srgbToLinear(V) : V;
    }
    return Error::success();
  }

  // (Roadmap L234) `R8G8B8A8_SNORM`: the inverse of `packClearColor`'s own
  // branch above.
  if (Format == ResourceFormat::R8G8B8A8_SNORM) {
    for (unsigned I = 0; I != Info->Components; ++I) {
      auto V = static_cast<int8_t>(Texel[I]);
      Out[I] = std::clamp(V / 127.0, -1.0, 1.0);
    }
    return Error::success();
  }

  if (Format == ResourceFormat::B8G8R8A8_UNORM ||
      Format == ResourceFormat::B8G8R8A8_UNORM_SRGB) {
    static const unsigned Swizzle[4] = {2, 1, 0, 3};
    bool IsSRGB = Format == ResourceFormat::B8G8R8A8_UNORM_SRGB;
    for (unsigned I = 0; I != Info->Components; ++I) {
      double V = Texel[I] / 255.0;
      Out[Swizzle[I]] = (IsSRGB && Swizzle[I] != 3) ? srgbToLinear(V) : V;
    }
    return Error::success();
  }

  if (Format == ResourceFormat::R16G16B16A16_UNORM) {
    for (unsigned I = 0; I != Info->Components; ++I) {
      uint16_t V;
      memcpy(&V, Texel.data() + I * 2, 2);
      Out[I] = V / 65535.0;
    }
    return Error::success();
  }

  if (Format == ResourceFormat::R16G16B16A16_SNORM) {
    for (unsigned I = 0; I != Info->Components; ++I) {
      int16_t V;
      memcpy(&V, Texel.data() + I * 2, 2);
      Out[I] = std::clamp(V / 32767.0, -1.0, 1.0);
    }
    return Error::success();
  }

  return createStringError(inconvertibleErrorCode(),
                           "attachment color is not yet unpackable for "
                           "this format");
}

Error packDepthClear(ResourceFormat Format, double Depth,
                     MutableArrayRef<uint8_t> Texel) {
  double Clamped = std::clamp(Depth, 0.0, 1.0);
  switch (Format) {
  case ResourceFormat::D16_UNORM: {
    uint16_t V = static_cast<uint16_t>(std::lround(Clamped * 65535.0));
    memcpy(Texel.data(), &V, sizeof(V));
    return Error::success();
  }
  case ResourceFormat::D32_FLOAT: {
    float F = static_cast<float>(Clamped);
    memcpy(Texel.data(), &F, sizeof(F));
    return Error::success();
  }
  case ResourceFormat::X8_D24_UNORM:
  case ResourceFormat::D24_UNORM_S8_UINT: {
    // Read-modify-write: only the low 24 bits are depth, and the high
    // byte (stencil) must survive untouched (see this function's header
    // comment).
    uint32_t Word;
    memcpy(&Word, Texel.data(), sizeof(Word));
    uint32_t D = static_cast<uint32_t>(std::lround(Clamped * 16777215.0));
    Word = (Word & 0xFF000000u) | (D & 0x00FFFFFFu);
    memcpy(Texel.data(), &Word, sizeof(Word));
    return Error::success();
  }
  case ResourceFormat::D32_FLOAT_S8X24_UINT: {
    // Unlike `D24_UNORM_S8_UINT`, depth and stencil are two entirely
    // separate 4-byte words (`getFormatInfo`'s own comment), not bits of
    // one shared word, so this is a plain write of the first word rather
    // than a read-modify-write.
    float F = static_cast<float>(Clamped);
    memcpy(Texel.data(), &F, sizeof(F));
    return Error::success();
  }
  default:
    return createStringError(inconvertibleErrorCode(),
                             "depth clear is not yet supported for this "
                             "format");
  }
}

Error unpackDepth(ResourceFormat Format, ArrayRef<uint8_t> Texel,
                  double &Depth) {
  switch (Format) {
  case ResourceFormat::D16_UNORM: {
    uint16_t V;
    memcpy(&V, Texel.data(), sizeof(V));
    Depth = V / 65535.0;
    return Error::success();
  }
  case ResourceFormat::D32_FLOAT: {
    float F;
    memcpy(&F, Texel.data(), sizeof(F));
    Depth = F;
    return Error::success();
  }
  case ResourceFormat::X8_D24_UNORM:
  case ResourceFormat::D24_UNORM_S8_UINT: {
    uint32_t Word;
    memcpy(&Word, Texel.data(), sizeof(Word));
    Depth = (Word & 0x00FFFFFFu) / 16777215.0;
    return Error::success();
  }
  case ResourceFormat::D32_FLOAT_S8X24_UINT: {
    float F;
    memcpy(&F, Texel.data(), sizeof(F));
    Depth = F;
    return Error::success();
  }
  default:
    return createStringError(inconvertibleErrorCode(),
                             "depth unpack is not yet supported for this "
                             "format");
  }
}

Error packStencilClear(ResourceFormat Format, uint32_t Stencil,
                       MutableArrayRef<uint8_t> Texel) {
  // Stencil clear/reference values are an integer, not a normalized
  // fraction (matching `VkClearDepthStencilValue::stencil`).
  uint8_t S = static_cast<uint8_t>(std::min<uint32_t>(Stencil, 0xFF));
  switch (Format) {
  case ResourceFormat::S8_UINT:
    Texel[0] = S;
    return Error::success();
  case ResourceFormat::D24_UNORM_S8_UINT: {
    // Read-modify-write: only the high byte is stencil; the low 24 bits
    // (depth) must survive untouched.
    uint32_t Word;
    memcpy(&Word, Texel.data(), sizeof(Word));
    Word = (Word & 0x00FFFFFFu) | (static_cast<uint32_t>(S) << 24);
    memcpy(Texel.data(), &Word, sizeof(Word));
    return Error::success();
  }
  case ResourceFormat::D32_FLOAT_S8X24_UINT: {
    // Stencil lives in the low byte of the second 4-byte word
    // (`getFormatInfo`'s own comment); a read-modify-write of that word
    // preserves its own upper, otherwise-unused bytes.
    uint32_t Word;
    memcpy(&Word, Texel.data() + 4, sizeof(Word));
    Word = (Word & 0xFFFFFF00u) | static_cast<uint32_t>(S);
    memcpy(Texel.data() + 4, &Word, sizeof(Word));
    return Error::success();
  }
  default:
    return createStringError(inconvertibleErrorCode(),
                             "stencil clear is not yet supported for this "
                             "format");
  }
}

Error unpackStencil(ResourceFormat Format, ArrayRef<uint8_t> Texel,
                    uint32_t &Stencil) {
  switch (Format) {
  case ResourceFormat::S8_UINT:
    Stencil = Texel[0];
    return Error::success();
  case ResourceFormat::D24_UNORM_S8_UINT: {
    uint32_t Word;
    memcpy(&Word, Texel.data(), sizeof(Word));
    Stencil = Word >> 24;
    return Error::success();
  }
  case ResourceFormat::D32_FLOAT_S8X24_UINT: {
    uint32_t Word;
    memcpy(&Word, Texel.data() + 4, sizeof(Word));
    Stencil = Word & 0xFFu;
    return Error::success();
  }
  default:
    return createStringError(inconvertibleErrorCode(),
                             "stencil unpack is not yet supported for this "
                             "format");
  }
}

namespace {

/// Copies one texel's depth aspect between \p Buffer (\p Format's own
/// per-texel depth-aspect encoding, `getDepthAspectBufferSize`) and
/// \p ImageTexel (a full, interleaved combined depth/stencil texel), in
/// whichever direction \p ToImage selects, as a read-modify-write that
/// leaves the texel's stencil bits untouched on a buffer-to-image copy.
/// Shared per-texel body of `copyDepthAspectRegion`'s loop below.
Error copyOneDepthAspectTexel(ResourceFormat Format, bool ToImage,
                              MutableArrayRef<uint8_t> Buffer,
                              MutableArrayRef<uint8_t> ImageTexel) {
  switch (Format) {
  case ResourceFormat::D24_UNORM_S8_UINT: {
    // Both the buffer's depth-aspect word and the image's combined texel
    // use the same 32-bit-word layout (D24 in the low 24 bits, Vulkan
    // spec "Buffer and Image Addressing"); only the stencil aspect's high
    // byte must be preserved on a buffer-to-image write.
    uint32_t BufferWord;
    memcpy(&BufferWord, Buffer.data(), sizeof(BufferWord));
    if (ToImage) {
      uint32_t ImageWord;
      memcpy(&ImageWord, ImageTexel.data(), sizeof(ImageWord));
      ImageWord = (ImageWord & 0xFF000000u) | (BufferWord & 0x00FFFFFFu);
      memcpy(ImageTexel.data(), &ImageWord, sizeof(ImageWord));
    } else {
      memcpy(Buffer.data(), ImageTexel.data(), sizeof(uint32_t));
    }
    return Error::success();
  }
  case ResourceFormat::D32_FLOAT_S8X24_UINT:
    // The depth aspect is its own standalone 4-byte float word (the first
    // of the format's two 4-byte words, `getFormatInfo`'s own comment),
    // never interleaved with stencil at all, so this is a plain copy.
    if (ToImage)
      memcpy(ImageTexel.data(), Buffer.data(), 4);
    else
      memcpy(Buffer.data(), ImageTexel.data(), 4);
    return Error::success();
  default:
    return createStringError(inconvertibleErrorCode(),
                             "depth-aspect region copy is not yet "
                             "supported for this format");
  }
}

/// The stencil-aspect peer of `copyOneDepthAspectTexel`.
Error copyOneStencilAspectTexel(ResourceFormat Format, bool ToImage,
                                MutableArrayRef<uint8_t> Buffer,
                                MutableArrayRef<uint8_t> ImageTexel) {
  switch (Format) {
  case ResourceFormat::D24_UNORM_S8_UINT: {
    uint32_t ImageWord;
    memcpy(&ImageWord, ImageTexel.data(), sizeof(ImageWord));
    if (ToImage) {
      ImageWord =
          (ImageWord & 0x00FFFFFFu) | (static_cast<uint32_t>(Buffer[0]) << 24);
      memcpy(ImageTexel.data(), &ImageWord, sizeof(ImageWord));
    } else {
      Buffer[0] = static_cast<uint8_t>(ImageWord >> 24);
    }
    return Error::success();
  }
  case ResourceFormat::D32_FLOAT_S8X24_UINT: {
    uint32_t Word1;
    memcpy(&Word1, ImageTexel.data() + 4, sizeof(Word1));
    if (ToImage) {
      Word1 = (Word1 & 0xFFFFFF00u) | static_cast<uint32_t>(Buffer[0]);
      memcpy(ImageTexel.data() + 4, &Word1, sizeof(Word1));
    } else {
      Buffer[0] = static_cast<uint8_t>(Word1 & 0xFFu);
    }
    return Error::success();
  }
  default:
    return createStringError(inconvertibleErrorCode(),
                             "stencil-aspect region copy is not yet "
                             "supported for this format");
  }
}

} // namespace

Expected<uint32_t> getDepthAspectBufferSize(ResourceFormat Format) {
  switch (Format) {
  case ResourceFormat::D24_UNORM_S8_UINT:
  case ResourceFormat::D32_FLOAT_S8X24_UINT:
    return 4;
  default:
    return createStringError(inconvertibleErrorCode(),
                             "format has no separate depth-aspect buffer "
                             "encoding (only a combined depth/stencil "
                             "format's single-aspect copy needs one)");
  }
}

Expected<uint32_t> getStencilAspectBufferSize(ResourceFormat Format) {
  switch (Format) {
  case ResourceFormat::D24_UNORM_S8_UINT:
  case ResourceFormat::D32_FLOAT_S8X24_UINT:
    return 1;
  default:
    return createStringError(inconvertibleErrorCode(),
                             "format has no separate stencil-aspect buffer "
                             "encoding (only a combined depth/stencil "
                             "format's single-aspect copy needs one)");
  }
}

Error copyDepthAspectRegion(ResourceFormat Format, bool ToImage,
                            MutableArrayRef<uint8_t> Buffer,
                            MutableArrayRef<uint8_t> Image,
                            uint32_t TexelCount) {
  Expected<uint32_t> BufferElemSize = getDepthAspectBufferSize(Format);
  if (!BufferElemSize)
    return BufferElemSize.takeError();
  Expected<uint32_t> ImageElemSize = getFixtureFormatElementSize(Format);
  if (!ImageElemSize)
    return ImageElemSize.takeError();
  for (uint32_t I = 0; I != TexelCount; ++I) {
    if (Error E = copyOneDepthAspectTexel(
            Format, ToImage, Buffer.slice(I * *BufferElemSize, *BufferElemSize),
            Image.slice(I * *ImageElemSize, *ImageElemSize)))
      return E;
  }
  return Error::success();
}

Error copyStencilAspectRegion(ResourceFormat Format, bool ToImage,
                              MutableArrayRef<uint8_t> Buffer,
                              MutableArrayRef<uint8_t> Image,
                              uint32_t TexelCount) {
  Expected<uint32_t> BufferElemSize = getStencilAspectBufferSize(Format);
  if (!BufferElemSize)
    return BufferElemSize.takeError();
  Expected<uint32_t> ImageElemSize = getFixtureFormatElementSize(Format);
  if (!ImageElemSize)
    return ImageElemSize.takeError();
  for (uint32_t I = 0; I != TexelCount; ++I) {
    if (Error E = copyOneStencilAspectTexel(
            Format, ToImage, Buffer.slice(I * *BufferElemSize, *BufferElemSize),
            Image.slice(I * *ImageElemSize, *ImageElemSize)))
      return E;
  }
  return Error::success();
}

namespace {

StringRef formatFixtureName(ResourceFormat Format) {
  switch (Format) {
  case ResourceFormat::Unknown:
    return "unknown";
  case ResourceFormat::R32_FLOAT:
    return "r32-float";
  case ResourceFormat::R32G32_FLOAT:
    return "r32g32-float";
  case ResourceFormat::R32G32B32_FLOAT:
    return "r32g32b32-float";
  case ResourceFormat::R32G32B32A32_FLOAT:
    return "r32g32b32a32-float";
  case ResourceFormat::R32_UINT:
    return "r32-uint";
  case ResourceFormat::R32G32_UINT:
    return "r32g32-uint";
  case ResourceFormat::R32G32B32_UINT:
    return "r32g32b32-uint";
  case ResourceFormat::R32G32B32A32_UINT:
    return "r32g32b32a32-uint";
  case ResourceFormat::R32_SINT:
    return "r32-sint";
  case ResourceFormat::R32G32_SINT:
    return "r32g32-sint";
  case ResourceFormat::R32G32B32_SINT:
    return "r32g32b32-sint";
  case ResourceFormat::R32G32B32A32_SINT:
    return "r32g32b32a32-sint";
  case ResourceFormat::R8G8B8A8_UNORM:
    return "r8g8b8a8-unorm";
  case ResourceFormat::R8G8B8A8_SNORM:
    return "r8g8b8a8-snorm";
  case ResourceFormat::R8G8B8A8_UINT:
    return "r8g8b8a8-uint";
  case ResourceFormat::R8G8B8A8_SINT:
    return "r8g8b8a8-sint";
  case ResourceFormat::R8G8B8A8_UNORM_SRGB:
    return "r8g8b8a8-unorm-srgb";
  case ResourceFormat::B8G8R8A8_UNORM:
    return "b8g8r8a8-unorm";
  case ResourceFormat::B8G8R8A8_UNORM_SRGB:
    return "b8g8r8a8-unorm-srgb";
  case ResourceFormat::R16G16B16A16_FLOAT:
    return "r16g16b16a16-float";
  case ResourceFormat::R16G16B16A16_UNORM:
    return "r16g16b16a16-unorm";
  case ResourceFormat::R16G16B16A16_SNORM:
    return "r16g16b16a16-snorm";
  case ResourceFormat::R16G16B16A16_UINT:
    return "r16g16b16a16-uint";
  case ResourceFormat::R16G16B16A16_SINT:
    return "r16g16b16a16-sint";
  case ResourceFormat::R11G11B10_FLOAT:
    return "r11g11b10-float";
  case ResourceFormat::R10G10B10A2_UNORM:
    return "r10g10b10a2-unorm";
  case ResourceFormat::R10G10B10A2_UINT:
    return "r10g10b10a2-uint";
  case ResourceFormat::E5B9G9R9_UFLOAT:
    return "e5b9g9r9-ufloat";
  // (Roadmap H19o) `R10G10B10A2_{SNORM,SINT}`: same rationale as
  // `R8_{SNORM,SINT}` above -- no clear-color/texel fixture support
  // exists for them yet, but they still need a name for diagnostics.
  case ResourceFormat::R10G10B10A2_SNORM:
    return "r10g10b10a2-snorm";
  case ResourceFormat::R10G10B10A2_SINT:
    return "r10g10b10a2-sint";
  case ResourceFormat::D16_UNORM:
    return "d16-unorm";
  case ResourceFormat::D32_FLOAT:
    return "d32-float";
  case ResourceFormat::D24_UNORM_S8_UINT:
    return "d24-unorm-s8-uint";
  case ResourceFormat::X8_D24_UNORM:
    return "x8-d24-unorm";
  case ResourceFormat::D32_FLOAT_S8X24_UINT:
    return "d32-float-s8x24-uint";
  case ResourceFormat::S8_UINT:
    return "s8-uint";
  case ResourceFormat::A8_UNORM:
    return "a8-unorm";
  case ResourceFormat::A1B5G5R5_UNORM:
    return "a1b5g5r5-unorm";
  // (Roadmap E19) `VK_EXT_4444_formats`: no clear-color/texel fixture
  // support exists for them yet (see `getFormatInfo` above), same as
  // E20's ASTC formats below, but they still need a name for diagnostics.
  case ResourceFormat::A4R4G4B4_UNORM:
    return "a4r4g4b4-unorm";
  case ResourceFormat::A4B4G4R4_UNORM:
    return "a4b4g4r4-unorm";
  // (Roadmap H7r) The remaining core-1.0 packed 16-bit formats.
  case ResourceFormat::R4G4B4A4_UNORM:
    return "r4g4b4a4-unorm";
  case ResourceFormat::B4G4R4A4_UNORM:
    return "b4g4r4a4-unorm";
  case ResourceFormat::R5G6B5_UNORM:
    return "r5g6b5-unorm";
  case ResourceFormat::B5G6R5_UNORM:
    return "b5g6r5-unorm";
  case ResourceFormat::R5G5B5A1_UNORM:
    return "r5g5b5a1-unorm";
  case ResourceFormat::B5G5R5A1_UNORM:
    return "b5g5r5a1-unorm";
  case ResourceFormat::A1R5G5B5_UNORM:
    return "a1r5g5b5-unorm";
  // (Roadmap H19j) `R8_{UNORM,SNORM,UINT,SINT}`: no clear-color/texel
  // fixture support exists for them yet (see `getFormatInfo` above), same
  // as the packed 16-bit formats above, but they still need a name for
  // diagnostics.
  case ResourceFormat::R8_UNORM:
    return "r8-unorm";
  case ResourceFormat::R8_SNORM:
    return "r8-snorm";
  case ResourceFormat::R8_UINT:
    return "r8-uint";
  case ResourceFormat::R8_SINT:
    return "r8-sint";
  // (Roadmap H19n) `R8G8_{UNORM,SNORM,UINT,SINT}`: same rationale as the
  // single-channel `R8` formats above.
  case ResourceFormat::R8G8_UNORM:
    return "r8g8-unorm";
  case ResourceFormat::R8G8_SNORM:
    return "r8g8-snorm";
  case ResourceFormat::R8G8_UINT:
    return "r8g8-uint";
  case ResourceFormat::R8G8_SINT:
    return "r8g8-sint";
  // (Roadmap H19n) `R16_{FLOAT,UNORM,SNORM,UINT,SINT}`: same rationale as
  // the single-channel `R8` formats above.
  case ResourceFormat::R16_FLOAT:
    return "r16-float";
  case ResourceFormat::R16_UNORM:
    return "r16-unorm";
  case ResourceFormat::R16_SNORM:
    return "r16-snorm";
  case ResourceFormat::R16_UINT:
    return "r16-uint";
  case ResourceFormat::R16_SINT:
    return "r16-sint";
  // (Roadmap H19n) `R16G16_{FLOAT,UNORM,SNORM,UINT,SINT}`: same
  // rationale as the two-channel `R8G8` formats above.
  case ResourceFormat::R16G16_FLOAT:
    return "r16g16-float";
  case ResourceFormat::R16G16_UNORM:
    return "r16g16-unorm";
  case ResourceFormat::R16G16_SNORM:
    return "r16g16-snorm";
  case ResourceFormat::R16G16_UINT:
    return "r16g16-uint";
  case ResourceFormat::R16G16_SINT:
    return "r16g16-sint";
  // (Roadmap E20) ASTC block-compressed formats: no clear-color/texel
  // fixture support exists for them yet (see `getFixtureFormatElementSize`
  // below), but they still need a name for diagnostics.
  case ResourceFormat::ASTC_4x4_UNORM:
    return "astc-4x4-unorm";
  case ResourceFormat::ASTC_4x4_SRGB:
    return "astc-4x4-srgb";
  case ResourceFormat::ASTC_5x4_UNORM:
    return "astc-5x4-unorm";
  case ResourceFormat::ASTC_5x4_SRGB:
    return "astc-5x4-srgb";
  case ResourceFormat::ASTC_5x5_UNORM:
    return "astc-5x5-unorm";
  case ResourceFormat::ASTC_5x5_SRGB:
    return "astc-5x5-srgb";
  case ResourceFormat::ASTC_6x5_UNORM:
    return "astc-6x5-unorm";
  case ResourceFormat::ASTC_6x5_SRGB:
    return "astc-6x5-srgb";
  case ResourceFormat::ASTC_6x6_UNORM:
    return "astc-6x6-unorm";
  case ResourceFormat::ASTC_6x6_SRGB:
    return "astc-6x6-srgb";
  case ResourceFormat::ASTC_8x5_UNORM:
    return "astc-8x5-unorm";
  case ResourceFormat::ASTC_8x5_SRGB:
    return "astc-8x5-srgb";
  case ResourceFormat::ASTC_8x6_UNORM:
    return "astc-8x6-unorm";
  case ResourceFormat::ASTC_8x6_SRGB:
    return "astc-8x6-srgb";
  case ResourceFormat::ASTC_8x8_UNORM:
    return "astc-8x8-unorm";
  case ResourceFormat::ASTC_8x8_SRGB:
    return "astc-8x8-srgb";
  case ResourceFormat::ASTC_10x5_UNORM:
    return "astc-10x5-unorm";
  case ResourceFormat::ASTC_10x5_SRGB:
    return "astc-10x5-srgb";
  case ResourceFormat::ASTC_10x6_UNORM:
    return "astc-10x6-unorm";
  case ResourceFormat::ASTC_10x6_SRGB:
    return "astc-10x6-srgb";
  case ResourceFormat::ASTC_10x8_UNORM:
    return "astc-10x8-unorm";
  case ResourceFormat::ASTC_10x8_SRGB:
    return "astc-10x8-srgb";
  case ResourceFormat::ASTC_10x10_UNORM:
    return "astc-10x10-unorm";
  case ResourceFormat::ASTC_10x10_SRGB:
    return "astc-10x10-srgb";
  case ResourceFormat::ASTC_12x10_UNORM:
    return "astc-12x10-unorm";
  case ResourceFormat::ASTC_12x10_SRGB:
    return "astc-12x10-srgb";
  case ResourceFormat::ASTC_12x12_UNORM:
    return "astc-12x12-unorm";
  case ResourceFormat::ASTC_12x12_SRGB:
    return "astc-12x12-srgb";
  // (Roadmap E21) HDR-only ASTC block-compressed formats: same "name only,
  // no fixture support yet" status as their LDR counterparts above.
  case ResourceFormat::ASTC_4x4_SFLOAT:
    return "astc-4x4-sfloat";
  case ResourceFormat::ASTC_5x4_SFLOAT:
    return "astc-5x4-sfloat";
  case ResourceFormat::ASTC_5x5_SFLOAT:
    return "astc-5x5-sfloat";
  case ResourceFormat::ASTC_6x5_SFLOAT:
    return "astc-6x5-sfloat";
  case ResourceFormat::ASTC_6x6_SFLOAT:
    return "astc-6x6-sfloat";
  case ResourceFormat::ASTC_8x5_SFLOAT:
    return "astc-8x5-sfloat";
  case ResourceFormat::ASTC_8x6_SFLOAT:
    return "astc-8x6-sfloat";
  case ResourceFormat::ASTC_8x8_SFLOAT:
    return "astc-8x8-sfloat";
  case ResourceFormat::ASTC_10x5_SFLOAT:
    return "astc-10x5-sfloat";
  case ResourceFormat::ASTC_10x6_SFLOAT:
    return "astc-10x6-sfloat";
  case ResourceFormat::ASTC_10x8_SFLOAT:
    return "astc-10x8-sfloat";
  case ResourceFormat::ASTC_10x10_SFLOAT:
    return "astc-10x10-sfloat";
  case ResourceFormat::ASTC_12x10_SFLOAT:
    return "astc-12x10-sfloat";
  case ResourceFormat::ASTC_12x12_SFLOAT:
    return "astc-12x12-sfloat";
  // (Roadmap H8n) BC1-7 block-compressed formats: the same "no fixture
  // support yet, but still needs a name for diagnostics" rationale as the
  // ASTC formats immediately above.
  case ResourceFormat::BC1_RGB_UNORM:
    return "bc1-rgb-unorm";
  case ResourceFormat::BC1_RGB_SRGB:
    return "bc1-rgb-srgb";
  case ResourceFormat::BC1_RGBA_UNORM:
    return "bc1-rgba-unorm";
  case ResourceFormat::BC1_RGBA_SRGB:
    return "bc1-rgba-srgb";
  case ResourceFormat::BC2_UNORM:
    return "bc2-unorm";
  case ResourceFormat::BC2_SRGB:
    return "bc2-srgb";
  case ResourceFormat::BC3_UNORM:
    return "bc3-unorm";
  case ResourceFormat::BC3_SRGB:
    return "bc3-srgb";
  case ResourceFormat::BC4_UNORM:
    return "bc4-unorm";
  case ResourceFormat::BC4_SNORM:
    return "bc4-snorm";
  case ResourceFormat::BC5_UNORM:
    return "bc5-unorm";
  case ResourceFormat::BC5_SNORM:
    return "bc5-snorm";
  case ResourceFormat::BC6H_UFLOAT:
    return "bc6h-ufloat";
  case ResourceFormat::BC6H_SFLOAT:
    return "bc6h-sfloat";
  case ResourceFormat::BC7_UNORM:
    return "bc7-unorm";
  case ResourceFormat::BC7_SRGB:
    return "bc7-srgb";
  // (Roadmap H8j) The 10 `VK_FORMAT_ETC2_*`/`VK_FORMAT_EAC_*` formats:
  // same "no clear-color/texel fixture support for the RGB-only/1A1
  // shapes yet, but still need a name for diagnostics" rationale as the
  // BC formats above (`ETC2_RGB8_UNORM`/`_SRGB`/`ETC2_RGB8A1_UNORM`/
  // `_SRGB`/`ETC2_RGBA8_UNORM`/`_SRGB` have no dedicated
  // `packClearColor`/`unpackColor` case since their sampling-bridge
  // target, `R8G8B8A8_UNORM`(`_SRGB`), already had one since H8n; only
  // `EAC_R11`/`EAC_R11G11`'s own `R16_*`/`R16G16_*` targets needed new
  // cases, added above).
  case ResourceFormat::ETC2_RGB8_UNORM:
    return "etc2-rgb8-unorm";
  case ResourceFormat::ETC2_RGB8_SRGB:
    return "etc2-rgb8-srgb";
  case ResourceFormat::ETC2_RGB8A1_UNORM:
    return "etc2-rgb8a1-unorm";
  case ResourceFormat::ETC2_RGB8A1_SRGB:
    return "etc2-rgb8a1-srgb";
  case ResourceFormat::ETC2_RGBA8_UNORM:
    return "etc2-rgba8-unorm";
  case ResourceFormat::ETC2_RGBA8_SRGB:
    return "etc2-rgba8-srgb";
  case ResourceFormat::EAC_R11_UNORM:
    return "eac-r11-unorm";
  case ResourceFormat::EAC_R11_SNORM:
    return "eac-r11-snorm";
  case ResourceFormat::EAC_R11G11_UNORM:
    return "eac-r11g11-unorm";
  case ResourceFormat::EAC_R11G11_SNORM:
    return "eac-r11g11-snorm";
  }
  llvm_unreachable("unhandled ResourceFormat");
}

/// Reads one texel's worth of bytes (`Info.Components * Info.ComponentBytes`)
/// out of \p Token into \p Out, in the encoding `getFormatInfo` selects for
/// \p Info. Returns an `Error` for a malformed token.
Error decodeTexel(StringRef Token, const FormatInfo &Info,
                  MutableArrayRef<uint8_t> Out) {
  if (Info.IsFloat) {
    SmallVector<StringRef, 4> Components;
    Token.split(Components, ',');
    if (Components.size() != Info.Components)
      return createStringError(inconvertibleErrorCode(),
                               "texel '%s' has %zu component(s), expected %u",
                               Token.str().c_str(), Components.size(),
                               Info.Components);
    for (unsigned I = 0; I != Info.Components; ++I) {
      double Value;
      if (Components[I].getAsDouble(Value))
        return createStringError(inconvertibleErrorCode(),
                                 "'%s' is not a valid floating-point texel "
                                 "component",
                                 Components[I].str().c_str());
      float F = static_cast<float>(Value);
      memcpy(Out.data() + I * Info.ComponentBytes, &F, Info.ComponentBytes);
    }
    return Error::success();
  }

  if (Token.size() != Info.Components * Info.ComponentBytes * 2)
    return createStringError(inconvertibleErrorCode(),
                             "texel '%s' has the wrong number of hex digits "
                             "for its format",
                             Token.str().c_str());
  for (unsigned I = 0; I != Info.Components; ++I) {
    StringRef Chunk =
        Token.substr(I * Info.ComponentBytes * 2, Info.ComponentBytes * 2);
    uint64_t Value;
    if (Chunk.getAsInteger(16, Value))
      return createStringError(inconvertibleErrorCode(),
                               "'%s' is not a valid hexadecimal texel "
                               "component",
                               Chunk.str().c_str());
    memcpy(Out.data() + I * Info.ComponentBytes, &Value, Info.ComponentBytes);
  }
  return Error::success();
}

/// The inverse of `decodeTexel`: prints one texel's raw bytes as a single
/// whitespace-delimited token.
void encodeTexel(raw_ostream &OS, const FormatInfo &Info,
                 ArrayRef<uint8_t> Texel) {
  for (unsigned I = 0; I != Info.Components; ++I) {
    if (I != 0 && Info.IsFloat)
      OS << ',';
    if (Info.IsFloat) {
      float F;
      memcpy(&F, Texel.data() + I * Info.ComponentBytes, Info.ComponentBytes);
      OS << format("%+.4e", static_cast<double>(F));
      continue;
    }
    uint64_t Value = 0;
    memcpy(&Value, Texel.data() + I * Info.ComponentBytes, Info.ComponentBytes);
    OS << format_hex_no_prefix(Value, Info.ComponentBytes * 2);
  }
}

} // namespace

Expected<std::vector<ImageFixture>> parseImageFixtures(StringRef Text) {
  std::vector<ImageFixture> Result;

  SmallVector<StringRef, 32> Lines;
  Text.split(Lines, '\n');

  auto StripComment = [](StringRef Line) {
    size_t Hash = Line.find('#');
    return (Hash == StringRef::npos ? Line : Line.substr(0, Hash)).trim();
  };

  size_t I = 0;
  while (I < Lines.size()) {
    StringRef Line = StripComment(Lines[I++]);
    if (Line.empty())
      continue;

    if (!Line.consume_front("image "))
      return createStringError(inconvertibleErrorCode(),
                               "expected an 'image' header line, got '%s'",
                               Line.str().c_str());

    SmallVector<StringRef, 8> Fields;
    Line.split(Fields, ' ', /*MaxSplit=*/-1, /*KeepEmpty=*/false);
    if (Fields.size() < 3)
      return createStringError(
          inconvertibleErrorCode(),
          "an 'image' header needs a name, extent and format");

    ImageFixture Img;
    Img.Name = Fields[0].str();

    SmallVector<StringRef, 3> Extent;
    Fields[1].split(Extent, 'x');
    if (Extent.size() < 2 || Extent.size() > 3 ||
        Extent[0].getAsInteger(10, Img.Width) ||
        Extent[1].getAsInteger(10, Img.Height))
      return createStringError(inconvertibleErrorCode(),
                               "'%s' is not a valid image extent",
                               Fields[1].str().c_str());
    if (Extent.size() == 3 && Extent[2].getAsInteger(10, Img.Depth))
      return createStringError(inconvertibleErrorCode(),
                               "'%s' is not a valid image extent",
                               Fields[1].str().c_str());

    Expected<ResourceFormat> Format = parseFixtureFormat(Fields[2]);
    if (!Format)
      return Format.takeError();
    Img.Format = *Format;

    for (StringRef Field : ArrayRef(Fields).drop_front(3)) {
      if (Field.consume_front("mip=")) {
        if (Field.getAsInteger(10, Img.Mip))
          return createStringError(inconvertibleErrorCode(),
                                   "'mip=%s' is not a valid mip level",
                                   Field.str().c_str());
      } else if (Field.consume_front("slice=")) {
        if (Field.getAsInteger(10, Img.Slice))
          return createStringError(inconvertibleErrorCode(),
                                   "'slice=%s' is not a valid array slice",
                                   Field.str().c_str());
      } else
        return createStringError(inconvertibleErrorCode(),
                                 "unknown image header field '%s'",
                                 Field.str().c_str());
    }

    Expected<FormatInfo> Info = getFormatInfo(Img.Format);
    if (!Info)
      return Info.takeError();
    uint32_t ElemSize = Info->Components * Info->ComponentBytes;
    Img.Data.assign((size_t)Img.Width * Img.Height * ElemSize, 0);

    for (uint32_t Row = 0; Row != Img.Height; ++Row) {
      if (I >= Lines.size())
        return createStringError(inconvertibleErrorCode(),
                                 "image '%s' is missing row y=%u",
                                 Img.Name.c_str(), Row);
      StringRef RowLine = StripComment(Lines[I++]);
      std::string PrefixStr = ("y=" + Twine(Row) + ":").str();
      if (!RowLine.consume_front(PrefixStr))
        return createStringError(inconvertibleErrorCode(),
                                 "expected 'y=%u:' row, got '%s'", Row,
                                 RowLine.str().c_str());

      SmallVector<StringRef, 16> Tokens;
      RowLine.split(Tokens, ' ', /*MaxSplit=*/-1, /*KeepEmpty=*/false);
      if (Tokens.size() != Img.Width)
        return createStringError(inconvertibleErrorCode(),
                                 "row y=%u of image '%s' has %zu texel(s), "
                                 "expected %u",
                                 Row, Img.Name.c_str(), Tokens.size(),
                                 Img.Width);

      for (uint32_t Col = 0; Col != Img.Width; ++Col) {
        uint8_t *Dest = Img.Data.data() + (Row * Img.Width + Col) * ElemSize;
        if (Error E = decodeTexel(Tokens[Col], *Info,
                                  MutableArrayRef(Dest, ElemSize)))
          return std::move(E);
      }
    }

    Result.push_back(std::move(Img));
  }

  return Result;
}

Error printImageFixture(raw_ostream &OS, const ImageFixture &Image) {
  Expected<FormatInfo> Info = getFormatInfo(Image.Format);
  if (!Info)
    return Info.takeError();
  uint32_t ElemSize = Info->Components * Info->ComponentBytes;
  if (Image.Data.size() != (size_t)Image.Width * Image.Height * ElemSize)
    return createStringError(inconvertibleErrorCode(),
                             "image '%s' data size does not match its "
                             "width/height/format",
                             Image.Name.c_str());

  OS << "image " << Image.Name << ' ' << Image.Width << 'x' << Image.Height;
  if (Image.Depth != 1)
    OS << 'x' << Image.Depth;
  OS << ' ' << formatFixtureName(Image.Format);
  if (Image.Mip != 0)
    OS << " mip=" << Image.Mip;
  if (Image.Slice != 0)
    OS << " slice=" << Image.Slice;
  OS << '\n';

  for (uint32_t Row = 0; Row != Image.Height; ++Row) {
    OS << "  y=" << Row << ':';
    for (uint32_t Col = 0; Col != Image.Width; ++Col) {
      OS << ' ';
      const uint8_t *Texel =
          Image.Data.data() + (Row * Image.Width + Col) * ElemSize;
      encodeTexel(OS, *Info, ArrayRef(Texel, ElemSize));
    }
    OS << '\n';
  }
  return Error::success();
}

} // namespace feme::graphics
