//===- RuntimeABI.h - FeMe CPU target C ABI ---------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file defines the C ABI the FeMe CPU target's compiled shaders and
// their host share. Today that covers the compute-dispatch ABI
// (`FemeDispatchArgs`), roadmap R28's graphics-stage batch ABI
// (`FemeShaderResources`, `FemeStageLayout`, `FemeVertexArgs`, and
// `FemeFragmentArgs`), and roadmap R29's image/sampler descriptors
// (`FemeImageDescriptor`, `FemeSamplerDescriptor`), and roadmap R34's
// control-stage control-point batch ABI (`FemePatchArgs`) and, added after
// R34's initial landing, the patch-constant phase's own single-invocation
// batch ABI (`FemePatchConstantArgs`), the domain/evaluation stage's
// per-domain-point batch ABI (`FemeDomainArgs`), and the geometry stage's
// per-primitive batch ABI (`FemeGeometryArgs`), plus roadmap H6c's mesh and
// task (amplification) stage workgroup-batch ABIs (`FemeMeshArgs`,
// `FemeTaskArgs`), plus the
// descriptor/layout/system-value enumerators that give those structs' fields
// meaning. R29 also folded `FemeShaderResources` into `FemeDispatchArgs` and
// retyped `FemeShaderResources::SamplerHeap`, breaking the ABI on purpose
// (see "Relationship to the compute ABI" in feme/docs/FeMeGraphicsDesign.md):
// an artifact compiled before that change no longer matches this header.
//
// This header is plain C-compatible data only (no functions, no C++ features
// besides `enum class`/namespacing): both feme::cpu's own compiler-side code
// and a host embedding FeMe link against it, and a compiled shader's object
// file refers to these layouts without itself depending on any FeMe library.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TARGET_CPU_RUNTIMEABI_H
#define FEME_TARGET_CPU_RUNTIMEABI_H

#include <cstddef>
#include <cstdint>

namespace feme::cpu {

/// What a `FemeDescriptor` refers to. `None` is the all-zero descriptor's
/// kind -- the state of a heap slot the host never wrote -- and is always
/// treated as out of bounds regardless of any other field, including
/// `FEME_DESCRIPTOR_TRUSTED` (see "Per-descriptor control" in
/// feme/docs/FeMeCPUDesign.md).
enum class ResourceKind : uint32_t {
  None = 0,
  Typed = 1,
  Structured = 2,
  Raw = 3,
  CBuffer = 4,
};

/// The runtime storage format of a typed-buffer descriptor (`Kind::Typed`);
/// meaningless for every other kind. Values are FeMe's own numbering, not
/// DXGI's or Vulkan's -- the importer/translator is responsible for mapping
/// each source format to one of these. See "Descriptor formats" in
/// feme/docs/FeMeCPUDesign.md for which formats the runtime helper library
/// implements a conversion for.
enum class ResourceFormat : uint32_t {
  Unknown = 0,

  // 32-bit-per-component formats: the identity case, no conversion needed.
  R32_FLOAT,
  R32G32_FLOAT,
  R32G32B32_FLOAT,
  R32G32B32A32_FLOAT,
  R32_UINT,
  R32G32_UINT,
  R32G32B32_UINT,
  R32G32B32A32_UINT,
  R32_SINT,
  R32G32_SINT,
  R32G32B32_SINT,
  R32G32B32A32_SINT,

  // Packed/narrow formats needing an explicit scalar conversion helper.
  R8G8B8A8_UNORM,
  R8G8B8A8_SNORM,
  R8G8B8A8_UINT,
  R8G8B8A8_SINT,
  R8G8B8A8_UNORM_SRGB,
  R16G16B16A16_FLOAT,
  R16G16B16A16_UNORM,
  R16G16B16A16_SNORM,
  R16G16B16A16_UINT,
  R16G16B16A16_SINT,
  R11G11B10_FLOAT,
  R10G10B10A2_UNORM,
  R10G10B10A2_UINT,
  B8G8R8A8_UNORM,

  // (Roadmap E5, `VK_KHR_maintenance5`) `VK_FORMAT_A8_UNORM`: a single
  // 8-bit alpha-only component, no color components at all.
  A8_UNORM,
  // (Roadmap E5) `VK_FORMAT_A1B5G5R5_UNORM_PACK16`: the same 1-bit-alpha,
  // 5-bit-per-color-component packing `B5G5R5A1_UNORM` already has, but
  // with alpha moved to the most significant bit instead of the least
  // significant one (legacy D3D/OpenGL "ABGR1555" compatibility).
  A1B5G5R5_UNORM,

  // (Roadmap E19, `VK_EXT_4444_formats`) Two 16-bit-packed, 4-bit-per-
  // component formats -- recognized as a legal `VkFormat` (so an image may
  // be created with one, and copied/blitted like any other recognized
  // format) but not yet backed by a `feme::graphics::packClearColor`/
  // `unpackColor` case, so `isSupportedColorAttachmentFormat` and
  // `formatFeatureFlags`'s sampled-image bits correctly leave both unset
  // (see Format.cpp's `formatFeatureFlags` comment).
  A4R4G4B4_UNORM,
  A4B4G4R4_UNORM,

  // Depth/stencil formats (roadmap R33, "the format expansion the first
  // advertised profile needs"): used only for a `GraphicsPipeline`/
  // `PreparedDraw` depth/stencil attachment, never for a typed buffer.
  D16_UNORM,
  D32_FLOAT,
  D24_UNORM_S8_UINT,
  D32_FLOAT_S8X24_UINT,
  S8_UINT,

  // (Roadmap E20) The 14 LDR-only ASTC block footprints, each with a
  // `_UNORM`/`_SRGB` pair -- see "Block-compressed formats" below for what
  // makes these different from every format above. Ordered by block
  // footprint the same way `VK_FORMAT_ASTC_*` is, smallest (most texels
  // per byte) first.
  ASTC_4x4_UNORM,
  ASTC_4x4_SRGB,
  ASTC_5x4_UNORM,
  ASTC_5x4_SRGB,
  ASTC_5x5_UNORM,
  ASTC_5x5_SRGB,
  ASTC_6x5_UNORM,
  ASTC_6x5_SRGB,
  ASTC_6x6_UNORM,
  ASTC_6x6_SRGB,
  ASTC_8x5_UNORM,
  ASTC_8x5_SRGB,
  ASTC_8x6_UNORM,
  ASTC_8x6_SRGB,
  ASTC_8x8_UNORM,
  ASTC_8x8_SRGB,
  ASTC_10x5_UNORM,
  ASTC_10x5_SRGB,
  ASTC_10x6_UNORM,
  ASTC_10x6_SRGB,
  ASTC_10x8_UNORM,
  ASTC_10x8_SRGB,
  ASTC_10x10_UNORM,
  ASTC_10x10_SRGB,
  ASTC_12x10_UNORM,
  ASTC_12x10_SRGB,
  ASTC_12x12_UNORM,
  ASTC_12x12_SRGB,

  // (Roadmap E21) The 14 HDR-only ASTC block footprints
  // (`VK_FORMAT_ASTC_*_SFLOAT_BLOCK_EXT`, `VK_EXT_texture_compression_
  // astc_hdr`) -- the same 14 footprints as the LDR pairs above, each
  // with a single `_SFLOAT` variant instead of an `_UNORM`/`_SRGB` pair
  // (HDR data has no sRGB curve to apply). Ordered the same
  // smallest-footprint-first way.
  ASTC_4x4_SFLOAT,
  ASTC_5x4_SFLOAT,
  ASTC_5x5_SFLOAT,
  ASTC_6x5_SFLOAT,
  ASTC_6x6_SFLOAT,
  ASTC_8x5_SFLOAT,
  ASTC_8x6_SFLOAT,
  ASTC_8x8_SFLOAT,
  ASTC_10x5_SFLOAT,
  ASTC_10x6_SFLOAT,
  ASTC_10x8_SFLOAT,
  ASTC_10x10_SFLOAT,
  ASTC_12x10_SFLOAT,
  ASTC_12x12_SFLOAT,

  // (Roadmap H7r) A survey of the packed 16-bit formats worth adding
  // beyond `A1B5G5R5_UNORM`/`A4R4G4B4_UNORM`/`A4B4G4R4_UNORM` above (E5/
  // E19): the remaining core-1.0 4-bit- and 5/6-bit-per-component packed
  // formats VK-GL-CTS's own `vktApiImageClearingTests.cpp` "formats worth
  // testing" survey also covers (`clear_color_image`/
  // `clear_color_attachment`) -- needed for real by `dEQP-VK.pipeline.
  // monolithic.multisample.alpha_to_coverage_unused_attachment.*`'s own
  // hard-coded `VK_FORMAT_R5G6B5_UNORM_PACK16` color format. Appended at
  // the very end of this enum, rather than grouped with their siblings
  // above, because `feme/runtime/CPU/FeMeRuntimeCPU.c`'s sampling table
  // switches on this enum's raw ordinal value via hard-coded integer case
  // labels (see that file's own comment) -- inserting anywhere before the
  // existing tail would silently renumber, and so break, every one of
  // those hard-coded cases. Five of these seven (`R4G4B4A4_UNORM`,
  // `R5G6B5_UNORM`/`B5G6R5_UNORM`, `R5G5B5A1_UNORM`/`B5G5R5A1_UNORM`) are
  // not backed by a runtime sampling case (like `A4R4G4B4_UNORM`/
  // `A4B4G4R4_UNORM` above, they are real, `packClearColor`/
  // `unpackColor`-backed color-attachment formats, but not yet sampled
  // formats); `R5G6B5_UNORM`/`B5G6R5_UNORM` have no alpha component at
  // all, unpacking as an implicit, unwritable `1.0`. The remaining two,
  // `B4G4R4A4_UNORM` and `A1R5G5B5_UNORM`, gained a real runtime sampling
  // case (roadmap H8e, CTS-confirmed genuine `SAMPLED_IMAGE_BIT` gaps
  // for `b4g4r4a4_unorm_pack16`/`a1r5g5b5_unorm_pack16`) mirroring
  // `A1B5G5R5_UNORM`'s own precedent above.
  R4G4B4A4_UNORM,
  B4G4R4A4_UNORM,
  R5G6B5_UNORM,
  B5G6R5_UNORM,
  R5G5B5A1_UNORM,
  B5G5R5A1_UNORM,
  A1R5G5B5_UNORM,

  // (Roadmap H19j) The single-channel `R8` mandatory
  // `shaderStorageImageExtendedFormats` formats, split out of H19h's
  // original bundled scope. Also appended at the enum's own tail for the
  // same hard-coded-switch-case reason as the packed 16-bit formats
  // above. Each is the single-component analogue of one of
  // `R8G8B8A8_UNORM`/`_SNORM`/`_UINT`/`_SINT`'s own existing four
  // channels: unpacking pads the missing G/B channels `0.0` and the
  // missing alpha channel `1.0`, mirroring `femeRTUnpackImageTexel`'s own
  // partial-component convention for `R32_FLOAT`/`R32G32_FLOAT` et al.
  R8_UNORM,
  R8_SNORM,
  R8_UINT,
  R8_SINT,

  // (Roadmap H19n) The two-channel `R8G8` mandatory
  // `shaderStorageImageExtendedFormats` formats, split out of H19j's own
  // remaining scope after it narrowed to the single-channel `R8` formats
  // only. Also appended at the enum's own tail for the same hard-coded-
  // switch-case reason as above. Each is the two-component analogue of
  // one of `R8G8B8A8_UNORM`/`_SNORM`/`_UINT`/`_SINT`'s own existing four
  // channels: unpacking pads the missing B channel `0.0` and the missing
  // alpha channel `1.0`, mirroring the single-channel `R8` formats' own
  // partial-component convention above.
  R8G8_UNORM,
  R8G8_SNORM,
  R8G8_UINT,
  R8G8_SINT,

  // (Roadmap H19n) The single-channel `R16` mandatory
  // `shaderStorageImageExtendedFormats` formats, the next slice of H19n's
  // own remaining scope after the two-channel `R8G8` formats above. Also
  // appended at the enum's own tail for the same hard-coded-switch-case
  // reason as above. Each is the single-component analogue of one of
  // `R16G16B16A16_{FLOAT,UNORM,SNORM,UINT,SINT}`'s own existing four
  // channels: unpacking pads the missing G/B channels `0.0` and the
  // missing alpha channel `1.0`, mirroring the single-channel `R8`
  // formats' own partial-component convention above.
  R16_FLOAT,
  R16_UNORM,
  R16_SNORM,
  R16_UINT,
  R16_SINT,

  // (Roadmap H19n) The two-channel `R16G16` mandatory
  // `shaderStorageImageExtendedFormats` formats, the next slice of H19n's
  // own remaining scope after the single-channel `R16` formats above.
  // Also appended at the enum's own tail for the same hard-coded-
  // switch-case reason as above. Each is the two-component analogue of
  // one of `R16G16B16A16_{FLOAT,UNORM,SNORM,UINT,SINT}`'s own existing
  // four channels: unpacking pads the missing B channel `0.0` and the
  // missing alpha channel `1.0`, mirroring the two-channel `R8G8`
  // formats' own partial-component convention above.
  R16G16_FLOAT,
  R16G16_UNORM,
  R16G16_SNORM,
  R16G16_UINT,
  R16G16_SINT,

  // (Roadmap H19o) The final two mandatory `shaderStorageImageExtendedFormats`
  // formats: the signed siblings of `R10G10B10A2_{UNORM,UINT}` above
  // (`VK_FORMAT_A2B10G10R10_{SNORM,SINT}_PACK32`), appended at the enum's
  // own tail for the same hard-coded-switch-case reason as every prior
  // slice. Same MSB-down `A2B10G10R10` bit layout as their unsigned
  // siblings; `_SNORM` reads/writes each field as a signed fixed-point
  // value in `[-1.0, 1.0]`, `_SINT` reads/writes each field as a raw
  // signed integer (bit-for-bit identical storage to `_UINT`, per every
  // prior `_UINT`/`_SINT` pair in this project).
  R10G10B10A2_SNORM,
  R10G10B10A2_SINT,

  // (Roadmap H8n) The 16 `VK_FORMAT_BC*` ("BC1-7"/S3TC+RGTC+BPTC) block
  // footprints -- `BCDecode.h`/`BC7Decode.h`/`BC6HDecode.h` (roadmap
  // H8i/H8l/H8m) each decode one sub-family's own blocks, wired together
  // here. Appended at the enum's own tail for the same hard-coded-
  // switch-case reason as every prior slice above (`FeMeRuntimeCPU.c`'s
  // sampling table switches on this enum's raw ordinal value); unlike
  // the ASTC block footprints above (which sit in their own contiguous
  // range earlier in the enum, added before that hard-coded-switch
  // constraint existed), these cannot be grouped next to them without
  // renumbering every format appended since. Ordered the same way
  // `VK_FORMAT_BC*`'s own numbering is: BC1 (4 formats: opaque/
  // punch-through-alpha RGB, each with a `_UNORM`/`_SRGB` pair), BC2 (2:
  // explicit alpha), BC3 (2: interpolated alpha), BC4 (2: one
  // interpolated channel, `_UNORM`/`_SNORM`), BC5 (2: two interpolated
  // channels), BC6H (2: HDR half-float, `_UFLOAT`/`_SFLOAT`), BC7 (2:
  // the most general 8-bit RGBA mode set).
  BC1_RGB_UNORM,
  BC1_RGB_SRGB,
  BC1_RGBA_UNORM,
  BC1_RGBA_SRGB,
  BC2_UNORM,
  BC2_SRGB,
  BC3_UNORM,
  BC3_SRGB,
  BC4_UNORM,
  BC4_SNORM,
  BC5_UNORM,
  BC5_SNORM,
  BC6H_UFLOAT,
  BC6H_SFLOAT,
  BC7_UNORM,
  BC7_SRGB,

  // (Roadmap H8j) The 10 `VK_FORMAT_ETC2_*`/`VK_FORMAT_EAC_*` block
  // footprints -- `ETC2Decode.h` (roadmap H8c) decodes every one of
  // them, wired together here (`ETC2SamplingBridge.h`/`.cpp`). Appended
  // at the enum's own tail for the same hard-coded-switch-case reason as
  // the BC formats immediately above. Ordered the same way
  // `VK_FORMAT_ETC2_*`/`VK_FORMAT_EAC_*`'s own numbering is: opaque RGB
  // (2: `_UNORM`/`_SRGB`), punchthrough-alpha RGB (2), explicit-alpha
  // RGBA (2), then the two single/dual-channel EAC formats, each with an
  // `_UNORM`/`_SNORM` pair (4).
  ETC2_RGB8_UNORM,
  ETC2_RGB8_SRGB,
  ETC2_RGB8A1_UNORM,
  ETC2_RGB8A1_SRGB,
  ETC2_RGBA8_UNORM,
  ETC2_RGBA8_SRGB,
  EAC_R11_UNORM,
  EAC_R11_SNORM,
  EAC_R11G11_UNORM,
  EAC_R11G11_SNORM,

  // (Roadmap H8q) `VK_FORMAT_E5B9G9R9_UFLOAT_PACK32`: a per-texel (not
  // block-compressed) shared-exponent packed format -- from the LSB up,
  // three independent 9-bit unsigned mantissas (R, G, B) share one 5-bit
  // exponent field at the top of the same 4-byte word, each channel's
  // real value equal to `mantissa * 2^(exponent - 15 - 9)`. Appended at
  // the enum's own tail for the same hard-coded-switch-case reason as the
  // block-compressed formats immediately above (`FeMeRuntimeCPU.c`
  // switches on this enum's raw ordinal value, so a new entry may only
  // ever be appended, never inserted or reordered).
  E5B9G9R9_UFLOAT,

  // (Roadmap H8r) `VK_FORMAT_B8G8R8A8_SRGB`: the sRGB-encoded sibling of
  // `B8G8R8A8_UNORM` above, an entirely unmapped format H8g's own audit
  // found reporting zero `VkFormatFeatureFlags` outright (no
  // `mapVkFormat` case existed for it at all). Byte-for-byte the same
  // B/G/R/A memory order `R8G8B8A8_UNORM_SRGB` has with R and B swapped,
  // needing its own `ResourceFormat` (rather than reusing
  // `R8G8B8A8_UNORM_SRGB`) since the runtime's sRGB decode/encode helpers
  // also swap channel order -- appended at the enum's own tail for the
  // same hard-coded-switch-case reason as `E5B9G9R9_UFLOAT` immediately
  // above.
  B8G8R8A8_UNORM_SRGB,

  // (Roadmap ENV6(e)(1)) `VK_FORMAT_X8_D24_UNORM_PACK32`: the depth-only
  // sibling of `D24_UNORM_S8_UINT`, same 4-byte word with the high byte unused.
  X8_D24_UNORM,
  G8_B8R8_2PLANE_420_UNORM,
  G8_B8_R8_3PLANE_420_UNORM,
  // D3D packed 4:2:2 pixel pairs: one 4-byte block holds two texels that share
  // red and blue. R8G8_B8G8 stores R, G0, B, G1; G8R8_G8B8 stores G0, R, G1, B.
  R8G8_B8G8_UNORM,
  G8R8_G8B8_UNORM,
  // Appended at the tail so existing hard-coded numeric values hold.
};

constexpr bool isYcbcrFormat(ResourceFormat Format) {
  return Format == ResourceFormat::G8_B8R8_2PLANE_420_UNORM ||
         Format == ResourceFormat::G8_B8_R8_3PLANE_420_UNORM;
}

/// Whether \p Format is one of the ASTC block-compressed formats above.
/// Every format before this point in the enum addresses one texel at a
/// time (`formatElementSize` bytes each); a block-compressed format
/// instead packs a whole `blockWidth(Format) x blockHeight(Format)` tile
/// of texels into one fixed-size `bytesPerBlock(Format)` block, so
/// `formatElementSize` (a *texel*'s size) is meaningless for it -- see
/// "Block-compressed formats" in feme/lib/Vulkan/Format.h for the
/// block-aware layout math this distinction feeds.
constexpr bool isASTCFormat(ResourceFormat Format) {
  return Format >= ResourceFormat::ASTC_4x4_UNORM &&
         Format <= ResourceFormat::ASTC_12x12_SFLOAT;
}

/// Whether \p Format is one of the 16 `VK_FORMAT_BC*` formats above
/// (roadmap H8n) -- the `BCDecode.h`/`BC7Decode.h`/`BC6HDecode.h`
/// counterpart to `isASTCFormat` above, split out into its own
/// non-contiguous range (see the enum's own comment for why it cannot
/// share `isASTCFormat`'s single contiguous check).
constexpr bool isBCFormat(ResourceFormat Format) {
  return Format >= ResourceFormat::BC1_RGB_UNORM &&
         Format <= ResourceFormat::BC7_SRGB;
}

/// Whether \p Format is one of the 10 `VK_FORMAT_ETC2_*`/`VK_FORMAT_EAC_*`
/// formats above (roadmap H8j) -- the `ETC2Decode.h`/`ETC2SamplingBridge.h`
/// counterpart to `isBCFormat`/`isASTCFormat` above.
constexpr bool isETC2Format(ResourceFormat Format) {
  return Format >= ResourceFormat::ETC2_RGB8_UNORM &&
         Format <= ResourceFormat::EAC_R11G11_SNORM;
}

/// Whether \p Format is any block-compressed format this ICD recognizes
/// (ASTC, BC, or ETC2/EAC) -- see `isASTCFormat`'s own comment for what
/// makes a block-compressed format's layout different from an ordinary
/// one-texel-at-a-time format.
constexpr bool isBlockCompressedFormat(ResourceFormat Format) {
  return isASTCFormat(Format) || isBCFormat(Format) || isETC2Format(Format);
}

/// Whether \p Format is one of the 28 LDR-only ASTC formats (roadmap E20)
/// rather than one of the 14 HDR-only `_SFLOAT` ones (roadmap E21) --
/// `feme::vulkan::decodeASTCBlock` (ASTCDecode.h) only decodes this half;
/// the HDR half needs `decodeASTCBlockHDR`'s float-producing interface
/// instead (roadmap E22, `ImageOps.cpp`'s `runBlitImage`).
constexpr bool isASTCLdrFormat(ResourceFormat Format) {
  return Format >= ResourceFormat::ASTC_4x4_UNORM &&
         Format <= ResourceFormat::ASTC_12x12_SRGB;
}

/// Whether \p Format is one of the 10 `VK_FORMAT_BC*` formats whose
/// decoded output is 8-bit RGBA (BC1/BC2/BC3/BC7) -- the BC analogue of
/// `isASTCLdrFormat`'s "which half of this block-compressed family
/// decodes to plain RGBA8" distinction. `bcSamplingTarget`
/// (BCSamplingBridge.h) is the general form of this same distinction:
/// every one of the 16 BC formats (not just this RGBA8-shaped half) now
/// decodes into some already-runtime-supported `ResourceFormat` for both
/// sampling (`materializeImageDescriptor`, CommandBuffer.cpp) and
/// blitting (roadmap H8o, `runBlitImage`, ImageOps.cpp) -- this predicate
/// is kept as the general-purpose "is this specific RGBA8-shaped subset"
/// query it always was, directly unit-tested in `FormatTest.cpp`, even
/// though no production call site still gates on it specifically now
/// that H8o widened blit-source support to every BC format.
constexpr bool isBCRGBA8Format(ResourceFormat Format) {
  return (Format >= ResourceFormat::BC1_RGB_UNORM &&
          Format <= ResourceFormat::BC3_SRGB) ||
         (Format >= ResourceFormat::BC7_UNORM &&
          Format <= ResourceFormat::BC7_SRGB);
}

/// Whether \p Format is one of the unsigned- or signed-integer color-
/// attachment formats roadmap H8p (the original 7) and H8s (12 more,
/// found by a real CTS re-run against feme's own ICD) add real
/// fragment-output write support for (`R8G8B8A8_{UINT,SINT}`,
/// `R10G10B10A2_UINT`, `R16_{UINT,SINT}`, `R16G16_{UINT,SINT}`,
/// `R8_{UINT,SINT}`, `R8G8_{UINT,SINT}`, `R16G16B16A16_{UINT,SINT}`,
/// `R32G32B32A32_{UINT,SINT}`, `R32_{UINT,SINT}`, `R32G32_{UINT,SINT}`), a
/// real `deqp-vk`-confirmed `COLOR_ATTACHMENT_BIT` gap H8e found but did
/// not fix (`Executor.cpp`'s `executeDraws` used to hard-reject any
/// non-`Float` fragment output outright, regardless of the target
/// attachment's own format). Not a contiguous enum range (see
/// `isBCFormat`'s own comment on why some predicates cannot be), so this
/// is an explicit switch like `feme::vulkan::isVertexBufferFormatSupported`
/// (Format.cpp). None of these formats supports
/// `VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT` -- blending is only
/// defined for a non-integer numeric format, matching every other
/// `isSupportedColorAttachmentFormat` (RenderPass.cpp) format's own
/// implicit blend eligibility today.
constexpr bool isIntegerColorAttachmentFormat(ResourceFormat Format) {
  switch (Format) {
  case ResourceFormat::R8G8B8A8_UINT:
  case ResourceFormat::R8G8B8A8_SINT:
  case ResourceFormat::R10G10B10A2_UINT:
  case ResourceFormat::R16_UINT:
  case ResourceFormat::R16_SINT:
  case ResourceFormat::R16G16_UINT:
  case ResourceFormat::R16G16_SINT:
  // (Roadmap H8s) The 12 further integer color-attachment formats a real
  // CTS re-run against feme's own ICD found still missing
  // `COLOR_ATTACHMENT_BIT`: each already has a real `packClearColor`/
  // `unpackColor` case (`ImageFixture.cpp`, used already by the
  // vertex-fetch/texel-buffer/storage-image paths), and
  // `readFragmentColorInt`/`expectedColorComponentType` (`Executor.cpp`)
  // are already generic over any integer-typed output's width/signedness,
  // so this predicate (plus `isUnsignedIntegerColorAttachmentFormat`
  // below and `RenderPass.cpp`'s `isSupportedColorAttachmentFormat`) is
  // a complete fix with no other code changes needed.
  case ResourceFormat::R8_UINT:
  case ResourceFormat::R8_SINT:
  case ResourceFormat::R8G8_UINT:
  case ResourceFormat::R8G8_SINT:
  case ResourceFormat::R16G16B16A16_UINT:
  case ResourceFormat::R16G16B16A16_SINT:
  case ResourceFormat::R32G32B32A32_UINT:
  case ResourceFormat::R32G32B32A32_SINT:
  case ResourceFormat::R32_UINT:
  case ResourceFormat::R32_SINT:
  case ResourceFormat::R32G32_UINT:
  case ResourceFormat::R32G32_SINT:
  case ResourceFormat::R32G32B32_UINT:
  case ResourceFormat::R32G32B32_SINT:
    return true;
  default:
    return false;
  }
}

/// The unsigned-integer half of `isIntegerColorAttachmentFormat`'s own
/// formats above -- `false` for every signed-integer half and every
/// non-integer format, distinguishing which of `SignatureComponentType::
/// UInt`/`SInt` a real fragment output must use for a given integer color
/// attachment (`Executor.cpp`'s own `expectedColorComponentType`).
constexpr bool isUnsignedIntegerColorAttachmentFormat(ResourceFormat Format) {
  switch (Format) {
  case ResourceFormat::R8G8B8A8_UINT:
  case ResourceFormat::R10G10B10A2_UINT:
  case ResourceFormat::R16_UINT:
  case ResourceFormat::R16G16_UINT:
  case ResourceFormat::R8_UINT:
  case ResourceFormat::R8G8_UINT:
  case ResourceFormat::R16G16B16A16_UINT:
  case ResourceFormat::R32G32B32A32_UINT:
  case ResourceFormat::R32_UINT:
  case ResourceFormat::R32G32_UINT:
  case ResourceFormat::R32G32B32_UINT:
    return true;
  default:
    return false;
  }
}

/// Whether \p Format's own texel storage is an integer type (`_UINT`/
/// `_SINT`), independent of whether it also happens to support
/// `COLOR_ATTACHMENT_BIT` -- a strict superset of
/// `isIntegerColorAttachmentFormat`'s own list above, additionally
/// covering `R10G10B10A2_SINT` (roadmap
/// L251: a genuine attachment clear only ever targets an
/// attachment-capable format already covered by
/// `isIntegerColorAttachmentFormat`, but `vkCmdClearColorImage` clears an
/// arbitrary image regardless of attachment support, and a real CTS run
/// found `unpackClearColorValue`, `ImageOps.cpp`, misreading
/// `R10G10B10A2_SINT`'s own `VkClearColorValue::int32` payload as
/// `float32` bits by mistakenly reusing the attachment-scoped predicate
/// for that decision -- `A2B10G10R10_SINT_PACK32` has no
/// `COLOR_ATTACHMENT_BIT`/`INPUT_ATTACHMENT_BIT` feature bits on this
/// device at all, so it was never going to be in
/// `isIntegerColorAttachmentFormat`'s own list, but it is still a real
/// integer-typed image any transfer command may legally clear/copy).
/// Named separately from, not merged into,
/// `isIntegerColorAttachmentFormat` itself, since that predicate's own
/// callers (`Executor.cpp`, `Pipeline.h`, `RenderPass.cpp`) all
/// specifically need "attachment-capable AND integer", not just
/// "integer" -- widening it in place would silently change their own
/// meaning too.
constexpr bool isIntegerResourceFormat(ResourceFormat Format) {
  switch (Format) {
  case ResourceFormat::R10G10B10A2_SINT:
  case ResourceFormat::R32G32B32_UINT:
  case ResourceFormat::R32G32B32_SINT:
    return true;
  default:
    return isIntegerColorAttachmentFormat(Format);
  }
}

/// The unsigned-integer half of `isIntegerResourceFormat`'s own formats
/// above, the same broader-than-attachment-capable relationship
/// `isIntegerResourceFormat` itself has to
/// `isIntegerColorAttachmentFormat`. `R10G10B10A2_SINT` is signed (so
/// stays out of this list, same as its
/// `isUnsignedIntegerColorAttachmentFormat` sibling above already
/// excludes it). `R32G32B32_{UINT,SINT}` joined the attachment lists for
/// Direct3D render targets; Vulkan never admits them as attachments.
constexpr bool isUnsignedIntegerResourceFormat(ResourceFormat Format) {
  switch (Format) {
  case ResourceFormat::R32G32B32_UINT:
    return true;
  default:
    return isUnsignedIntegerColorAttachmentFormat(Format);
  }
}

/// Bits of `FemeDescriptor::Flags`.
enum FemeDescriptorFlagBits : uint32_t {
  /// Set if the descriptor is a UAV (read-write); clear for an SRV
  /// (read-only). Constant buffers are always read-only regardless of this
  /// bit.
  FEME_DESCRIPTOR_UAV = 1u << 0,

  /// Set if the descriptor is a rasterizer-ordered view. Not meaningful for
  /// the CPU target's compute-only v1 (see "Limitations" in
  /// feme/docs/FeMeCPUDesign.md) but reserved so the bit layout does not
  /// change when graphics support arrives.
  FEME_DESCRIPTOR_ROV = 1u << 1,

  /// Set if `Counter` is non-null, i.e. this is an append/consume/counter
  /// UAV.
  FEME_DESCRIPTOR_HAS_COUNTER = 1u << 2,

  /// A host assertion that accesses through this descriptor never go out
  /// of bounds, skipping the per-access offset check the linked runtime
  /// helper would otherwise perform (see "Per-descriptor control" in
  /// feme/docs/FeMeCPUDesign.md). Setting this on a descriptor whose
  /// resource the shader then over-reads is undefined behaviour: a host
  /// memory access, possibly a wild one. Nothing in FeMe sets this bit;
  /// only a host may, and only when it can prove the shader cannot exceed
  /// `SizeInBytes`. Ignored when `Kind == ResourceKind::None`.
  FEME_DESCRIPTOR_TRUSTED = 1u << 3,
  /// Clamp narrow integer typed-buffer stores to the destination range,
  /// as required by Direct3D. Clear preserves the existing truncating mode.
  FEME_DESCRIPTOR_SATURATE_INTEGER_STORES = 1u << 4,
};

/// Optional executed-access validation. Flags bit 0 selects counter storage.
/// A nonzero validation result must be recorded by RecordFailure. Metadata,
/// out-of-bounds and inactive accesses do not invoke either callback.
/// Counter operations on non-null UAVs validate even if counter storage is
/// missing; null UAVs without counter storage remain no-ops.
/// Callbacks and context must remain alive for every borrowed dispatch.
struct FemeResourceAccessGuard {
  int32_t (*Validate)(void *Context, uint64_t Offset, uint64_t Size,
                      uint32_t Flags);
  void (*RecordFailure)(void *Context, int32_t Result);
  void *Context;
};

/// Opt-in image-read extension. Access must be the first member so ordinary
/// validation retains its ABI. Read copies exactly Size packed texel bytes
/// after successful validation; a failure is reported through RecordFailure.
/// Writes, metadata queries and inactive/out-of-bounds reads do not call Read.
struct FemeImageReadAccessGuard {
  FemeResourceAccessGuard Access;
  int32_t (*Read)(void *Context, uint64_t Offset, uint64_t Size, void *Output);
};

/// Live tile residency of a reserved (tiled) resource view, consulted only by
/// accesses whose shader reads the residency status. A tile is mapped when
/// the pointer-sized value at `Tiles + Tile * TileStride` is non-null.
/// Images index `Subresources` by `(FirstLayer + Layer) * MipStride +
/// FirstMip + Level`; each entry holds a uint64 first tile at offset 0 and
/// uint32 tile counts across X and Y at offsets 8 and 12. Tile extents are
/// in view texels. Buffers use tile `(FirstByte >> 16) + (Offset >> 16)`.
/// The owner keeps both arrays alive and current for every dispatch.
struct FemeTileResidency {
  const void *Tiles;
  const void *Subresources;
  uint64_t TileCount;
  uint64_t FirstByte;
  uint32_t TileStride;
  uint32_t SubresourceStride;
  uint32_t SubresourceCount;
  uint32_t MipStride;
  uint32_t FirstMip;
  uint32_t FirstLayer;
  uint32_t TileWidth;
  uint32_t TileHeight;
  uint32_t TileDepth;
};

/// One descriptor: the unit the resource and sampler heaps are arrays of.
/// Layout is part of the CPU target ABI -- see "Descriptor heaps" in
/// feme/docs/FeMeCPUDesign.md. A descriptor the host has not written is
/// zero-filled (`Kind = ResourceKind::None`, `SizeInBytes = 0`), which the
/// bounds-checking rules turn into "reads zero, writes ignored" rather than
/// undefined behaviour.
struct FemeDescriptor {
  /// Base pointer to the resource's storage, or null for `Kind::None`.
  void *Data;
  /// Total size of the storage `Data` points to, in bytes; used for bounds
  /// checking (see "Bounds checking" in feme/docs/FeMeCPUDesign.md).
  uint64_t SizeInBytes;
  /// Element stride in bytes, for structured/typed buffers. Unused (and
  /// conventionally zero) for raw buffers and constant buffers.
  uint32_t Stride;
  /// The storage format, for typed buffers (`ResourceFormat`); unused for
  /// every other `Kind`.
  uint32_t Format;
  /// What this descriptor refers to (`ResourceKind`).
  uint32_t Kind;
  /// `FemeDescriptorFlagBits` bitmask.
  uint32_t Flags;
  /// Base pointer to this resource's associated counter, for an
  /// append/consume/counter UAV (see `FEME_DESCRIPTOR_HAS_COUNTER`);
  /// null otherwise.
  void *Counter;
  /// Typed-buffer load component mapping, encoded by packImageSwizzle.
  /// Zero preserves identity; stores and non-typed accesses ignore it.
  uint32_t Swizzle;
  /// Null preserves ordinary buffer access. Non-null guards must have both
  /// callbacks, with failure reporting owned by the invoking frontend.
  const FemeResourceAccessGuard *AccessGuard = nullptr;
  /// Null reports every access fully mapped.
  const FemeTileResidency *Residency = nullptr;
};

/// The dimensionality of a `FemeImageDescriptor`, mirroring the DXIL/SPIR-V
/// resource-dimension space (see `feme::dxsa::ResourceDimension`) minus the
/// buffer case, which stays a `FemeDescriptor`.
enum class ImageDimension : uint32_t {
  Texture1D = 0,
  Texture1DArray = 1,
  Texture2D = 2,
  Texture2DArray = 3,
  Texture2DMS = 4,
  Texture2DMSArray = 5,
  Texture3D = 6,
  TextureCube = 7,
  TextureCubeArray = 8,
};

/// Bits of `FemeImageDescriptor::Flags`.
enum FemeImageDescriptorFlagBits : uint32_t {
  /// Set if the image may be sampled (an SRV-like texture view).
  FEME_IMAGE_SAMPLED = 1u << 0,
  /// Set if the image may be read/written by address (a UAV-like storage
  /// image). `FEME_IMAGE_SAMPLED` and `FEME_IMAGE_STORAGE` are not mutually
  /// exclusive: a source API may expose the same allocation both ways.
  FEME_IMAGE_STORAGE = 1u << 1,
  /// Set if the image is a depth/stencil format used as a depth attachment
  /// or depth-comparison sampling source.
  FEME_IMAGE_DEPTH = 1u << 2,
  /// Apply component mapping to addressed loads (Direct3D SRVs). Ordinary
  /// storage-image reads retain their unmapped Vulkan semantics.
  FEME_IMAGE_LOAD_SWIZZLE = 1u << 3,
  /// Saturate narrow integer stores for Direct3D UAVs. Without this opt-in,
  /// storage-image conversion retains its Vulkan truncation behavior.
  FEME_IMAGE_SATURATE_INTEGER_STORES = 1u << 4,
  /// Keep format-default missing channels on active out-of-bounds loads.
  /// Direct3D typed UAVs and SRVs use this; Vulkan retains zeros.
  FEME_IMAGE_OOB_FORMAT_DEFAULTS = 1u << 5,
  /// Quantize RGBA8 UNORM border colors to match Direct3D WARP sampling.
  /// Clear retains the existing Vulkan border-color behavior.
  FEME_IMAGE_D3D_BORDER_CONVERSION = 1u << 6,
  /// Read packed texels through FemeImageReadAccessGuard instead of Data.
  /// AccessGuard must point to its Access member. Clear preserves the existing
  /// descriptor and three-field guard ABI, including ordinary direct reads.
  FEME_IMAGE_READ_CALLBACK = 1u << 7,
  /// A multisampled image whose samples all sit at the pixel center
  /// (Direct3D's center pattern): its sample positions read as (0, 0).
  FEME_IMAGE_CENTER_SAMPLES = 1u << 8,
};

/// The high 16 bits of `FemeImageDescriptor::Flags` hold the view's minimum
/// sampled LOD (Direct3D's ResourceMinLODClamp) as unsigned 8.8 fixed point.
/// Zero preserves unclamped mip selection.
constexpr uint32_t FemeImageMinLodClampShift = 16;

/// One subresource's byte layout within a `FemeImageDescriptor::Data`
/// allocation: the base offset of mip level 0 of one array layer, plus the
/// strides needed to address any row, slice (3D depth or array layer), or
/// sample within it. Entries are dense by mip level, i.e.
/// `FemeImageDescriptor::MipLayouts[Level]` describes mip `Level` of every
/// array layer (array layers share one `SlicePitch`-derived stride, so no
/// separate per-layer entry is needed).
struct FemeImageSubresourceLayout {
  /// Byte offset of row 0, slice 0, sample 0 of this mip level within
  /// `FemeImageDescriptor::Data`.
  uint64_t Offset;
  /// Byte distance between two vertically adjacent rows.
  uint64_t RowPitch;
  /// Byte distance between two adjacent slices (a 3D image's depth slices,
  /// or an array image's layers) at this mip level.
  uint64_t SlicePitch;
  /// Byte distance between two adjacent samples of one texel, or 0 for a
  /// single-sample image.
  uint64_t SampleStride;
};

/// One output channel's swizzle source for `FemeImageDescriptor::Swizzle`
/// below, mirroring `VkComponentSwizzle` numerically (`Identity == 0`,
/// like `VK_COMPONENT_SWIZZLE_IDENTITY`) so that a zero-filled/unwritten
/// descriptor -- the same "reads as empty/default" idiom every other
/// `FemeImageDescriptor` field already follows (see this struct's own
/// comment) -- reads as an identity swizzle on every channel, not an
/// all-red one. The CPU runtime resolves `Identity` to the concrete
/// per-channel source itself (R's identity is `R`, G's is `G`, etc. --
/// see `femeRTApplyImageSwizzle`, FeMeRuntimeCPU.c) rather than requiring
/// it pre-resolved.
enum class ImageComponentSwizzle : uint32_t {
  Identity = 0,
  Zero = 1,
  One = 2,
  R = 3,
  G = 4,
  B = 5,
  A = 6,
};

/// Packs four `ImageComponentSwizzle` values -- one per output channel, in
/// R/G/B/A order -- into one `FemeImageDescriptor::Swizzle` word, one byte
/// per channel.
constexpr uint32_t packImageSwizzle(ImageComponentSwizzle R,
                                    ImageComponentSwizzle G,
                                    ImageComponentSwizzle B,
                                    ImageComponentSwizzle A) {
  return static_cast<uint32_t>(R) | (static_cast<uint32_t>(G) << 8) |
         (static_cast<uint32_t>(B) << 16) | (static_cast<uint32_t>(A) << 24);
}

/// One image descriptor: the unit the image heap is an array of. Images do
/// not fit `FemeDescriptor`'s buffer-oriented shape (see "Separate
/// descriptor kinds" in feme/docs/FeMeGraphicsDesign.md), so they get their
/// own descriptor type with an explicit per-mip layout table rather than a
/// single stride. A descriptor the host has not written is zero-filled
/// (`Data = nullptr`, every count 0), which reads as an empty image with no
/// valid subresource.
struct FemeImageDescriptor {
  /// Base pointer to the image's storage, or null if unwritten. With
  /// FEME_IMAGE_READ_CALLBACK, reads use this only as a non-null identity.
  void *Data;
  /// Total storage size, or the logical byte extent for callback reads.
  uint64_t SizeInBytes;
  /// The image's dimensionality (`ImageDimension`).
  uint32_t Dimension;
  /// The storage format (`ResourceFormat`).
  uint32_t Format;
  /// Extent in texels at mip level 0. `Height`/`Depth` are 1 for dimensions
  /// that do not use them.
  uint32_t Width;
  uint32_t Height;
  uint32_t Depth;
  /// Number of mip levels, and therefore the number of entries in
  /// `MipLayouts`.
  uint32_t MipLevels;
  /// Number of array layers, or 1 for a non-array image.
  uint32_t ArrayLayers;
  /// Number of plane sub-images (e.g. separate luma/chroma planes for a
  /// planar format), or 1 for a single-plane format.
  uint32_t PlaneCount;
  /// Number of samples per texel, or 1 for a non-multisampled image.
  uint32_t SampleCount;
  /// `FemeImageDescriptorFlagBits` bitmask.
  uint32_t Flags;
  /// Dense by mip level: `MipLayouts[Level]` describes level `Level`.
  const FemeImageSubresourceLayout *MipLayouts;
  /// Number of entries in `MipLayouts`; always equal to `MipLevels` for a
  /// valid descriptor.
  uint32_t MipLayoutCount;
  /// (Roadmap L125(d)) The image view's component swizzle, packed via
  /// `packImageSwizzle` (see `ImageComponentSwizzle`'s own comment for why
  /// `Identity` is `0`, not pre-resolved). Applied to a synthesized border
  /// color
  /// (`SamplerAddressMode::ClampToBorder` resolving out of range) the same
  /// way it would be to an in-bounds texel fetch, mirroring core Vulkan's
  /// own border-color "conversion to RGBA" rule (see
  /// `femeRTFetchTexel2D`/`femeRTFetchTexel3D`, FeMeRuntimeCPU.c). An
  /// in-bounds sampled texel fetch also applies it. Addressed loads apply
  /// it only with FEME_IMAGE_LOAD_SWIZZLE; ordinary storage reads ignore it.
  /// Taken from this struct's own former
  /// `Reserved[3]` headroom (now `Reserved[2]`).
  uint32_t Swizzle;
  /// (Roadmap L125(w)) Overrides the component mask
  /// `femeRTExpandBorderColorForFormat`/`femeRTExpandBorderColorForFormatI32`
  /// would otherwise derive from `Format` alone -- `0` (the default for
  /// every uncompressed image) means "no override, derive from `Format`
  /// as before". Needed because a block-compressed format whose original
  /// channel count is narrower than 4 (e.g. `BC1_RGB`/`BC6H`/
  /// `ETC2_RGB8`'s opaque RGB, or `BC4`/`EAC_R11`'s single channel) still
  /// decodes, host-side, into a wider uncompressed storage format for
  /// texel-fetch convenience (e.g. `R8G8B8A8_UNORM`) -- so `Format` alone
  /// can no longer tell a border-color fallback which components the
  /// *original* format actually stored. Taken from this struct's own
  /// former `Reserved[2]` headroom (now `Reserved[1]`).
  /// Also preserves original channels for FEME_IMAGE_OOB_FORMAT_DEFAULTS.
  uint32_t BorderComponentMask;
  /// Storage-coordinate origin for a single-mip 3D storage view. Dimensions
  /// still report the full mip depth; accesses cannot leave that depth.
  /// Zero preserves ordinary image addressing. Uses former Reserved[1].
  uint32_t FirstDepthSlice;
  /// Optional executed texel-access validation; metadata queries ignore it.
  /// FEME_IMAGE_READ_CALLBACK selects the FemeImageReadAccessGuard extension.
  const FemeResourceAccessGuard *AccessGuard = nullptr;
  /// Null reports every access fully mapped.
  const FemeTileResidency *Residency = nullptr;
};

/// The minification/magnification/mip filter a `FemeSamplerDescriptor`
/// applies, mirroring Vulkan's `VkFilter`/`VkSamplerMipmapMode` and Direct3D's
/// filter enumerations without depending on either.
enum class SamplerFilter : uint32_t {
  Nearest = 0,
  Linear = 1,
};

/// The addressing mode a `FemeSamplerDescriptor` applies to one texture
/// coordinate axis outside `[0, 1)`.
enum class SamplerAddressMode : uint32_t {
  Repeat = 0,
  MirroredRepeat = 1,
  ClampToEdge = 2,
  ClampToBorder = 3,
  MirrorClampToEdge = 4,
};

/// The comparison function a depth-comparison sampler applies, mirroring
/// `FemeDescriptor`'s sibling concept for depth-comparison sampling
/// (`SamplerCompareEnable` in `FemeSamplerDescriptor::Flags` gates whether
/// this field is meaningful).
enum class SamplerCompareFunc : uint32_t {
  Never = 0,
  Less = 1,
  Equal = 2,
  LessEqual = 3,
  Greater = 4,
  NotEqual = 5,
  GreaterEqual = 6,
  Always = 7,
};

/// How a multi-sample or anisotropic footprint's texel values are combined
/// into one filtered result.
enum class SamplerReductionMode : uint32_t {
  WeightedAverage = 0,
  Min = 1,
  Max = 2,
};

/// Bits of `FemeSamplerDescriptor::Flags`.
enum FemeSamplerDescriptorFlagBits : uint32_t {
  /// Set if `CompareFunc` is used to produce a comparison result rather
  /// than a filtered value (depth-comparison sampling).
  FEME_SAMPLER_COMPARE_ENABLE = 1u << 0,
  /// Set if anisotropic filtering is enabled, in which case `MaxAnisotropy`
  /// bounds the sample count; clear to use `MinFilter`/`MagFilter` only.
  FEME_SAMPLER_ANISOTROPY_ENABLE = 1u << 1,
  /// Set if `VkSamplerCreateInfo::unnormalizedCoordinates` was `VK_TRUE`:
  /// the shader-supplied `U`/`V` coordinates are already in `[0, extent)`
  /// texel space (level 0 only -- the Vulkan spec forbids mipmapping,
  /// anisotropy, and any derivative-based implicit LOD alongside this bit)
  /// rather than the usual normalized `[0, 1)` range, and must be divided
  /// by the level-0 extent before any addressing-mode/filtering math that
  /// assumes a normalized input (roadmap L125(w)).
  FEME_SAMPLER_UNNORMALIZED_COORDINATES = 1u << 2,
  /// Set if `BorderColor` holds the raw bits of an integer border color
  /// (D3D12_SAMPLER_FLAG_UINT_BORDER_COLOR): integer-sampled images use the
  /// bits unconverted, and float-sampled images reinterpret them as floats.
  FEME_SAMPLER_INTEGER_BORDER_COLOR = 1u << 3,
};

/// One sampler descriptor: the unit the sampler heap is an array of. Unlike
/// `FemeImageDescriptor`, a sampler owns no host storage -- it is pure
/// filtering/addressing state, always valid regardless of whether the host
/// wrote it (the zero value is `Nearest`/`Repeat` filtering with no
/// comparison or anisotropy, a legal if unhelpful sampler).
struct FemeSamplerDescriptor {
  /// Minification filter (`SamplerFilter`).
  uint32_t MinFilter;
  /// Magnification filter (`SamplerFilter`).
  uint32_t MagFilter;
  /// Mip-level filter (`SamplerFilter`).
  uint32_t MipFilter;
  /// Per-axis addressing modes (`SamplerAddressMode`).
  uint32_t AddressU;
  uint32_t AddressV;
  uint32_t AddressW;
  /// Bias applied to the computed level of detail before clamping.
  float LodBias;
  /// Clamp bounds for the computed level of detail.
  float MinLod;
  float MaxLod;
  /// Comparison function (`SamplerCompareFunc`), meaningful only when
  /// `FEME_SAMPLER_COMPARE_ENABLE` is set.
  uint32_t CompareFunc;
  /// Border color for `SamplerAddressMode::ClampToBorder`, RGBA order.
  float BorderColor[4];
  /// Maximum anisotropy, meaningful only when
  /// `FEME_SAMPLER_ANISOTROPY_ENABLE` is set.
  float MaxAnisotropy;
  /// How a multi-texel footprint reduces to one value (`SamplerReductionMode`).
  uint32_t ReductionMode;
  /// `FemeSamplerDescriptorFlagBits` bitmask.
  uint32_t Flags;
  /// ABI headroom for later sampler-descriptor extensions.
  uint32_t Reserved[3];
};

/// The version written to `FemeVertexArgs::AbiVersion` and
/// `FemeFragmentArgs::AbiVersion`. A host and compiled stage must agree on it
/// before interpreting any graphics-stage batch ABI struct in this header.
constexpr uint32_t StageArgsAbiVersion = 1;

/// The scalar type one `FemeStageElement` stores.
enum class StageLayoutScalarKind : uint32_t {
  Invalid = 0,
  Float = 1,
  SInt = 2,
  UInt = 3,
  Bool = 4,
};

/// The system value a stage-layout element names, mirroring
/// `feme::SignatureSystemValue` without depending on that C++ reflection model.
/// `None` means an ordinary user varying whose bytes live in the stage-storage
/// block `FemeVertexArgs::Inputs`/`Outputs` or `FemeFragmentArgs::Inputs`/
/// `Outputs` point to.
enum class StageLayoutSystemValue : uint32_t {
  None = 0,
  Position = 1,
  ClipDistance = 2,
  CullDistance = 3,
  VertexID = 4,
  InstanceID = 5,
  BaseVertex = 6,
  BaseInstance = 7,
  DrawID = 8,
  PrimitiveID = 9,
  IsFrontFace = 10,
  SampleIndex = 11,
  Coverage = 12,
  IsHelperLane = 13,
  Depth = 14,
  StencilRef = 15,
  RenderTargetArrayIndex = 16,
  ViewportArrayIndex = 17,
  /// The output control point index a hull/control-stage invocation is
  /// computing (roadmap R34's continuation): `feme::cpu::HullWrapperPass`'s
  /// own per-invocation loop index, matching `SignatureSystemValue::
  /// OutputControlPointID`.
  OutputControlPointID = 18,
  /// The tessellator-generated domain coordinate a domain/evaluation-stage
  /// invocation is evaluating, matching `SignatureSystemValue::
  /// DomainLocation`. Sourced from `FemeDomainInvocation::DomainLocation`
  /// rather than from a stage-storage block, so an element carrying this
  /// system value has no meaningful strides or data offset.
  DomainLocation = 19,
  /// (Roadmap H2) `gl_ViewIndex`: the current multiview render-pass
  /// instance view, matching `SignatureSystemValue::ViewIndex`. Sourced
  /// from `FemeVertexInvocation::ViewIndex`/`FemeFragmentInvocation::
  /// ViewIndex`, the same value for every invocation of one draw.
  ViewIndex = 20,
};

/// The interpolation mode recorded for one stage-layout element, mirroring
/// `feme::SignatureInterpolationMode`.
enum class StageLayoutInterpolationMode : uint32_t {
  Flat = 0,
  Perspective = 1,
  PerspectiveCentroid = 2,
  PerspectiveSample = 3,
  NoPerspective = 4,
  NoPerspectiveCentroid = 5,
  NoPerspectiveSample = 6,
};

/// The frequency recorded for one stage-layout element, mirroring
/// `feme::SignatureFrequency`.
enum class StageLayoutFrequency : uint32_t {
  PerVertex = 0,
  PerPrimitive = 1,
  PerPatch = 2,
  PerSample = 3,
};

/// Bits of `FemeStageElement::Flags`.
enum FemeStageElementFlagBits : uint32_t {
  /// Set if `SystemValue != StageLayoutSystemValue::None`. Convenience only;
  /// the two fields must agree.
  FEME_STAGE_ELEMENT_SYSTEM_VALUE = 1u << 0,
};

/// One entry of a stage layout: the byte-addressing recipe for one signature
/// element's structure-of-arrays storage, or the metadata identifying which
/// system value a wrapper should source directly from its invocation record.
/// `Elements` are dense by `ElementID`: `FemeStageLayout::Elements[ElementID]`
/// is the entry the compiled shader expects when it issues
/// `feme.stage.input.load`/`output.store` for that ID.
struct FemeStageElement {
  /// The stable signature element ID this entry describes.
  uint32_t ElementID;
  /// The scalar type stored at this element's addresses
  /// (`StageLayoutScalarKind`).
  uint32_t ScalarKind;
  /// The scalar bit width (8, 16, 32, or 64) stored at this element's
  /// addresses.
  uint32_t BitWidth;
  /// The first declared register component of this element.
  uint32_t FirstComponent;
  /// The number of contiguous declared components starting at
  /// `FirstComponent`.
  uint32_t ComponentCount;
  /// The number of rows this element spans.
  uint32_t RowCount;
  /// How a fragment input is interpolated (`StageLayoutInterpolationMode`).
  uint32_t Interpolation;
  /// How often this element varies (`StageLayoutFrequency`).
  uint32_t Frequency;
  /// Which system value this element names (`StageLayoutSystemValue`), or
  /// `None` for ordinary stage-storage-backed data.
  uint32_t SystemValue;
  /// The byte distance between successive invocations inside one row/component
  /// array. For tightly-packed stage storage this is the scalar size in bytes.
  uint32_t InvocationStride;
  /// The byte distance between adjacent declared components of one row.
  uint32_t ComponentStride;
  /// The byte distance between adjacent rows.
  uint32_t RowStride;
  /// Byte offset of row 0, component `FirstComponent`, invocation 0 within the
  /// stage-storage block `Inputs`/`Outputs` points to. Ignored for system
  /// values, which the wrapper sources from its invocation record instead.
  uint64_t DataOffset;
  /// `FemeStageElementFlagBits` bitmask.
  uint32_t Flags;
  /// ABI headroom for later per-element layout metadata.
  uint32_t Reserved[3];
};

/// One immutable stage layout: the dense `ElementID` -> `FemeStageElement`
/// table a compiled vertex or fragment wrapper uses to interpret the raw
/// `Inputs`/`Outputs` byte blocks it receives.
struct FemeStageLayout {
  /// Dense `ElementID` -> `FemeStageElement` table. Null only when
  /// `ElementCount == 0`.
  const FemeStageElement *Elements;
  /// Number of entries in `Elements`.
  uint32_t ElementCount;
  /// ABI headroom for later whole-layout metadata.
  uint32_t Reserved[7];
};

/// One reflected bound range's actual class-specific physical heap extent.
struct FemeBoundResourceRange {
  uint32_t HeapBase;
  uint32_t DescriptorCount;
};

/// The resources any compiled stage may read: the descriptor heaps and root
/// constants shared by compute, vertex, and fragment stages -- and, since
/// roadmap R29, by `FemeDispatchArgs` too (see "Relationship to the compute
/// ABI" in feme/docs/FeMeGraphicsDesign.md), so there is exactly one
/// resource-binding contract for every stage rather than a compute-only
/// duplicate.
struct FemeShaderResources {
  /// The resource descriptor heap: `ResourceDescriptorHeap[i]` indexes this
  /// array.
  const FemeDescriptor *ResourceHeap;
  /// Number of descriptors in `ResourceHeap`.
  uint32_t ResourceHeapCount;
  /// The image descriptor heap.
  const FemeImageDescriptor *ImageHeap;
  /// Number of descriptors in `ImageHeap`.
  uint32_t ImageHeapCount;
  /// The sampler descriptor heap.
  const FemeSamplerDescriptor *SamplerHeap;
  /// Number of descriptors in `SamplerHeap`.
  uint32_t SamplerHeapCount;
  /// The root constant block, or null if the shader declares none.
  const void *RootConstants;
  /// Size of the root constant block in bytes.
  uint32_t RootConstantSize;
  /// (roadmap F8a) The subpass-input heap: `feme.stage.subpass.load`'s
  /// `attachment_index` operand selects a slot here directly (not through
  /// `feme::cpu::BoundResourceNormalizationPass`'s heap-base/range-size
  /// scheme -- every slot is one currently-bound render-target attachment,
  /// resolved by the CPU executor from `feme::vulkan::GraphicsState`'s
  /// `ColorAttachmentInputIndices`/`DepthInputAttachmentIndex`/
  /// `StencilInputAttachmentIndex` for every draw, not from `VkDescriptorSet`
  /// state -- see "Render passes and dynamic rendering" in
  /// feme/docs/FeMeVulkanDesign.md).
  const FemeImageDescriptor *SubpassInputHeap;
  /// Number of descriptors in `SubpassInputHeap`.
  uint32_t SubpassInputHeapCount;
  /// One entry per reflected bound range when a graphics stage enables
  /// feme.cpu.unbounded_bindings, else null. Compute stages use
  /// `FemeDispatchArgs::BoundRanges` instead. These fields take the two
  /// pointer-sized slots once reserved here, so the byte size is unchanged.
  const FemeBoundResourceRange *BoundRanges;
  uint32_t BoundRangeCount;
};

/// One vertex-stage invocation record. The compiled wrapper uses these fields
/// for system-value `feme.stage.input.load`s; user attributes are read from the
/// separate structure-of-arrays `Inputs` block using `InputLayout`.
struct FemeVertexInvocation {
  /// Shader-visible vertex ID.
  uint32_t VertexID;
  /// Shader-visible instance ID.
  uint32_t InstanceID;
  /// Shader-visible base-vertex offset.
  int32_t BaseVertex;
  /// Shader-visible base-instance offset.
  uint32_t BaseInstance;
  /// Shader-visible draw ID.
  uint32_t DrawID;
  /// (Roadmap H2) `gl_ViewIndex`: the current multiview render-pass
  /// instance view, or 0 for a non-multiview draw. The same value for
  /// every invocation of one draw (see `feme::graphics::PreparedDraw::
  /// ViewIndex`).
  uint32_t ViewIndex;
  /// ABI headroom for later vertex-stage invocation metadata.
  uint32_t Reserved[2];
};

/// One fragment-stage quad record. Lane bits `0..3` in `LiveMask` and
/// `SideEffectMask` correspond to quad lanes `(0,0)`, `(1,0)`, `(0,1)`, and
/// `(1,1)` respectively.
struct FemeFragmentInvocation {
  /// `SV_Position`/`FragCoord`-style position values per lane, laid out as
  /// `Position[Lane][Component]` with four components per lane.
  float Position[4][4];
  /// Primitive ID per lane.
  uint32_t PrimitiveID[4];
  /// Sample index per lane.
  uint32_t SampleIndex[4];
  /// Coverage mask per lane: the whole-pixel sample-coverage bitmask,
  /// narrowed to a single live bit for the current pass whenever
  /// per-sample shading is active (matching `gl_SampleMaskIn`/
  /// `SV_Coverage`'s own per-sample-shaded semantics). `FullCoverage`
  /// below carries the *un*-narrowed whole-pixel mask for the one
  /// consumer that must never see that narrowing.
  uint32_t Coverage[4];
  /// (Roadmap ENV6(b)(2)(a)) This quad's whole-pixel sample-coverage
  /// bitmask per lane, identical to `Coverage` above except *never*
  /// narrowed to a single bit under per-sample shading. A true
  /// coverage-weighted `InterpolateAtCentroid` must average every
  /// sample actually covered by this pixel's primitive, not just
  /// whichever one sample the current per-sample-shading pass happens to
  /// be processing -- per the GLSL/SPIR-V spec, a `centroid`/
  /// `interpolateAtCentroid` evaluation point must stay fixed across
  /// every sample within one pixel even under per-sample shading,
  /// mirroring `Executor.cpp`'s own push-model `centroid`-qualified
  /// varying path (see that file's own `CentroidB0/1/2` comment), which
  /// this field exists so the pull-model `interpolateAtCentroid()`
  /// builtin can agree with bit-for-bit
  /// (`centroid_interpolation_consistency` checks for exactly that
  /// agreement).
  uint32_t FullCoverage[4];
  /// Front-face flag per lane: 0 for back-facing, 1 for front-facing.
  uint32_t IsFrontFace[4];
  /// (Roadmap H3a) `gl_ViewportIndex` read back as a fragment-shader input:
  /// the viewport index the rasterizer resolved for each lane's primitive,
  /// one value per lane (not per quad, unlike `ViewIndex` below) since a
  /// 2x2 quad can straddle a primitive boundary where neighboring
  /// primitives resolved different viewport indices at a silhouette edge.
  uint32_t ViewportIndex[4];
  /// (Roadmap H73) `gl_Layer`/`SV_RenderTargetArrayIndex` read back as a
  /// fragment-shader input: the attachment layer the rasterizer resolved
  /// for each lane's primitive (`ScreenTriangle::TargetLayer`), one value
  /// per lane, mirroring `ViewportIndex` above for the identical reason --
  /// a 2x2 quad can straddle a primitive boundary where neighboring
  /// primitives resolved different layers at a silhouette edge.
  uint32_t RenderTargetArrayIndex[4];
  /// (Roadmap H2) `gl_ViewIndex`: the current multiview render-pass
  /// instance view, or 0 for a non-multiview draw. One value per quad
  /// (not per lane), matching `FemeVertexInvocation::ViewIndex`'s own
  /// "same value for every invocation of one draw" rule.
  uint32_t ViewIndex;
  /// (Roadmap L114) `gl_SamplePosition` read back as a fragment-shader
  /// input: the current pass's own sample offset within its pixel
  /// (`SamplePosition[Lane][0]` = x, `[1]` = y, both in `[0, 1)`),
  /// mirroring `Position` above -- one value per lane since a 2x2 quad's
  /// lanes may be shading different samples' worth of coverage in the
  /// same pass, matching `Position.xy`'s own per-lane, per-`PassSample`
  /// shift (`Executor.cpp`'s per-sample-pass loop).
  float SamplePosition[4][2];
  /// (Roadmap L280) `gl_PointCoord` read back as a fragment-shader input:
  /// this quad's own per-lane `(s, t)` location within its point sprite
  /// (`PointCoord[Lane][0]` = s, `[1]` = t, both in `[0, 1]`), already
  /// barycentric-interpolated from `emitPointQuad`'s per-corner values by
  /// `Executor.cpp` before this struct is populated -- unlike
  /// `SamplePosition` above (one fixed value per pass, not per lane's own
  /// screen position), this is a genuinely per-fragment interpolated
  /// value, mirroring `Position` above's own per-lane shape.
  float PointCoord[4][2];
  /// Lanes participating in execution, including helper lanes.
  uint32_t LiveMask;
  /// Lanes allowed to perform side effects.
  uint32_t SideEffectMask;
  /// Direct3D's `SV_InnerCoverage` under conservative rasterization: bit
  /// `Lane` is set when that lane's pixel lies entirely inside its
  /// primitive.
  uint32_t InnerCoverageMask;
  /// ABI headroom for later fragment-stage invocation metadata. Was
  /// `Reserved[4]` before roadmap H73 and `InnerCoverageMask` each consumed
  /// one slot.
  uint32_t Reserved[2];
};

/// One fragment-stage quad's post-shader status. Color/depth/stencil/coverage
/// outputs themselves live in the separate `Outputs` stage-storage block; this
/// record carries only the final execution masks output merge needs.
struct FemeFragmentResult {
  /// Lanes still live when the shader returned.
  uint32_t LiveMask;
  /// Lanes still permitted to perform side effects when the shader returned.
  uint32_t SideEffectMask;
  /// ABI headroom for later fragment result metadata.
  uint32_t Reserved[6];
};

/// (Roadmap L115(b)) One fragment-stage quad's own primitive geometry, the
/// data pull-model interpolation (`InterpolateAt{Centroid,Sample,Offset}`)
/// needs to recompute an ordinary varying's barycentric weights at a
/// caller-chosen point instead of `Executor.cpp`'s own fixed shading
/// location. Mirrors `Executor.cpp`'s internal `ScreenTriangle`'s own
/// `Pos`/`InvW` fields exactly, since pull-model interpolation is the
/// identical barycentric math `Executor.cpp` already does for ordinary
/// push-model varyings, just evaluated at a caller-chosen point rather
/// than a fixed one.
struct FemeFragmentPrimitive {
  /// Screen-space `{x, y}` position of each of this quad's primitive's 3
  /// vertices (mirrors `ScreenTriangle::Pos`).
  float VertexPositionXY[3][2];
  /// Reciprocal clip-space `w` of each of the same 3 vertices (mirrors
  /// `ScreenTriangle::InvW`), needed for perspective-correct
  /// interpolation.
  float VertexInvW[3];
};

struct FemeRayContext;

/// The single argument a compiled vertex-stage entry point takes:
///
/// \code
///   void feme_cpu_entry_<name>(const FemeVertexArgs *Args);
/// \endcode
struct FemeVertexArgs {
  /// `StageArgsAbiVersion`.
  uint32_t AbiVersion;
  /// Number of invocation records in `Invocations`, and therefore the number of
  /// structure-of-arrays slots in `Inputs` and `Outputs`.
  uint32_t InvocationCount;
  /// Reserved 32-bit fields to keep pointer fields naturally aligned and leave
  /// room for later scalar metadata.
  uint32_t Reserved32[2];
  /// Resource/root-constant block shared by every stage.
  const FemeShaderResources *Resources;
  /// Layout describing `Inputs`.
  const FemeStageLayout *InputLayout;
  /// Structure-of-arrays input storage for user attributes and any other
  /// non-system-value inputs.
  const void *Inputs;
  /// Layout describing `Outputs`.
  const FemeStageLayout *OutputLayout;
  /// Structure-of-arrays output storage for this batch.
  void *Outputs;
  /// Per-invocation system-value records.
  const FemeVertexInvocation *Invocations;
  /// The context inline ray queries call into (see FemeRayContext), or null
  /// if the draw provides none. Consumes one former reserved slot.
  const FemeRayContext *RayContext;
  /// ABI headroom for later vertex-batch metadata.
  void *Reserved[3];
};

/// Invocation slots per quad in `FemeFragmentArgs::VertexInputs`, and the
/// first slot holding the original (pre-clip) primitive's vertices.
constexpr uint32_t FragmentVertexSlotsPerQuad = 6;
constexpr uint32_t FragmentOriginalVertexSlot = 3;

/// The single argument a compiled fragment-stage entry point takes:
///
/// \code
///   void feme_cpu_entry_<name>(const FemeFragmentArgs *Args);
/// \endcode
struct FemeFragmentArgs {
  /// `StageArgsAbiVersion`.
  uint32_t AbiVersion;
  /// Number of quad records in `Invocations` and `Results`. `Inputs` and
  /// `Outputs` hold `4 * QuadCount` invocation slots.
  uint32_t QuadCount;
  /// Reserved 32-bit fields to keep pointer fields naturally aligned and leave
  /// room for later scalar metadata.
  uint32_t Reserved32[2];
  /// Resource/root-constant block shared by every stage.
  const FemeShaderResources *Resources;
  /// Layout describing `Inputs`.
  const FemeStageLayout *InputLayout;
  /// Structure-of-arrays input storage for user varyings and any other
  /// non-system-value inputs.
  const void *Inputs;
  /// Layout describing `Outputs`.
  const FemeStageLayout *OutputLayout;
  /// Structure-of-arrays output storage for this batch.
  void *Outputs;
  /// Per-quad invocation records. Quad lane order is fixed at
  /// `(0,0),(1,0),(0,1),(1,1)`.
  const FemeFragmentInvocation *Invocations;
  /// Per-quad final masks written by the fragment wrapper.
  FemeFragmentResult *Results;
  /// (Roadmap L115(b)) Per-quad primitive geometry (`FemeFragmentPrimitive`)
  /// `InterpolateAt{Centroid,Sample,Offset}` need to recompute an ordinary
  /// varying's barycentric weights at a caller-chosen point, rather than
  /// reading back the single value `Inputs` already carries at this quad's
  /// own fixed shading location. Null when the fragment stage never calls
  /// one of those (the common case, and every fragment stage compiled
  /// before this roadmap item), since nothing below reads it then. Taken
  /// from this struct's own former `Reserved[4]` (now `Reserved[1]`).
  const FemeFragmentPrimitive *Primitives;
  /// (Roadmap L115(b)) Structure-of-arrays storage for each covered
  /// primitive's own vertices' raw (pre-interpolation) input values, with
  /// `FragmentVertexSlotsPerQuad` (6) invocation slots per quad: slots 0-2
  /// are the rasterized (post-clip, orientation-normalized) triangle's
  /// vertices, used by pull-model interpolation; slots 3-5
  /// (`FragmentOriginalVertexSlot + v`, W4 slice 2) are the original
  /// pre-clip primitive's vertices in assembly order, read by
  /// `GetAttributeAtVertex(v)`. Addressed with `VertexInputLayout` below,
  /// *not* `InputLayout`
  /// above: `feme::graphics::buildStageStorage` bakes each element's own
  /// `ComponentStride`/`RowStride` directly from the invocation count it
  /// is called with (`QuadCount * 6` here vs. `Inputs`'s own
  /// `QuadCount * 4`), so the two storage blocks' layouts are only
  /// identical in which `ElementID`s exist, never in their byte strides --
  /// reusing `InputLayout` to address this block silently computed the
  /// wrong byte offset for every non-zero `Component`/invocation index
  /// (confirmed against a real `dEQP-VK.draw.renderpass.
  /// linear_interpolation.*` failure: only interpolated component 0 ever
  /// read back correctly, matching `RelComponent == 0` making the wrong
  /// stride's multiplication a no-op). Null under the same condition as
  /// `Primitives`.
  const void *VertexInputs;
  /// (Roadmap L115(b) follow-up) Layout describing `VertexInputs` above --
  /// see that field's own comment for why this must be a distinct table
  /// from `InputLayout`, built from the same signature but against
  /// `VertexInputs`'s own `QuadCount * 6` invocation count. Null under the
  /// same condition as `Primitives`/`VertexInputs`.
  const FemeStageLayout *VertexInputLayout;
  /// (Roadmap L115(b)) Fixed per-sample offsets within a pixel (`{x, y}`
  /// pairs, mirroring `Executor.cpp`'s own `samplePositions` table exactly
  /// -- roadmap R33's "fixed sample locations" determinism requirement)
  /// `InterpolateAtSample` resolves its own runtime sample-index operand
  /// against; unlike `Executor.cpp`'s own use of this table, no count is
  /// threaded through here -- an out-of-range sample index is the calling
  /// shader's own undefined behavior, matching real hardware, not a
  /// condition this ABI defends against. Null under the same condition as
  /// `Primitives`. The table holds four pixels of 16 samples each -- pixel
  /// `(x & 1) + (y & 1) * 2` of a repeating 2x2 grid -- then two more
  /// entries; see `FemeFragmentSampleTableSize`.
  const float *SamplePositions;
  /// The context inline ray queries call into (see FemeRayContext), or null
  /// if the draw provides none.
  const FemeRayContext *RayContext;
};

/// Entries in `FemeFragmentArgs::SamplePositions`: 4 pixels x 16 samples,
/// then the `FemeFragmentSampleRuleEntry` entry, whose x is nonzero for
/// Direct3D's centroid rule and whose y holds the bits of the enabled sample
/// mask, then the `FemeFragmentSampleCountEntry` entry, whose x is the
/// targets' sample count.
inline constexpr unsigned FemeFragmentSampleRuleEntry = 4 * 16;
inline constexpr unsigned FemeFragmentSampleCountEntry = 4 * 16 + 1;
inline constexpr unsigned FemeFragmentSampleTableSize = 4 * 16 + 2;

/// The single argument a compiled control (hull) stage's control-point entry
/// point takes:
///
/// \code
///   void feme_cpu_entry_<name>(const FemePatchArgs *Args);
/// \endcode
///
/// Roadmap R34's continuation: `feme::cpu::HullWrapperPass` batches the
/// control-point phase of a hull shader -- one invocation per output control
/// point, addressed by `StageLayoutSystemValue::OutputControlPointID` -- the
/// same structure-of-arrays shape `FemeVertexArgs` uses for a vertex batch,
/// with `OutputControlPointCount` invocations rather than an explicit
/// per-invocation record array (a control point's identity *is* its index;
/// unlike a vertex, it has no independent system values of its own). The
/// patch-constant phase (reading the completed `OutputPatch` this phase
/// produces, and writing tessellation factors and patch constants) is
/// `FemePatchConstantArgs` below, added after R34's initial landing -- see
/// PatchConstantWrapper.cpp's file comment for its own scope, including its
/// `InputPatch` parameter support (a further follow-up).
struct FemePatchArgs {
  /// `StageArgsAbiVersion`.
  uint32_t AbiVersion;
  /// Number of output control points this batch computes, and therefore the
  /// number of structure-of-arrays slots in `Outputs`.
  uint32_t OutputControlPointCount;
  /// Number of input control points in the original patch. This may differ
  /// from `OutputControlPointCount`.
  uint32_t InputPatchControlPointCount;
  /// (Roadmap L82) This patch's `SV_PrimitiveID`/`gl_PrimitiveID`: the index
  /// of this patch within the draw call, uniform across every control point
  /// in the batch. Unlike a per-control-point attribute, this is not
  /// storage-backed at all -- `feme::graphics::buildStageStorage` never
  /// allocates a slot for a `SignatureSystemValue::PrimitiveID` input (it has
  /// no vertex-stage-forwarded data to occupy), so the control-point phase's
  /// wrapper must read it from here rather than from `Inputs`.
  uint32_t PrimitiveID;
  /// (Roadmap L109) `gl_ViewIndex`: the current multiview render-pass
  /// instance view, or 0 for a non-multiview draw, uniform across every
  /// control point in the batch -- exactly like `PrimitiveID` above, and
  /// for the identical reason: `feme::graphics::buildStageStorage` never
  /// allocates a storage slot for it either, so the control-point phase's
  /// wrapper reads it from here rather than from `Inputs`. Mirrors
  /// `FemeVertexInvocation::ViewIndex`'s own "same value for every
  /// invocation of one draw" rule. Taken from this struct's own former
  /// `Reserved[4]` headroom (now `Reserved[3]`, with one slot's worth of
  /// space split between this field and the `Reserved32` padding field
  /// below it) rather than growing the struct, keeping `AbiVersion`
  /// unchanged.
  uint32_t ViewIndex;
  /// ABI headroom kept solely to hold the following pointer fields at
  /// their natural 8-byte alignment now that `ViewIndex` above makes five
  /// consecutive `uint32_t` fields -- ordinary C struct layout would insert
  /// this same padding implicitly, but the hand-written LLVM struct type
  /// `getPatchArgsType` (StageArgsLayout.h) build must spell it out.
  uint32_t Reserved32;
  /// Resource/root-constant block shared by every stage.
  const FemeShaderResources *Resources;
  /// Layout describing `Inputs`.
  const FemeStageLayout *InputLayout;
  /// Structure-of-arrays input storage for the input control points' user
  /// attributes, addressed the same way `Outputs` is: this milestone's
  /// wrapper only supports a control point reading its own input control
  /// point's attributes (see HullWrapper.cpp), so callers with an unequal
  /// input/output control point count still provide one input slot per
  /// *output* control point (duplicating shared input data across output
  /// slots if the source patch has fewer inputs than outputs).
  const void *Inputs;
  /// Layout describing `Outputs`.
  const FemeStageLayout *OutputLayout;
  /// Structure-of-arrays output storage for this batch's control points.
  void *Outputs;
  /// The context inline ray queries call into (see FemeRayContext), or null
  /// if the draw provides none. Consumes one former reserved slot.
  const FemeRayContext *RayContext;
  /// ABI headroom for later patch-batch metadata. Was `Reserved[4]` before
  /// roadmap L109 donated one slot's worth of space to `ViewIndex`/
  /// `Reserved32` above.
  void *Reserved[2];
};

/// The single argument a compiled patch-constant entry point takes:
///
/// \code
///   void feme_cpu_entry_<name>(const FemePatchConstantArgs *Args);
/// \endcode
///
/// Added after roadmap R34's initial landing, closing its "patch-constant
/// function" open item: exactly one invocation computes a whole patch's
/// tessellation factors and patch constants, reading the completed
/// `OutputPatch` `feme::cpu::HullWrapperPass`'s control-point phase produced
/// -- so `Inputs`/`InputLayout` here match `FemePatchArgs::Outputs`/
/// `OutputLayout`'s own shape and are addressed the same way, except that
/// this phase's `feme.stage.input.load` control-point-index operand may
/// legally name *any* control point in `[0, OutputControlPointCount)`, not
/// only the invoking lane's own (there is only one invocation, and it alone
/// computes every tessellation factor and patch constant, typically by
/// reading more than one control point to do so -- e.g. an edge factor from
/// two adjacent corners' positions).
///
/// `InputPatch`/`InputPatchLayout`/`InputPatchControlPointCount`, added in a
/// further follow-up, close that milestone's own "InputPatch parameter"
/// deferral: a patch-constant function may also declare an `InputPatch<T,
/// M>` parameter naming the *original*, pre-control-stage input control
/// points (a hull shader's own input, not its output) -- a second, distinct
/// structure-of-arrays block from `Inputs`, addressed the same way but with
/// its own control-point count (`M` need not equal `OutputControlPointCount`
/// any more than a hull shader's own input/output control point counts need
/// to agree). `SignatureElement::FromInputPatch` on a `SignatureDirection::
/// Input` element is what tells `feme::cpu::PatchConstantWrapperPass` which
/// of the two blocks a given `feme.stage.input.load` addresses -- see
/// PatchConstantWrapper.cpp's file comment for this milestone's scope and
/// what remains.
struct FemePatchConstantArgs {
  /// `StageArgsAbiVersion`.
  uint32_t AbiVersion;
  /// Number of output control points in `Inputs`, bounding the
  /// control-point-index operand a `feme.stage.input.load` reading the
  /// completed `OutputPatch` in this phase may legally use.
  uint32_t OutputControlPointCount;
  /// Number of input control points in `InputPatch`, bounding the
  /// control-point-index operand a `feme.stage.input.load` reading the
  /// original `InputPatch` (`SignatureElement::FromInputPatch`) may legally
  /// use. Zero if the patch-constant function declares no `InputPatch`
  /// parameter.
  uint32_t InputPatchControlPointCount;
  /// (Roadmap L82) This patch's `SV_PrimitiveID`/`gl_PrimitiveID`, mirroring
  /// `FemePatchArgs::PrimitiveID`'s own comment: a patch-constant function
  /// declaring its own `SV_PrimitiveID` parameter (independent of any
  /// control-point-phase read of the same builtin, which a barrier-based
  /// split's cross-barrier capture already forwards on its own -- see
  /// `SignatureElement::CapturedSelfIndex`) reads it from here rather than
  /// from `Inputs`.
  uint32_t PrimitiveID;
  /// (Roadmap L109) `gl_ViewIndex`, mirroring `FemePatchArgs::ViewIndex`'s
  /// own comment: a patch-constant function reading `gl_ViewIndex` (a real
  /// GLSL tessellation-control shader's own barrier-based split can
  /// duplicate a control-point-phase `gl_ViewIndex` read into both halves,
  /// per `splitBarrierlessTessellationControlEntry`) reads it from here
  /// rather than from `Inputs`. Taken from this struct's own former
  /// `Reserved[2]` headroom (now `Reserved[1]`, with `Reserved32` below
  /// restoring the following pointer fields' natural alignment), keeping
  /// this struct's total size unchanged.
  uint32_t ViewIndex;
  /// ABI headroom kept solely for the following pointer fields' natural
  /// 8-byte alignment, mirroring `FemePatchArgs::Reserved32`'s own reason.
  uint32_t Reserved32;
  /// Resource/root-constant block shared by every stage.
  const FemeShaderResources *Resources;
  /// Layout describing `Inputs`.
  const FemeStageLayout *InputLayout;
  /// Structure-of-arrays storage for the completed output control points'
  /// attributes, one slot per control point (matching `FemePatchArgs::
  /// Outputs`'s own layout).
  const void *Inputs;
  /// Layout describing `InputPatch`. Null if the patch-constant function
  /// declares no `InputPatch` parameter.
  const FemeStageLayout *InputPatchLayout;
  /// Structure-of-arrays storage for the original, pre-control-stage input
  /// control points' attributes, one slot per input control point. Null if
  /// the patch-constant function declares no `InputPatch` parameter.
  const void *InputPatch;
  /// Layout describing `Outputs`: this phase's `SignatureDirection::
  /// PatchOutput` elements (tessellation factors and patch constants).
  const FemeStageLayout *OutputLayout;
  /// Per-patch scalar storage for this invocation's tessellation-factor and
  /// patch-constant writes. Unlike `Inputs`, this is not structure-of-arrays
  /// over a control-point count: there is exactly one patch's worth of
  /// storage, addressed by row/component alone.
  void *Outputs;
  /// Layout describing `PerVertexOutputs` (roadmap L339): a genuine
  /// per-control-point (non-`patch`) output this phase's body writes --
  /// e.g. GLSL's `cross_invocation_per_vertex` shape, where a single
  /// `barrier()`-delimited region of an otherwise-ordinary tessellation-
  /// control entry point writes one per-vertex varying before the barrier
  /// and a *second* per-vertex varying after it, reading a sibling
  /// invocation's own pre-barrier value back (legal: by the time this
  /// phase runs, every invocation's pre-barrier output is already fully
  /// materialized in `Inputs`/`InputPatch`, see this struct's own `Inputs`
  /// comment). Unlike `Outputs` above (`SignatureDirection::PatchOutput`,
  /// uniform for the whole patch), this block is structure-of-arrays over
  /// `OutputControlPointCount` control points, exactly like `FemePatchArgs::
  /// Outputs` -- see `PatchConstantWrapper.cpp`'s `buildWrapper`, which
  /// re-invokes this phase's compiled body once per control point (rather
  /// than the single, lane-0-only call every other patch-constant-only
  /// shape still gets) whenever the signature declares any such element.
  /// Null if the patch-constant function writes no genuine per-vertex
  /// output.
  const FemeStageLayout *PerVertexOutputLayout;
  /// Structure-of-arrays storage for `PerVertexOutputLayout`'s elements,
  /// one slot per output control point. Null under the same condition as
  /// `PerVertexOutputLayout`.
  void *PerVertexOutputs;
  /// The context inline ray queries call into (see FemeRayContext), or null
  /// if the draw provides none.
  const FemeRayContext *RayContext;
};

/// One domain/evaluation-stage invocation record: the tessellator-generated
/// domain coordinate this invocation evaluates the patch at. The compiled
/// wrapper reads `SignatureSystemValue::DomainLocation` from here rather
/// than from a stage-storage block, exactly as `FemeVertexInvocation` serves
/// a vertex batch's own system values.
struct FemeDomainInvocation {
  /// The (u, v, w) domain coordinate `feme::graphics::tessellate` generated
  /// (Tessellator.h). An isoline/quad domain uses the first two components
  /// and leaves the third zero; a triangle domain uses all three as a
  /// barycentric coordinate.
  float DomainLocation[3];
  /// (Roadmap L81) This patch's `SV_PrimitiveID`/`gl_PrimitiveID`: the
  /// index of the patch this domain point belongs to within the draw,
  /// uniform across every point `feme::graphics::tessellate` generates for
  /// one patch. Mirrors `FemePatchArgs::PrimitiveID`'s own reasoning: a
  /// real DXC/SPIR-V compile decorates a domain-stage `SV_PrimitiveID`
  /// read `Patch` (uniform per patch), which `feme::classifySPIRVElement`
  /// would otherwise mistake for patch-constant-forwarded data (the same
  /// mistake roadmap L80 fixed for the hull stage's own `SV_PrimitiveID`
  /// read) -- it is instead a plain, pipeline-supplied scalar with no
  /// producer to link against, carried here alongside `DomainLocation`
  /// since both are per-invocation record fields this stage's compiled
  /// wrapper already reads directly, with no stage-storage indirection.
  uint32_t PrimitiveID;
  /// (Roadmap L109) `gl_ViewIndex`: the current multiview render-pass
  /// instance view, or 0 for a non-multiview draw, uniform across every
  /// domain point in the batch -- unlike `PrimitiveID` above, a real
  /// DXC/SPIR-V compile never decorates a domain-stage `gl_ViewIndex` read
  /// `Patch`, so `classifySPIRVElement`'s existing `DomainLocation`/
  /// `PatchVertices`/`PrimitiveID` special-case needed `ViewIndex` added
  /// alongside them only for symmetry with the other two invocation-record
  /// fields, not because it would otherwise be misclassified. Mirrors
  /// `FemeVertexInvocation::ViewIndex`'s own "same value for every
  /// invocation of one draw" rule. Taken from this struct's own former
  /// `Reserved[4]` headroom (now `Reserved[3]`), keeping this struct's
  /// total size unchanged.
  uint32_t ViewIndex;
  /// ABI headroom for later domain-stage invocation metadata. Was
  /// `Reserved[4]` before roadmap L109 donated one slot to `ViewIndex`
  /// above.
  uint32_t Reserved[3];
};

/// The single argument a compiled domain/evaluation entry point takes:
///
/// \code
///   void feme_cpu_entry_<name>(const FemeDomainArgs *Args);
/// \endcode
///
/// Roadmap R34's continuation, closing its "domain wrapper" open item: one
/// invocation per tessellator-generated domain point, batched over
/// `DomainPointCount` the way `FemeVertexArgs` batches vertices, evaluating
/// the completed patch the hull stage produced. Three input sources meet
/// here, which is what distinguishes this ABI from every earlier stage's:
///
///  - `Inputs`/`InputLayout`: the completed `OutputPatch` control points,
///    the same structure-of-arrays block `FemePatchArgs::Outputs` /
///    `FemePatchConstantArgs::Inputs` describe, and readable at *any*
///    control-point index in `[0, OutputControlPointCount)` -- evaluating a
///    patch means blending its control points, not reading just one.
///  - `PatchConstants`/`PatchConstantLayout`: the per-patch tessellation
///    factors and patch constants `FemePatchConstantArgs::Outputs` received,
///    read through this stage's `SignatureDirection::PatchInput` elements.
///    Per-patch, not per-invocation: addressed by row/component alone.
///  - `Invocations`: this batch's domain coordinates.
///
/// `Outputs`/`OutputLayout` are then ordinary per-vertex outputs, addressed
/// per invocation exactly like a vertex batch's -- a domain shader's result
/// is a vertex, and the rasterizer consumes it as one.
struct FemeDomainArgs {
  /// `StageArgsAbiVersion`.
  uint32_t AbiVersion;
  /// Number of domain points this batch evaluates: the number of records in
  /// `Invocations`, and of structure-of-arrays slots in `Outputs`.
  uint32_t DomainPointCount;
  /// Number of control points in `Inputs`, bounding the control-point-index
  /// operand a `feme.stage.input.load` reading the completed patch may
  /// legally use.
  uint32_t OutputControlPointCount;
  /// Reserved 32-bit field to keep pointer fields naturally aligned and
  /// leave room for later scalar metadata.
  uint32_t Reserved32;
  /// Resource/root-constant block shared by every stage.
  const FemeShaderResources *Resources;
  /// Layout describing `Inputs`.
  const FemeStageLayout *InputLayout;
  /// Structure-of-arrays storage for the completed patch's control points,
  /// one slot per control point.
  const void *Inputs;
  /// Layout describing `PatchConstants`: this stage's
  /// `SignatureDirection::PatchInput` elements. Null if the domain shader
  /// reads no patch constant or tessellation factor.
  const FemeStageLayout *PatchConstantLayout;
  /// Per-patch storage for the tessellation factors and patch constants the
  /// hull shader's patch-constant phase wrote, addressed by row/component
  /// alone. Null if the domain shader reads none.
  const void *PatchConstants;
  /// Layout describing `Outputs`.
  const FemeStageLayout *OutputLayout;
  /// Structure-of-arrays output storage for this batch's evaluated vertices.
  void *Outputs;
  /// Per-invocation domain-coordinate records.
  const FemeDomainInvocation *Invocations;
  /// The context inline ray queries call into (see FemeRayContext), or null
  /// if the draw provides none. Consumes one former reserved slot.
  const FemeRayContext *RayContext;
  /// ABI headroom for later domain-batch metadata.
  void *Reserved[1];
};

/// One geometry-stage invocation's own system value: which assembled input
/// primitive it processes. Mirrors `FemeDomainInvocation`'s role of holding
/// per-invocation system-value data separate from stage storage.
struct FemeGeometryInvocation {
  /// `SV_PrimitiveID`: this invocation's input primitive index within the
  /// draw (`StageLayoutSystemValue::PrimitiveID`), not necessarily the same
  /// as its index within this batch.
  uint32_t PrimitiveID;
  /// `gl_InvocationID`/`SignatureSystemValue::InvocationID` (roadmap
  /// H5d-a): which of this primitive's `GeometryState::Invocations`
  /// invocations this record is, in `[0, Invocations)`. Always 0 for a
  /// shader declaring `layout(invocations = 1)` (or none at all, SPIR-V's
  /// own default). Distinct invocations of the same primitive share the
  /// same `PrimitiveID` but repeat that primitive's own `Inputs` slots
  /// (see `FemeGeometryArgs::PrimitiveCount`'s own comment).
  uint32_t InvocationID;
  /// (Roadmap H51/L109) `gl_ViewIndex`: the current multiview render-pass
  /// instance view, or 0 for a non-multiview draw, uniform across every
  /// invocation of this draw -- mirrors `FemeVertexInvocation::ViewIndex`'s
  /// own "same value for every invocation of one draw" rule. Taken from
  /// this struct's own former `Reserved[6]` headroom (now `Reserved[5]`),
  /// keeping this struct's total size unchanged.
  uint32_t ViewIndex;
  /// ABI headroom for later geometry-invocation metadata. Was
  /// `Reserved[6]` before roadmap L109 donated one slot to `ViewIndex`
  /// above.
  uint32_t Reserved[5];
};

/// The single argument a compiled geometry entry point takes:
///
/// \code
///   void feme_cpu_entry_<name>(const FemeGeometryArgs *Args);
/// \endcode
///
/// Roadmap R34's continuation, closing its "geometry wrapper" open item: one
/// invocation per assembled input primitive, batched over `PrimitiveCount`
/// the way `FemeVertexArgs` batches vertices. Two things distinguish this
/// ABI from every earlier stage's, both covered in depth by
/// GeometryWrapper.cpp's file comment:
///
///  - `Inputs`/`InputLayout` is structure-of-arrays over `PrimitiveCount *
///    VerticesPerPrimitive` slots, primitive-major (primitive P's vertex V is
///    slot `P * VerticesPerPrimitive + V`), read through ordinary
///    `feme.stage.input.load`s whose vertex-in-primitive operand may name
///    *any* of the primitive's `VerticesPerPrimitive` vertices -- unlike
///    `HullWrapperPass`'s control-point phase, a geometry invocation
///    legitimately reads more than one input vertex (e.g. an adjacency
///    triangle's 6 vertices), so there is no "own index only" restriction
///    here.
///  - Output is not a per-invocation storage slot read back afterward the
///    way every earlier stage's `Outputs` is: a geometry invocation may
///    `emit` zero or more vertices per stream, so `Outputs`/`OutputLayout`
///    are ordinary per-invocation scratch storage that `feme.stage.output.
///    store` writes into, and `feme.stage.stream.emit`
///    (`StageOpKind::StreamEmit`) is what snapshots that scratch storage's
///    *current* values into the bounded `EmittedVertices` record below.
///    Roadmap H21e generalizes this to `StreamCount` independent output
///    streams (SPIR-V's `OpEmitStreamVertex`/`OpEndStreamPrimitive`):
///    every stream shares the same per-primitive `MaxVerticesPerStream`/
///    `OutputScalarsPerVertex` bound, addressed as if `StreamCount` were an
///    extra, outermost structure-of-arrays dimension alongside
///    `PrimitiveCount` (see `EmittedVertices`'s own comment below for the
///    exact flattening).
struct FemeGeometryArgs {
  /// `StageArgsAbiVersion`.
  uint32_t AbiVersion;
  /// Number of geometry invocations this batch processes: the number of
  /// records in `Invocations`, and (times `VerticesPerPrimitive`) the
  /// number of structure-of-arrays slots in `Inputs`. Equal to the number
  /// of assembled input primitives when every one declares exactly one
  /// invocation (SPIR-V's default); for a shader with `GeometryState::
  /// Invocations` \> 1 (roadmap H5d-a), this is `Invocations` times the
  /// primitive count, and `Inputs` repeats each primitive's own vertex
  /// attributes once per invocation (`FemeGeometryInvocation::PrimitiveID`
  /// names, for each row, which primitive it repeats).
  uint32_t PrimitiveCount;
  /// Number of vertices in one input primitive (3 for an ordinary triangle,
  /// 6 for a triangle-with-adjacency, and so on).
  uint32_t VerticesPerPrimitive;
  /// The maximum number of vertices one invocation may `emit` onto any one
  /// stream -- the wrapper checks this bound before every emission, exactly
  /// as `feme::graphics::GeometryStreamBuilder` itself does, independently
  /// per stream.
  uint32_t MaxVerticesPerStream;
  /// The number of scalar components one emitted vertex record holds,
  /// shared by every stream: the caller (which already has the entry
  /// point's `EntrySignature`) computes this as the maximum, over every
  /// stream `[0, StreamCount)`, of that stream's own `SignatureDirection::
  /// Output` elements' total component count, in signature order -- see
  /// GeometryWrapper.cpp's file comment. A stream whose own elements need
  /// fewer scalars than this simply leaves the row's remaining components
  /// unwritten.
  uint32_t OutputScalarsPerVertex;
  /// (Roadmap H21e) The number of independent output streams
  /// `feme.stage.stream.emit`/`.cut` may name -- SPIR-V's `OpEmitVertex`/
  /// `OpEndPrimitive` (stream 0 only) plus `OpEmitStreamVertex`/
  /// `OpEndStreamPrimitive` (any `[0, StreamCount)`) both lower to these
  /// stage ops, so an ordinary single-stream geometry shader has
  /// `StreamCount == 1`. Was `Reserved32` before this row; the field's
  /// position and size are unchanged, so no `StageArgsAbiVersion` bump was
  /// needed.
  uint32_t StreamCount;
  /// Resource/root-constant block shared by every stage.
  const FemeShaderResources *Resources;
  /// Layout describing `Inputs`.
  const FemeStageLayout *InputLayout;
  /// Structure-of-arrays storage for the assembled input primitives' vertex
  /// attributes, `PrimitiveCount * VerticesPerPrimitive` slots.
  const void *Inputs;
  /// Layout describing `Outputs`.
  const FemeStageLayout *OutputLayout;
  /// Per-invocation scratch storage for the output signature values in
  /// flight at the moment of the next `emit` snapshot: `PrimitiveCount`
  /// structure-of-arrays slots, addressed exactly like a vertex batch's own
  /// `Outputs`.
  void *Outputs;
  /// Per-invocation system-value records.
  const FemeGeometryInvocation *Invocations;
  /// Flat `PrimitiveCount * StreamCount * MaxVerticesPerStream *
  /// OutputScalarsPerVertex` storage for every stream's emitted vertex
  /// records (primitive-major, then stream, then vertex-slot, then
  /// scalar -- i.e. primitive `P` stream `S` vertex `V` scalar `C` is at
  /// `((P * StreamCount + S) * MaxVerticesPerStream + V) *
  /// OutputScalarsPerVertex + C`), written by `feme.stage.stream.emit`
  /// lowering.
  float *EmittedVertices;
  /// `PrimitiveCount * StreamCount` counts of how many vertices each
  /// invocation actually emitted onto each stream (primitive `P` stream
  /// `S` at `P * StreamCount + S`), bounded to `MaxVerticesPerStream`.
  uint32_t *EmittedVertexCounts;
  /// Flat `PrimitiveCount * StreamCount * MaxVerticesPerStream`
  /// strip-boundary flags: `StripEndsAfter[(P * StreamCount + S) *
  /// MaxVerticesPerStream + I]` is nonzero if a `feme.stage.stream.cut`
  /// closed stream `S`'s strip immediately after emitted vertex `I` of
  /// primitive `P` -- see GeometryWrapper.cpp's file comment for why this
  /// flat representation is equivalent to replaying the invocation's
  /// actual `emit`/`cut` call sequence.
  uint8_t *StripEndsAfter;
  /// The context inline ray queries call into (see FemeRayContext), or null
  /// if the draw provides none. Consumes one former reserved slot.
  const FemeRayContext *RayContext;
  /// ABI headroom for later geometry-batch metadata.
  void *Reserved[1];
};

/// Borrowed cooperative compute-execution validation. A failed validation
/// must be retained by RecordFailure so subsequent polls keep failing.
/// Only compute modules enabling feme.cpu.cooperative_execution consume it.
/// The two required callbacks must be valid; no callback may unwind through
/// compiled code.
struct FemeExecutionGuard {
  int32_t (*Validate)(void *Context);
  void (*RecordFailure)(void *Context, int32_t Result);
  void *Context;
  /// Optional validation of an executed in-heap descriptor, before resource
  /// metadata/data access. Class 0/1/2 selects buffer/image/sampler; Index is
  /// physical, after bound-range resolution. Inactive/OOB indices do not poll.
  /// Failures are recorded and suppress the operation, not silently accepted.
  /// Like Validate, this callback must keep failing after a recorded failure.
  int32_t (*ValidateDescriptor)(void *Context, uint32_t Class,
                                uint32_t Index) = nullptr;
};

//===----------------------------------------------------------------------===//
// Ray tracing (see "Ray tracing" in feme/docs/FeMeCPUDesign.md)
//===----------------------------------------------------------------------===//

/// Version of the ray-tracing ABI below (`FemeRayContext`,
/// `FemeRayStageArgs`, `FemeRaySystemValues`, the field enums and the
/// query state size). Independent of `StageArgsAbiVersion`: adding the
/// ray context consumed `FemeDispatchArgs`'s last reserved slot, so no
/// existing stage argument block changed size. Version 2 added the
/// shader-execution-reordering entries (`FemeHitObject` and the
/// `HitObject*`/`MaybeReorderThread` context functions).
constexpr uint32_t RayAbiVersion = 2;

/// Bytes of per-lane storage one inline ray query occupies. Compiled code
/// reserves this much (aligned to `FemeRayQueryStateAlign`) per query per
/// lane and treats it as opaque; only the host side of `FemeRayContext`
/// interprets it.
constexpr uint32_t FemeRayQueryStateSize = 4096;
constexpr uint32_t FemeRayQueryStateAlign = 16;
/// Upper bound on one stage's total inline-query storage
/// (`queries * wave size * FemeRayQueryStateSize`), which compiled code
/// keeps on the native stack.
constexpr uint32_t FemeRayQueryStorageLimit = 256 * 1024;
/// FeMe-private bit of a query's constant ray flags (above every API ray
/// flag) set when `AllocateRayQuery2` passes
/// `RAYQUERY_FLAG_ALLOW_OPACITY_MICROMAPS`. The host strips it from the
/// ray flags the query reports.
constexpr uint32_t FemeRayQueryFlagAllowOpacityMicromaps = 0x8000;
/// FeMe-private bit of a query's constant ray flags set on queries a DXIL
/// shader below SM 6.9 allocated (which could not declare the opt-in
/// itself). The host honors opacity micromaps for them when the pipeline
/// sets D3D12's RAYQUERY_ALLOW_OPACITY_MICROMAPS_ON_PRE_SM69_SHADERS, and
/// strips the bit from the ray flags the query reports.
constexpr uint32_t FemeRayQueryFlagPreSM69 = 0x4000;

/// Operand of `feme.ray.query.get.{i32,f32}`. Values below `0x10` are
/// query-wide; values in `[0x10, 0x20)` read the committed hit, or the
/// candidate hit when `Candidate` is ORed in. Multi-component fields take an
/// element index; `ObjectToWorld`/`WorldToObject` are 3x4 row-major
/// (index = row * 4 + column; element (row r, column c) of the 4x3 form is
/// index c * 4 + r) and `TrianglePositions` is vertex * 3 + component.
enum class RayQueryField : uint32_t {
  CommittedStatus = 0,
  CandidateType = 1,
  RayFlags = 2,
  CullMask = 3,
  WorldRayOrigin = 4,
  WorldRayDirection = 5,
  RayTMin = 6,

  T = 0x10,
  Barycentrics = 0x11,
  FrontFace = 0x12,
  InstanceIndex = 0x13,
  InstanceId = 0x14,
  SbtRecordOffset = 0x15,
  GeometryIndex = 0x16,
  PrimitiveIndex = 0x17,
  ObjectRayOrigin = 0x18,
  ObjectRayDirection = 0x19,
  ObjectToWorld = 0x1A,
  WorldToObject = 0x1B,
  TrianglePositions = 0x1C,
  /// The candidate procedural primitive is non-opaque (D3D
  /// `CandidateProceduralPrimitiveNonOpaque`).
  NonOpaque = 0x1D,
  HitKind = 0x1E,

  Candidate = 0x100,
};

/// Operand of `feme.ray.sysval.{i32,f32}`: one `FemeRaySystemValues` field.
enum class RaySystemValue : uint32_t {
  LaunchIndex = 0,
  LaunchSize = 1,
  WorldRayOrigin = 2,
  WorldRayDirection = 3,
  RayTMin = 4,
  RayTCurrent = 5,
  ObjectRayOrigin = 6,
  ObjectRayDirection = 7,
  IncomingRayFlags = 8,
  CullMask = 9,
  InstanceIndex = 10,
  InstanceId = 11,
  GeometryIndex = 12,
  PrimitiveIndex = 13,
  HitKind = 14,
  ObjectToWorld = 15,
  WorldToObject = 16,
  TrianglePositions = 17,
};

/// Operand of `feme.ray.incoming`.
enum class RayIncoming : uint32_t {
  /// The payload (miss, closest-hit, any-hit) or callable data (callable).
  Payload = 0,
  /// The hit attributes (closest-hit, any-hit).
  Attributes = 1,
  /// The shader record's local data (D3D local root arguments, Vulkan
  /// `shaderRecordBufferKHR`).
  ShaderRecord = 2,
};

/// `FemeRayStageArgs::Status` as written by an any-hit or intersection
/// stage.
enum class RayHitStatus : uint32_t {
  Accept = 0,
  Ignore = 1,
  AcceptAndEndSearch = 2,
};

/// `FemeRayContext::ReportHit`'s result bits.
enum FemeRayReportHitBits : uint32_t {
  FEME_RAY_REPORT_HIT_ACCEPTED = 1u << 0,
  /// The any-hit stage ended the search: the intersection stage returns.
  FEME_RAY_REPORT_HIT_TERMINATE = 1u << 1,
};

/// Every ray-stage system value, refreshed by the executor before each
/// stage invocation (and `RayTCurrent` again after a committed
/// `ReportHit`). Fields a stage cannot observe are unspecified.
struct FemeRaySystemValues {
  uint32_t LaunchIndex[3];
  uint32_t LaunchSize[3];
  float WorldRayOrigin[3];
  float WorldRayDirection[3];
  float RayTMin;
  float RayTCurrent;
  float ObjectRayOrigin[3];
  float ObjectRayDirection[3];
  uint32_t IncomingRayFlags;
  uint32_t CullMask;
  uint32_t InstanceIndex;
  uint32_t InstanceId;
  uint32_t GeometryIndex;
  uint32_t PrimitiveIndex;
  uint32_t HitKind;
  /// 3x4 row-major.
  float ObjectToWorld[12];
  float WorldToObject[12];
  float TrianglePositions[9];
  uint32_t Reserved[4];
};

/// The byte offset of \p V within `FemeRaySystemValues`, or `UINT32_MAX`.
constexpr uint32_t getRaySystemValueOffset(RaySystemValue V) {
  switch (V) {
  case RaySystemValue::LaunchIndex:
    return offsetof(FemeRaySystemValues, LaunchIndex);
  case RaySystemValue::LaunchSize:
    return offsetof(FemeRaySystemValues, LaunchSize);
  case RaySystemValue::WorldRayOrigin:
    return offsetof(FemeRaySystemValues, WorldRayOrigin);
  case RaySystemValue::WorldRayDirection:
    return offsetof(FemeRaySystemValues, WorldRayDirection);
  case RaySystemValue::RayTMin:
    return offsetof(FemeRaySystemValues, RayTMin);
  case RaySystemValue::RayTCurrent:
    return offsetof(FemeRaySystemValues, RayTCurrent);
  case RaySystemValue::ObjectRayOrigin:
    return offsetof(FemeRaySystemValues, ObjectRayOrigin);
  case RaySystemValue::ObjectRayDirection:
    return offsetof(FemeRaySystemValues, ObjectRayDirection);
  case RaySystemValue::IncomingRayFlags:
    return offsetof(FemeRaySystemValues, IncomingRayFlags);
  case RaySystemValue::CullMask:
    return offsetof(FemeRaySystemValues, CullMask);
  case RaySystemValue::InstanceIndex:
    return offsetof(FemeRaySystemValues, InstanceIndex);
  case RaySystemValue::InstanceId:
    return offsetof(FemeRaySystemValues, InstanceId);
  case RaySystemValue::GeometryIndex:
    return offsetof(FemeRaySystemValues, GeometryIndex);
  case RaySystemValue::PrimitiveIndex:
    return offsetof(FemeRaySystemValues, PrimitiveIndex);
  case RaySystemValue::HitKind:
    return offsetof(FemeRaySystemValues, HitKind);
  case RaySystemValue::ObjectToWorld:
    return offsetof(FemeRaySystemValues, ObjectToWorld);
  case RaySystemValue::WorldToObject:
    return offsetof(FemeRaySystemValues, WorldToObject);
  case RaySystemValue::TrianglePositions:
    return offsetof(FemeRaySystemValues, TrianglePositions);
  }
  return UINT32_MAX;
}

/// The number of 32-bit elements in \p V (0 if \p V is not a field) and
/// whether they are floats.
constexpr uint32_t getRaySystemValueCount(RaySystemValue V) {
  switch (V) {
  case RaySystemValue::LaunchIndex:
  case RaySystemValue::LaunchSize:
  case RaySystemValue::WorldRayOrigin:
  case RaySystemValue::WorldRayDirection:
  case RaySystemValue::ObjectRayOrigin:
  case RaySystemValue::ObjectRayDirection:
    return 3;
  case RaySystemValue::ObjectToWorld:
  case RaySystemValue::WorldToObject:
    return 12;
  case RaySystemValue::TrianglePositions:
    return 9;
  case RaySystemValue::RayTMin:
  case RaySystemValue::RayTCurrent:
  case RaySystemValue::IncomingRayFlags:
  case RaySystemValue::CullMask:
  case RaySystemValue::InstanceIndex:
  case RaySystemValue::InstanceId:
  case RaySystemValue::GeometryIndex:
  case RaySystemValue::PrimitiveIndex:
  case RaySystemValue::HitKind:
    return 1;
  }
  return 0;
}

constexpr bool isRaySystemValueFloat(RaySystemValue V) {
  switch (V) {
  case RaySystemValue::WorldRayOrigin:
  case RaySystemValue::WorldRayDirection:
  case RaySystemValue::RayTMin:
  case RaySystemValue::RayTCurrent:
  case RaySystemValue::ObjectRayOrigin:
  case RaySystemValue::ObjectRayDirection:
  case RaySystemValue::ObjectToWorld:
  case RaySystemValue::WorldToObject:
  case RaySystemValue::TrianglePositions:
    return true;
  default:
    return false;
  }
}

/// What a `FemeHitObject` encodes (`FemeHitObject::Kind & 0xFF`). The
/// all-zero record is a NOP hit object.
enum class HitObjectKind : uint32_t {
  Nop = 0,
  Miss = 1,
  Hit = 2,
};

/// `FemeHitObject::Kind` bits above the kind byte.
enum FemeHitObjectKindBits : uint32_t {
  FEME_HIT_OBJECT_KIND_MASK = 0xFF,
  /// Built by `HitObject::FromRayQuery` and not yet given a shader table
  /// index: `LoadLocalRootTableConstant` reads zero.
  FEME_HIT_OBJECT_NO_SHADER_TABLE_INDEX = 1u << 8,
};

/// A shader-execution-reordering hit object (D3D `dx::HitObject`): a
/// complete committed hit or miss, held by compiled code as a value (an
/// `[FemeHitObjectWords x i32]` SSA aggregate) and passed to the host by
/// pointer. Compiled code reads every field directly; only the
/// operations that need traversal or the shader table go through
/// `FemeRayContext`. Fields a miss or NOP does not define are zero.
struct FemeHitObject {
  uint32_t Kind;
  uint32_t RayFlags;
  float RayTMin;
  float RayTCurrent;
  float WorldRayOrigin[3];
  float WorldRayDirection[3];
  float ObjectRayOrigin[3];
  float ObjectRayDirection[3];
  /// 3x4 row-major.
  float ObjectToWorld[12];
  float WorldToObject[12];
  uint32_t GeometryIndex;
  uint32_t InstanceIndex;
  uint32_t PrimitiveIndex;
  uint32_t InstanceId;
  uint32_t HitKind;
  uint32_t ShaderTableIndex;
  float TrianglePositions[9];
  /// The committed attributes (barycentrics for a triangle hit).
  uint32_t Attributes[8];
  uint32_t CullMask;
};

constexpr uint32_t FemeHitObjectWords = 64;
constexpr uint32_t FemeHitObjectAttributeBytes =
    sizeof(FemeHitObject::Attributes);
static_assert(sizeof(FemeHitObject) == FemeHitObjectWords * 4,
              "FemeHitObject must stay 64 32-bit words");

/// The 32-bit word index of a `FemeHitObject` field.
#define FEME_HIT_OBJECT_WORD(Field) (offsetof(FemeHitObject, Field) / 4)

struct FemeRayContext;

/// The single argument a compiled ray-tracing stage entry point
/// (ray generation, miss, closest-hit, any-hit, intersection, callable)
/// takes:
///
/// \code
///   void feme_cpu_entry_<name>(FemeRayStageArgs *Args);
/// \endcode
///
/// Ray stages run one invocation per call (wave size 1). The executor owns
/// this block; a nested `TraceRay`/`CallShader` passes it back as `Caller`
/// so the host can find the invocation's frame.
struct FemeRayStageArgs {
  /// Must equal `RayAbiVersion`.
  uint32_t AbiVersion;
  /// Written by any-hit (`RayHitStatus`) when the stage ends through
  /// `IgnoreHit`/`AcceptHitAndEndSearch`; preset to `Accept`.
  uint32_t Status;
  /// Identical in meaning to `FemeDispatchArgs::Resources`.
  FemeShaderResources Resources;
  /// The host's ray-tracing callbacks, used by inline ray queries and by
  /// `TraceRay`/`ReportHit`/`CallShader`.
  const FemeRayContext *RayContext;
  /// Opaque executor state for this invocation (recursion depth, the
  /// active traversal, ...).
  void *HostFrame;
  /// `RayIncoming::Payload`: the incoming payload or callable data.
  void *Payload;
  /// `RayIncoming::Attributes`: the committed (closest-hit) or candidate
  /// (any-hit) hit attributes.
  const void *Attributes;
  /// `RayIncoming::ShaderRecord`: this shader record's local data.
  const void *ShaderRecord;
  FemeRaySystemValues SystemValues;
  /// ABI headroom.
  void *Reserved[4];
};

/// The host side of ray tracing: inline-query operations on opaque
/// per-lane state, and the pipeline operations a ray stage performs.
/// Compiled code calls these through the table rather than through linked
/// symbols, so one compiled stage works with any executor.
///
/// Every `Query*` function takes `Active`; when it is zero the call must
/// not touch `State` and returns zero (SIMD code calls once per lane).
/// `AS` is an opaque 64-bit acceleration-structure address the host
/// resolves (a D3D GPU virtual address or a Vulkan device address).
struct FemeRayContext {
  /// Must equal `RayAbiVersion`.
  uint32_t AbiVersion;
  /// `sizeof(FemeRayContext)`.
  uint32_t Size;
  /// Opaque executor data.
  void *Host;
  void (*QueryInitialize)(const FemeRayContext *Ctx, void *State,
                          uint32_t Active, uint64_t AS, uint32_t RayFlags,
                          uint32_t CullMask, float OriginX, float OriginY,
                          float OriginZ, float TMin, float DirectionX,
                          float DirectionY, float DirectionZ, float TMax);
  uint32_t (*QueryProceed)(const FemeRayContext *Ctx, void *State,
                           uint32_t Active);
  void (*QueryAbort)(const FemeRayContext *Ctx, void *State, uint32_t Active);
  void (*QueryCommitTriangle)(const FemeRayContext *Ctx, void *State,
                              uint32_t Active);
  void (*QueryCommitProcedural)(const FemeRayContext *Ctx, void *State,
                                uint32_t Active, float T);
  uint32_t (*QueryGetU32)(const FemeRayContext *Ctx, void *State,
                          uint32_t Active, uint32_t Field, uint32_t Index);
  float (*QueryGetF32)(const FemeRayContext *Ctx, void *State, uint32_t Active,
                       uint32_t Field, uint32_t Index);
  /// `TraceRay`/`traceRayEXT`: \p Payload is read and written in place.
  void (*TraceRay)(const FemeRayContext *Ctx, FemeRayStageArgs *Caller,
                   uint64_t AS, uint32_t RayFlags, uint32_t CullMask,
                   uint32_t SbtOffset, uint32_t SbtStride, uint32_t MissIndex,
                   float OriginX, float OriginY, float OriginZ, float TMin,
                   float DirectionX, float DirectionY, float DirectionZ,
                   float TMax, void *Payload, uint32_t PayloadSize);
  /// `ReportHit`/`reportIntersectionEXT` from an intersection stage;
  /// returns `FemeRayReportHitBits`.
  uint32_t (*ReportHit)(const FemeRayContext *Ctx, FemeRayStageArgs *Caller,
                        float T, uint32_t HitKind, const void *Attributes,
                        uint32_t AttributeSize);
  /// `CallShader`/`executeCallableEXT`: \p Data is read and written in
  /// place.
  void (*CallShader)(const FemeRayContext *Ctx, FemeRayStageArgs *Caller,
                     uint32_t Index, void *Data, uint32_t DataSize);
  /// `HitObject::TraceRay`: traverses like `TraceRay` (running any-hit and
  /// intersection stages) and writes the committed hit or miss to \p Out
  /// instead of running closest-hit or miss.
  void (*HitObjectTraceRay)(const FemeRayContext *Ctx, FemeRayStageArgs *Caller,
                            FemeHitObject *Out, uint64_t AS, uint32_t RayFlags,
                            uint32_t CullMask, uint32_t SbtOffset,
                            uint32_t SbtStride, uint32_t MissIndex,
                            float OriginX, float OriginY, float OriginZ,
                            float TMin, float DirectionX, float DirectionY,
                            float DirectionZ, float TMax, void *Payload,
                            uint32_t PayloadSize);
  /// `HitObject::FromRayQuery[WithAttrs]` on the query state \p State.
  /// \p Attributes (\p AttributeSize bytes) and \p HitKind apply to a
  /// committed procedural hit; \p Attributes may be null.
  void (*HitObjectFromQuery)(const FemeRayContext *Ctx, void *State,
                             FemeHitObject *Out, uint32_t HitKind,
                             const void *Attributes, uint32_t AttributeSize);
  /// `HitObject::Invoke`: runs \p H's closest-hit or miss stage.
  void (*HitObjectInvoke)(const FemeRayContext *Ctx, FemeRayStageArgs *Caller,
                          const FemeHitObject *H, void *Payload,
                          uint32_t PayloadSize);
  /// `HitObject::LoadLocalRootTableConstant`.
  uint32_t (*HitObjectLoadLocalRootTableConstant)(const FemeRayContext *Ctx,
                                                  FemeRayStageArgs *Caller,
                                                  const FemeHitObject *H,
                                                  uint32_t Offset);
  /// `MaybeReorderThread`; \p H is a NOP hit object for the hint-only
  /// form.
  void (*MaybeReorderThread)(const FemeRayContext *Ctx,
                             FemeRayStageArgs *Caller, const FemeHitObject *H,
                             uint32_t CoherenceHint, uint32_t HintBits);
  void *Reserved[4];
};

/// Byte offset of each `FemeRayContext` function pointer; compiled code
/// loads the callee from `Ctx + offset`.
enum class RayContextFn : uint32_t {
  QueryInitialize = offsetof(FemeRayContext, QueryInitialize),
  QueryProceed = offsetof(FemeRayContext, QueryProceed),
  QueryAbort = offsetof(FemeRayContext, QueryAbort),
  QueryCommitTriangle = offsetof(FemeRayContext, QueryCommitTriangle),
  QueryCommitProcedural = offsetof(FemeRayContext, QueryCommitProcedural),
  QueryGetU32 = offsetof(FemeRayContext, QueryGetU32),
  QueryGetF32 = offsetof(FemeRayContext, QueryGetF32),
  TraceRay = offsetof(FemeRayContext, TraceRay),
  ReportHit = offsetof(FemeRayContext, ReportHit),
  CallShader = offsetof(FemeRayContext, CallShader),
  HitObjectTraceRay = offsetof(FemeRayContext, HitObjectTraceRay),
  HitObjectFromQuery = offsetof(FemeRayContext, HitObjectFromQuery),
  HitObjectInvoke = offsetof(FemeRayContext, HitObjectInvoke),
  HitObjectLoadLocalRootTableConstant =
      offsetof(FemeRayContext, HitObjectLoadLocalRootTableConstant),
  MaybeReorderThread = offsetof(FemeRayContext, MaybeReorderThread),
};

/// The single argument every compiled compute entry point takes:
///
/// \code
///   void feme_cpu_entry_<name>(const FemeDispatchArgs *Args);
/// \endcode
///
/// One exported symbol per entry point, named with a `feme_cpu_entry_`
/// prefix (see "Kernel ABI" in feme/docs/FeMeCPUDesign.md). Everything a
/// shader can ask about its position in the dispatch derives from `GroupID`,
/// `GroupCount` and the wave loop index the entry wrapper introduces, so
/// this struct's shape does not change with the resolved wave size, the
/// shader's resource usage, or between the JIT and object-file paths.
struct FemeDispatchArgs {
  /// The resource/image/sampler descriptor heaps and root constant block,
  /// shared with the vertex and fragment stage argument blocks below (see
  /// `FemeShaderResources` and "Relationship to the compute ABI" in
  /// feme/docs/FeMeGraphicsDesign.md). Roadmap R29 folded what used to be
  /// this struct's own `ResourceHeap`/`SamplerHeap`/`RootConstants` fields
  /// into this embedded block rather than gaining a second, compute-only
  /// spelling of the same resource contract.
  FemeShaderResources Resources;
  /// This dispatch item's 3D group coordinate.
  uint32_t GroupID[3];
  /// The full dispatch's 3D group count.
  uint32_t GroupCount[3];
  /// Group-shared storage for this group, sized/aligned per the shader's
  /// declared groupshared usage, or null if it declares none.
  void *GroupShared;
  /// Optional guard for compute code compiled with cooperative execution.
  /// Consumes one reserved pointer slot without changing the argument size.
  const FemeExecutionGuard *ExecutionGuard;
  /// Owned by PreparedDispatch and borrowed through synchronous invocation.
  /// Consumed only by compute modules enabling feme.cpu.unbounded_bindings.
  /// These fields consume two reserved slots without changing the byte size.
  const FemeBoundResourceRange *BoundRanges;
  uint32_t BoundRangeCount;
  /// The ray-tracing context inline ray queries use (see FemeRayContext),
  /// or null if the dispatch provides none. Consumes the last reserved
  /// pointer slot without changing the argument size.
  const FemeRayContext *RayContext;
};

/// The single argument a compiled mesh entry point takes:
///
/// \code
///   void feme_cpu_entry_<name>(const FemeMeshArgs *Args);
/// \endcode
///
/// Roadmap H6c: the mesh stage's counterpart to `FemeGeometryArgs`, but
/// dispatched as a bounded *workgroup* exactly like `FemeDispatchArgs`
/// (`VK_EXT_mesh_shader`'s `MeshEXT` execution model shares compute's own
/// `LocalSize`/`gl_WorkGroupID` model, not geometry's one-invocation-per-
/// primitive batch) rather than as a batch of independent per-primitive
/// invocations -- which is why this struct's leading fields (`Resources`
/// through `GroupShared`) are laid out identically to `FemeDispatchArgs`'s
/// own, field-for-field: `feme::cpu::EntryWrapperPass` (Phase 6's group
/// loop, groupshared allocation and barrier-region splitting) builds this
/// struct's wrapper exactly the way it builds a compute one already,
/// reading only that shared prefix, per roadmap H6c's "reuse the compute
/// workgroup/groupshared/barrier/wave lowering" directive -- see
/// `feme::cpu::getDispatchArgsType`'s own comment (DispatchArgsLayout.h)
/// for why a shorter, shared-prefix struct type is safe to build a GEP
/// against even though the real argument is this longer one.
///
/// The fields after `GroupShared` are new relative to `FemeDispatchArgs`,
/// holding the bounded per-vertex/per-primitive output storage a mesh
/// workgroup populates (`feme::graphics::MeshOutputBuilder`'s host-side
/// mirror) and, if a task stage is bound, that task's own payload.
///
/// **Left open by roadmap H6c** (see agent_thoughts.md's H6c entries and
/// roadmap rows H6h/H6i/H6d): `ActualVertexCount`/`ActualPrimitiveCount` are
/// now written by `MeshOutputWrapperPass`'s lowering of a canonicalized
/// `feme.stage.set_mesh_outputs` call (roadmap H6c-a-a-i, wired from SPIR-V's
/// `SetMeshOutputsEXT` at the MLIR conversion level,
/// `SetMeshOutputsEXTConversionPattern` in SPIRVToLLVMPatterns.cpp), and
/// `VertexOutputs`/`PrimitiveOutputs` are written by a per-vertex/per-
/// primitive output store's own canonicalization (H6b). `PrimitiveIndices`
/// is written by `MeshOutputWrapperPass`'s own lowering of a
/// `SignatureSystemValue::PrimitiveIndices` output store (roadmap H29r), and
/// `CanonicalizeStagePass::run`'s stage filter itself does not yet accept
/// `ShaderStage::Mesh` for the raw-IR canonicalization patterns that still
/// need it (roadmap H6i) -- ops converted directly at the MLIR level (like
/// `SetMeshOutputsEXT`) are unaffected by that gap.
struct FemeMeshArgs {
  /// The resource/image/sampler descriptor heaps and root constant block,
  /// identical in position and meaning to `FemeDispatchArgs::Resources`.
  FemeShaderResources Resources;
  /// This workgroup's 3D group coordinate, identical in position and
  /// meaning to `FemeDispatchArgs::GroupID`.
  uint32_t GroupID[3];
  /// The full dispatch's 3D group count (mirrors `FemeDispatchArgs::
  /// GroupCount`; for a mesh workgroup dispatched directly by
  /// `vkCmdDrawMeshTasksEXT` rather than a task's `EmitMeshTasksEXT`, this
  /// is that command's own `groupCountX/Y/Z`).
  uint32_t GroupCount[3];
  /// Group-shared storage for this workgroup, identical in position and
  /// meaning to `FemeDispatchArgs::GroupShared`.
  void *GroupShared;
  /// SPIR-V's `OutputVertices`/`OutputPrimitivesEXT` execution modes: the
  /// declared bounds `VertexOutputs`/`PrimitiveOutputs`/`PrimitiveIndices`
  /// below are sized to (`feme::graphics::MeshState`'s own fields).
  uint32_t MaxOutputVertices;
  uint32_t MaxOutputPrimitives;
  /// The output topology (`feme::graphics::MeshOutputTopology`'s
  /// enumerator value), fixing how many vertex indices one row of
  /// `PrimitiveIndices` holds (`feme::graphics::getVerticesPerPrimitive`).
  uint32_t OutputTopology;
  /// SPIR-V's `DrawIndex` builtin (`gl_DrawID`, roadmap H6p): zero for a
  /// direct `vkCmdDrawMeshTasksEXT` draw, or a multi-draw indirect
  /// command's own zero-based index within its batch. Same size/position
  /// as the alignment-padding field this replaces, so no ABI layout
  /// change.
  uint32_t DrawID;
  /// Layout describing `VertexOutputs`.
  const FemeStageLayout *VertexOutputLayout;
  /// Structure-of-arrays storage for this workgroup's per-vertex outputs,
  /// `MaxOutputVertices` slots (`feme::graphics::MeshOutputBuilder::
  /// getVertices`'s host-side mirror).
  void *VertexOutputs;
  /// Layout describing `PrimitiveOutputs`.
  const FemeStageLayout *PrimitiveOutputLayout;
  /// Structure-of-arrays storage for this workgroup's per-primitive
  /// outputs (e.g. `gl_PrimitiveID`, a user `perprimitiveEXT` varying),
  /// `MaxOutputPrimitives` slots.
  void *PrimitiveOutputs;
  /// Flat `MaxOutputPrimitives * getVerticesPerPrimitive(OutputTopology)`
  /// storage for each primitive's own vertex index list, primitive-major
  /// (`feme::graphics::MeshOutputBuilder::getPrimitiveIndices`'s host-side
  /// mirror).
  uint32_t *PrimitiveIndices;
  /// Written once by this workgroup's own `SetMeshOutputsEXT` call: the
  /// actual (`<= MaxOutputVertices`/`MaxOutputPrimitives`) counts it
  /// populated. Zero-initialized by the caller; written by
  /// `MeshOutputWrapperPass`'s lowering (roadmap H6c-a-a-i, see the struct's
  /// own comment).
  uint32_t *ActualVertexCount;
  uint32_t *ActualPrimitiveCount;
  /// Layout describing `Payload`; null if no task stage is bound.
  const FemeStageLayout *PayloadLayout;
  /// Read-only storage for the bound task stage's payload (`feme::graphics
  /// ::TaskPayloadBuilder`'s host-side mirror), or null if no task stage is
  /// bound (`vkCmdDrawMeshTasksEXT` with no task shader).
  const void *Payload;
  /// The context inline ray queries call into (see FemeRayContext), or null
  /// if the draw provides none. Consumes one former reserved slot.
  const FemeRayContext *RayContext;
  /// ABI headroom for later mesh-batch metadata.
  void *Reserved[1];
};

/// The single argument a compiled task (amplification) entry point takes:
///
/// \code
///   void feme_cpu_entry_<name>(const FemeTaskArgs *Args);
/// \endcode
///
/// Roadmap H6c's task-stage counterpart to `FemeMeshArgs`: a task entry
/// point dispatches as a bounded workgroup exactly like compute (the same
/// `LocalSize`/`gl_WorkGroupID` model, per `MeshState`'s own file comment
/// on why the task stage has no shape of its own beyond its workgroup
/// size), so this struct's leading fields also mirror `FemeDispatchArgs`
/// field-for-field, for the same "reuse the compute wrapper's group loop,
/// groupshared allocation and barrier splitting unchanged" reason
/// `FemeMeshArgs`'s own comment gives.
///
/// **Left open by roadmap H6c** (now closed by roadmap H6s, see below):
/// `Payload` is wired as of roadmap H6c-a-b: `feme::cpu::
/// TaskPayloadWrapperPass` lowers a canonicalized `feme.stage.task.
/// payload.store` (H6i) into a real store here, and
/// `feme::graphics::Executor::executeDraws` backs this field with a live
/// `feme::graphics::TaskPayloadBuilder` before invoking a compiled task
/// stage. `MeshGroupCount` is wired as of roadmap H6s: the same
/// `TaskPayloadWrapperPass` lowers a canonicalized
/// `feme.stage.emit_mesh_tasks` call into a real store here too.
struct FemeTaskArgs {
  /// Identical in position and meaning to `FemeDispatchArgs::Resources`.
  FemeShaderResources Resources;
  /// Identical in position and meaning to `FemeDispatchArgs::GroupID`.
  uint32_t GroupID[3];
  /// Identical in position and meaning to `FemeDispatchArgs::GroupCount`.
  uint32_t GroupCount[3];
  /// Identical in position and meaning to `FemeDispatchArgs::GroupShared`.
  void *GroupShared;
  /// The bound (`VkPhysicalDeviceMeshShaderPropertiesEXT::
  /// maxTaskPayloadSize`, or the task shader's own declared payload type
  /// size if smaller) `Payload` below is sized to
  /// (`feme::graphics::TaskPayloadBuilder::getMaxPayloadBytes`'s host-side
  /// mirror).
  uint32_t MaxPayloadBytes;
  /// SPIR-V's `DrawIndex` builtin (`gl_DrawID`), roadmap H6t: workgroup-
  /// uniform, mirroring `FemeMeshArgs::DrawID`'s own precedent (roadmap
  /// H6p) exactly -- see `feme::graphics::MeshDrawCommand::DrawID`'s own
  /// comment for what value a task entry's own enclosing draw sets this
  /// to.
  uint32_t DrawID;
  /// This workgroup's payload storage, `MaxPayloadBytes` bytes, written by
  /// a canonicalized `TaskPayloadWorkgroupEXT` store
  /// (`feme::cpu::TaskPayloadWrapperPass`, roadmap H6c-a-b) and read back
  /// by every mesh workgroup `EmitMeshTasksEXT` dispatches (roadmap H6s,
  /// see `feme::graphics::Executor::executeDraws`'s own task-stage
  /// dispatch loop).
  void *Payload;
  /// Written once by this workgroup's own `EmitMeshTasksEXT` call
  /// (roadmap H6s, `feme::cpu::TaskPayloadWrapperPass`'s
  /// `lowerEmitMeshTasks`): the mesh workgroup group count it requests.
  /// Zero-initialized by the caller; `Executor::executeDraws` reads this
  /// back after invoking the task stage to build the mesh dispatch queue
  /// it then runs.
  uint32_t *MeshGroupCount;
  /// The context inline ray queries call into (see FemeRayContext), or null
  /// if the draw provides none. Consumes one former reserved slot.
  const FemeRayContext *RayContext;
  /// ABI headroom for later task-batch metadata.
  void *Reserved[1];
};

} // namespace feme::cpu

#endif // FEME_TARGET_CPU_RUNTIMEABI_H
