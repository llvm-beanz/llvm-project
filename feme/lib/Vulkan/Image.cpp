//===- Image.cpp - VkImage/VkImageView/VkSampler implementations --------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Image.h"
#include "Format.h"
#include "Icd.h"
#include "Objects.h"
#include "RenderPass.h"

#include "feme/Image/SubresourceLayout.h"
#include "feme/Image/ViewMaterialization.h"

#include "llvm/Support/ErrorHandling.h"

#include <algorithm>

using namespace feme::vulkan;
using namespace feme::cpu;

namespace {

std::array<FemeImageSubresourceLayout, 3>
computePlaneLayouts(ResourceFormat Format, uint32_t Width, uint32_t Height) {
  uint64_t ChromaW = (uint64_t(Width) + 1) / 2;
  uint64_t ChromaH = (uint64_t(Height) + 1) / 2;
  uint64_t LumaSize = uint64_t(Width) * Height;
  bool TwoPlane = Format == ResourceFormat::G8_B8R8_2PLANE_420_UNORM;
  uint64_t ChromaPitch = ChromaW * (TwoPlane ? 2 : 1);
  uint64_t ChromaSize = ChromaPitch * ChromaH;
  return {{{0, Width, LumaSize, 0},
           {LumaSize, ChromaPitch, ChromaSize, 0},
           {LumaSize + ChromaSize, ChromaW, ChromaW * ChromaH, 0}}};
}

uint32_t aspectPlane(VkImageAspectFlags Aspect) {
  return Aspect == VK_IMAGE_ASPECT_PLANE_2_BIT   ? 2
         : Aspect == VK_IMAGE_ASPECT_PLANE_1_BIT ? 1
                                                 : 0;
}

/// The `feme::cpu::ImageDimension` \p Type/\p ArrayLayers/\p Depth
/// corresponds to. `vkCreateImage` never sees a `VkImageViewType`, only a
/// `VkImageType` plus the array-layer/depth counts that distinguish an array
/// image from a plain one and a 3D image from a 2D one.
ImageDimension mapImageDimension(VkImageType Type, uint32_t ArrayLayers) {
  switch (Type) {
  case VK_IMAGE_TYPE_1D:
    return ArrayLayers > 1 ? ImageDimension::Texture1DArray
                           : ImageDimension::Texture1D;
  case VK_IMAGE_TYPE_2D:
    return ArrayLayers > 1 ? ImageDimension::Texture2DArray
                           : ImageDimension::Texture2D;
  case VK_IMAGE_TYPE_3D:
    return ImageDimension::Texture3D;
  default:
    llvm_unreachable("unhandled VkImageType");
  }
}

/// Computes a packed, mip-major subresource layout table for an image of
/// \p Type/\p Depth/\p ArrayLayers -- a thin `VkImageType`-to-`bool`
/// forwarder onto `feme::image::computeSubresourceLayouts` (WARP roadmap
/// WS0(b); see that function's own comment for the per-mip math this
/// implements).
std::pair<std::vector<FemeImageSubresourceLayout>, VkDeviceSize>
computeSubresourceLayouts(VkImageType Type, uint32_t Width, uint32_t Height,
                          uint32_t Depth, uint32_t MipLevels,
                          uint32_t ArrayLayers, uint32_t SampleCount,
                          uint32_t BlockWidth, uint32_t BlockHeight,
                          uint32_t BytesPerBlock) {
  return feme::image::computeSubresourceLayouts(
      Type == VK_IMAGE_TYPE_3D, Width, Height, Depth, MipLevels, ArrayLayers,
      SampleCount, BlockWidth, BlockHeight, BytesPerBlock);
}

/// Shared by `Image::subresourceLayout` (a live image, whose per-level
/// table is already computed) and `computeImageCreateInfoSubresourceLayout`
/// below (an info-only `VkImageCreateInfo`, whose per-level table is
/// computed on the fly) -- a thin `VkImageType`-to-`bool` forwarder onto
/// `feme::image::computeSubresourceLayout`, converting its API-neutral
/// `feme::image::SubresourceLayout` result back to the Vulkan-facing
/// `VkDeviceSize`-typed `ImageSubresourceLayout` (`vkGetImageSubresourceLayout`'s
/// own result shape -- see `ImageSubresourceLayout`'s own comment in
/// Image.h for the `Size`/`ArrayPitch`/`DepthPitch` rules this implements).
ImageSubresourceLayout
computeSubresourceLayout(VkImageType Type, uint32_t Depth,
                         const FemeImageSubresourceLayout &L, uint32_t MipLevel,
                         uint32_t ArrayLayer) {
  feme::image::SubresourceLayout R = feme::image::computeSubresourceLayout(
      Type == VK_IMAGE_TYPE_3D, Depth, L, MipLevel, ArrayLayer);
  return {R.Offset, R.Size, R.RowPitch, R.ArrayPitch, R.DepthPitch};
}

} // namespace

Image::Image(VkImageType Type, ImageDimension Dimension, ResourceFormat Format,
             uint32_t Width, uint32_t Height, uint32_t Depth,
             uint32_t MipLevels, uint32_t ArrayLayers, uint32_t SampleCount,
             VkImageUsageFlags Usage)
    : Type(Type), Dimension(Dimension), Format(Format), Width(Width),
      Height(Height), Depth(Depth), MipLevels(MipLevels),
      ArrayLayers(ArrayLayers), SampleCount(SampleCount), Usage(Usage) {
  std::tie(MipLayouts, TotalSize) = computeSubresourceLayouts(
      Type, Width, Height, Depth, MipLevels, ArrayLayers, SampleCount,
      blockWidth(Format), blockHeight(Format), bytesPerBlock(Format));
  if (isYcbcrFormat(Format)) {
    PlaneLayouts = computePlaneLayouts(Format, Width, Height);
    MipLayouts = {PlaneLayouts[0]};
    unsigned Last = planeCount() - 1;
    TotalSize = PlaneLayouts[Last].Offset + PlaneLayouts[Last].SlicePitch;
  }
  Layouts.assign(size_t(MipLevels) * std::max(ArrayLayers, Depth),
                 VK_IMAGE_LAYOUT_UNDEFINED);
}

bool Image::isInBounds(uint32_t MipLevel, uint32_t ArrayLayer, uint32_t X,
                       uint32_t Y, uint32_t Z, uint32_t UnitWidth,
                       uint32_t UnitHeight) const {
  return feme::image::isInBoundsSubresource(
      Type == VK_IMAGE_TYPE_3D, Width, Height, Depth, MipLevels, ArrayLayers,
      MipLevel, ArrayLayer, X, Y, Z, UnitWidth, UnitHeight);
}

void *Image::planePointer(uint32_t Plane, uint32_t X, uint32_t Y) const {
  if (!isYcbcrFormat(Format) || Plane >= planeCount() ||
      X >= (Plane ? (Width + 1) / 2 : Width) ||
      Y >= (Plane ? (Height + 1) / 2 : Height))
    return nullptr;
  const auto &L = PlaneLayouts[Plane];
  uint32_t Size = planeElementSize(Plane);
  return dataForRange(L.Offset + uint64_t(Y) * L.RowPitch + uint64_t(X) * Size,
                      Size);
}

void *Image::texelPointer(uint32_t MipLevel, uint32_t ArrayLayer, uint32_t X,
                          uint32_t Y, uint32_t Z, uint32_t Sample) const {
  if (!isBound())
    return nullptr;
  assert(!feme::cpu::isBlockCompressedFormat(Format) &&
         "block-compressed images are not addressable per texel -- use "
         "blockPointer instead (see Image.h's file comment)");
  // VK_EXT_image_robustness/robustImageAccess (roadmap E16): a coordinate
  // outside this mip level's declared extent must not fault -- return null
  // rather than an out-of-bounds pointer, so callers can discard the write
  // or read back a defined (zero) value instead (see Image.h's comment).
  if (!isInBounds(MipLevel, ArrayLayer, X, Y, Z, /*UnitWidth=*/1,
                  /*UnitHeight=*/1))
    return nullptr;
  const FemeImageSubresourceLayout &L = MipLayouts[MipLevel];
  uint64_t SliceIndex = uint64_t(ArrayLayer) + Z;
  uint64_t TexelStride = formatElementSize(Format) * SampleCount;
  uint64_t ByteOffset = L.Offset + SliceIndex * L.SlicePitch +
                        uint64_t(Y) * L.RowPitch + uint64_t(X) * TexelStride +
                        uint64_t(Sample) * formatElementSize(Format);
  // (Roadmap H46) Resolve through the range-aware accessor, not
  // `data() + ByteOffset`, so a future genuinely-sparse image's not-yet-
  // resident texel reads/writes safely as null rather than through a
  // wild/unbound pointer.
  return dataForRange(ByteOffset, formatElementSize(Format));
}

void *Image::blockPointer(uint32_t MipLevel, uint32_t ArrayLayer,
                          uint32_t BlockX, uint32_t BlockY, uint32_t Z) const {
  if (!isBound())
    return nullptr;
  assert(feme::cpu::isBlockCompressedFormat(Format) &&
         "blockPointer is for a block-compressed Format only -- use "
         "texelPointer for any other one");
  // See texelPointer's comment (roadmap E16): the same out-of-bounds ->
  // null rule applies, in block-grid rather than texel units.
  if (!isInBounds(MipLevel, ArrayLayer, BlockX, BlockY, Z, blockWidth(Format),
                  blockHeight(Format)))
    return nullptr;
  const FemeImageSubresourceLayout &L = MipLayouts[MipLevel];
  uint64_t SliceIndex = uint64_t(ArrayLayer) + Z;
  uint64_t ByteOffset = L.Offset + SliceIndex * L.SlicePitch +
                        uint64_t(BlockY) * L.RowPitch +
                        uint64_t(BlockX) * bytesPerBlock(Format);
  // (Roadmap H46) See texelPointer's identical note: resolved through
  // dataForRange, not data() + ByteOffset.
  return dataForRange(ByteOffset, bytesPerBlock(Format));
}

VkImageLayout Image::layout(uint32_t MipLevel, uint32_t ArrayLayer) const {
  size_t SlicesPerLevel = std::max(ArrayLayers, Depth);
  return Layouts[size_t(MipLevel) * SlicesPerLevel + ArrayLayer];
}

ImageSubresourceLayout
Image::subresourceLayout(uint32_t MipLevel, uint32_t ArrayLayer,
                         VkImageAspectFlags Aspect) const {
  if (isYcbcrFormat(Format)) {
    const auto &L = PlaneLayouts[aspectPlane(Aspect)];
    return {L.Offset, L.SlicePitch, L.RowPitch, L.SlicePitch, 0};
  }
  return computeSubresourceLayout(Type, Depth, MipLayouts[MipLevel], MipLevel,
                                  ArrayLayer);
}

void Image::setLayout(uint32_t BaseMip, uint32_t MipCount, uint32_t BaseLayer,
                      uint32_t LayerCount, VkImageLayout NewLayout) {
  size_t SlicesPerLevel = std::max(ArrayLayers, Depth);
  uint32_t EndMip =
      MipCount == VK_REMAINING_MIP_LEVELS ? MipLevels : BaseMip + MipCount;
  uint32_t EndLayer = LayerCount == VK_REMAINING_ARRAY_LAYERS
                          ? std::max(ArrayLayers, Depth)
                          : BaseLayer + LayerCount;
  for (uint32_t Mip = BaseMip; Mip != EndMip; ++Mip)
    for (uint32_t Layer = BaseLayer; Layer != EndLayer; ++Layer)
      Layouts[size_t(Mip) * SlicesPerLevel + Layer] = NewLayout;
}

ImageDimension ImageView::dimension() const {
  switch (ViewType) {
  case VK_IMAGE_VIEW_TYPE_1D:
    return ImageDimension::Texture1D;
  case VK_IMAGE_VIEW_TYPE_1D_ARRAY:
    return ImageDimension::Texture1DArray;
  case VK_IMAGE_VIEW_TYPE_2D:
    return ImageDimension::Texture2D;
  case VK_IMAGE_VIEW_TYPE_2D_ARRAY:
    return ImageDimension::Texture2DArray;
  case VK_IMAGE_VIEW_TYPE_3D:
    return ImageDimension::Texture3D;
  case VK_IMAGE_VIEW_TYPE_CUBE:
    return ImageDimension::TextureCube;
  case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY:
    return ImageDimension::TextureCubeArray;
  default:
    llvm_unreachable("unhandled VkImageViewType");
  }
}

uint32_t feme::vulkan::effectiveViewLayerCount(const Image &Img,
                                               VkImageViewType ViewType) {
  // WS1(d): forwards to the portable counterpart (ViewMaterialization.h).
  return feme::image::effectiveViewLayerCount(
      Img.type() == VK_IMAGE_TYPE_3D, ViewType == VK_IMAGE_VIEW_TYPE_3D,
      Img.depth(), Img.arrayLayers());
}

namespace {

SamplerFilter mapFilter(VkFilter Filter) {
  return Filter == VK_FILTER_LINEAR ? SamplerFilter::Linear
                                    : SamplerFilter::Nearest;
}

SamplerFilter mapMipmapMode(VkSamplerMipmapMode Mode) {
  return Mode == VK_SAMPLER_MIPMAP_MODE_LINEAR ? SamplerFilter::Linear
                                               : SamplerFilter::Nearest;
}

SamplerAddressMode mapAddressMode(VkSamplerAddressMode Mode) {
  switch (Mode) {
  case VK_SAMPLER_ADDRESS_MODE_REPEAT:
    return SamplerAddressMode::Repeat;
  case VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT:
    return SamplerAddressMode::MirroredRepeat;
  case VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE:
    return SamplerAddressMode::ClampToEdge;
  case VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER:
    return SamplerAddressMode::ClampToBorder;
  case VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE:
    return SamplerAddressMode::MirrorClampToEdge;
  default:
    llvm_unreachable("unhandled VkSamplerAddressMode");
  }
}

SamplerCompareFunc mapCompareOp(VkCompareOp Op) {
  switch (Op) {
  case VK_COMPARE_OP_NEVER:
    return SamplerCompareFunc::Never;
  case VK_COMPARE_OP_LESS:
    return SamplerCompareFunc::Less;
  case VK_COMPARE_OP_EQUAL:
    return SamplerCompareFunc::Equal;
  case VK_COMPARE_OP_LESS_OR_EQUAL:
    return SamplerCompareFunc::LessEqual;
  case VK_COMPARE_OP_GREATER:
    return SamplerCompareFunc::Greater;
  case VK_COMPARE_OP_NOT_EQUAL:
    return SamplerCompareFunc::NotEqual;
  case VK_COMPARE_OP_GREATER_OR_EQUAL:
    return SamplerCompareFunc::GreaterEqual;
  case VK_COMPARE_OP_ALWAYS:
    return SamplerCompareFunc::Always;
  default:
    llvm_unreachable("unhandled VkCompareOp");
  }
}

/// `VK_EXT_border_color_swizzle`-less border-color resolution: only the
/// four float/int enumerators every core `VkBorderColor` covers are mapped
/// (`vkCreateSampler` rejects `..._CUSTOM_EXT`, since this ICD advertises no
/// custom-border-color extension -- see `vkCreateSampler`'s own check).
void mapBorderColor(VkBorderColor Color, float (&Out)[4]) {
  switch (Color) {
  case VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK:
  case VK_BORDER_COLOR_INT_TRANSPARENT_BLACK:
    Out[0] = Out[1] = Out[2] = Out[3] = 0.0f;
    return;
  case VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK:
  case VK_BORDER_COLOR_INT_OPAQUE_BLACK:
    Out[0] = Out[1] = Out[2] = 0.0f;
    Out[3] = 1.0f;
    return;
  case VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE:
  case VK_BORDER_COLOR_INT_OPAQUE_WHITE:
    Out[0] = Out[1] = Out[2] = Out[3] = 1.0f;
    return;
  default:
    llvm_unreachable("unhandled VkBorderColor");
  }
}

} // namespace

Sampler::Sampler(const VkSamplerCreateInfo &CreateInfo) : Descriptor{} {
  Descriptor.MinFilter = static_cast<uint32_t>(mapFilter(CreateInfo.minFilter));
  Descriptor.MagFilter = static_cast<uint32_t>(mapFilter(CreateInfo.magFilter));
  Descriptor.MipFilter =
      static_cast<uint32_t>(mapMipmapMode(CreateInfo.mipmapMode));
  Descriptor.AddressU =
      static_cast<uint32_t>(mapAddressMode(CreateInfo.addressModeU));
  Descriptor.AddressV =
      static_cast<uint32_t>(mapAddressMode(CreateInfo.addressModeV));
  Descriptor.AddressW =
      static_cast<uint32_t>(mapAddressMode(CreateInfo.addressModeW));
  Descriptor.LodBias = CreateInfo.mipLodBias;
  Descriptor.MinLod = CreateInfo.minLod;
  Descriptor.MaxLod = CreateInfo.maxLod;
  // (Roadmap K6g) `samplerFilterMinmax`: default to `WeightedAverage`
  // (ordinary blending, this ICD's only behavior before this roadmap row)
  // unless the application chained a `VkSamplerReductionModeCreateInfo`
  // explicitly requesting `MIN`/`MAX` reduction -- mirrors real Vulkan's
  // own default for this struct's absence (`VkSamplerReductionModeCreateInfo`
  // is `VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE` whenever it isn't
  // chained at all).
  Descriptor.ReductionMode =
      static_cast<uint32_t>(SamplerReductionMode::WeightedAverage);
  for (const auto *Base =
           static_cast<const VkBaseInStructure *>(CreateInfo.pNext);
       Base; Base = Base->pNext) {
    if (Base->sType == VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO) {
      auto *Info = reinterpret_cast<const VkSamplerYcbcrConversionInfo *>(Base);
      if (Info->conversion)
        Conversion =
            fromHandle<SamplerYcbcrConversion>(Info->conversion)->info();
      continue;
    }
    if (Base->sType != VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO)
      continue;
    const auto *ReductionInfo =
        reinterpret_cast<const VkSamplerReductionModeCreateInfo *>(Base);
    switch (ReductionInfo->reductionMode) {
    case VK_SAMPLER_REDUCTION_MODE_MIN:
      Descriptor.ReductionMode = static_cast<uint32_t>(SamplerReductionMode::Min);
      break;
    case VK_SAMPLER_REDUCTION_MODE_MAX:
      Descriptor.ReductionMode = static_cast<uint32_t>(SamplerReductionMode::Max);
      break;
    case VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE:
    default:
      Descriptor.ReductionMode =
          static_cast<uint32_t>(SamplerReductionMode::WeightedAverage);
      break;
    }
  }

  uint32_t Flags = 0;
  if (CreateInfo.compareEnable) {
    Flags |= FEME_SAMPLER_COMPARE_ENABLE;
    Descriptor.CompareFunc =
        static_cast<uint32_t>(mapCompareOp(CreateInfo.compareOp));
  }
  if (CreateInfo.anisotropyEnable) {
    Flags |= FEME_SAMPLER_ANISOTROPY_ENABLE;
    Descriptor.MaxAnisotropy = CreateInfo.maxAnisotropy;
  }
  if (CreateInfo.unnormalizedCoordinates)
    Flags |= FEME_SAMPLER_UNNORMALIZED_COORDINATES;
  Descriptor.Flags = Flags;
  mapBorderColor(CreateInfo.borderColor, Descriptor.BorderColor);
}

namespace feme::vulkan {

/// The `VkSampleCountFlags` mask `pCreateInfo->samples` must intersect for
/// \p Usage and (if known) \p Format, mirroring how real Vulkan intersects
/// the per-usage sample-count limits (`VkPhysicalDeviceLimits`'
/// `sampledImageColorSampleCounts`/`sampledImageDepthSampleCounts`/
/// `sampledImageStencilSampleCounts`/`storageImageSampleCounts`/
/// `framebufferColorSampleCounts`/`framebufferDepthSampleCounts`/
/// `framebufferStencilSampleCounts`) -- see `vktApiFeatureInfo.cpp`'s own
/// `getRequiredOptimalTilingSampleCounts`, whose per-usage/per-format-class
/// branching this mirrors exactly. An image whose usage names none of
/// these (e.g. transfer-only) is conservatively restricted to
/// `VK_SAMPLE_COUNT_1_BIT`: nothing downstream (copy, shader, render target)
/// needs more than one sample for such an image, so there is no limit field
/// to honestly report a wider mask from. Exposed (roadmap E24) so
/// `vkGetPhysicalDeviceImageFormatProperties` (EntryPoints.cpp) reports the
/// same `sampleCounts` mask `vkCreateImage` itself actually honors, rather
/// than a second, independently-maintained guess.
///
/// (Roadmap H8f) \p Format used to be ignored entirely here, so a
/// depth/stencil format's `SAMPLED_BIT`/`DEPTH_STENCIL_ATTACHMENT_BIT`
/// usage was always intersected against the *color* limits above --
/// over-reporting up to 8 samples for a sampled-only depth/stencil image
/// (`sampledImageDepthSampleCounts`/`sampledImageStencilSampleCounts` are
/// each `VK_SAMPLE_COUNT_1_BIT` below, honestly reflecting that no
/// per-sample depth/stencil texel fetch exists yet, per this file's own
/// design-intent comment on `PhysicalDeviceInfo.cpp`'s sample-count
/// fields) rather than the correct, tighter mask. A combined
/// depth+stencil format (`D24_UNORM_S8_UINT`) narrows by *both* limits,
/// matching the CTS reference algorithm's own `hasDepthComp`/
/// `hasStencilComp` (not mutually exclusive).
/// `sampledImageIntegerSampleCounts`/ `framebufferIntegerColorSampleCounts` are
/// deliberately not distinguished from their non-integer counterparts here:
/// this device's own `PhysicalDeviceInfo.cpp`/`EntryPoints.cpp` set every one
/// of those four fields to the identical `1|2|4|8` mask (no format-specific
/// hardware limitation exists), so branching on
/// `isIntegerColorAttachmentFormat` here could not change any reported result.
VkSampleCountFlags
supportedSampleCounts(const PhysicalDeviceInfo &Info, VkImageUsageFlags Usage,
                      std::optional<feme::cpu::ResourceFormat> Format) {
  const VkPhysicalDeviceLimits &Limits = Info.Properties.limits;
  bool HasDepth = Format && isSupportedDepthAttachmentFormat(*Format);
  bool HasStencil = Format && isSupportedStencilAttachmentFormat(*Format);
  VkSampleCountFlags Mask = ~VkSampleCountFlags(0);
  bool Constrained = false;
  // (Roadmap L245) Multisampling is fundamentally a render-target
  // capability: real hardware only supports creating a multisample image
  // of a format it can actually render to (a `VK_FORMAT_FEATURE_COLOR_
  // ATTACHMENT_BIT`/`_DEPTH_STENCIL_ATTACHMENT_BIT`-supporting format),
  // regardless of which `usage` bits the particular query at hand asks
  // for -- `dEQP-VK.api.info.image_format_properties{,2}.*` (see
  // `vktApiFeatureInfo.cpp`'s `getRequiredOptimalTilingSampleCounts`
  // caller) enforces exactly `VK_SAMPLE_COUNT_1_BIT` for any format
  // lacking both attachment features, even for a `SAMPLED_BIT`/
  // `STORAGE_BIT`-only query. Previously this intersected `Usage` against
  // the per-usage limits below unconditionally, over-reporting up to 8
  // samples for e.g. a `SAMPLED_BIT`-only `A2B10G10R10_SINT_PACK32` image
  // (an integer format with no `COLOR_ATTACHMENT`/`INPUT_ATTACHMENT`
  // feature bits on this device at all) purely because
  // `sampledImageColorSampleCounts` itself is `1|2|4|8`.
  if (Format) {
    VkFormatFeatureFlags Features = formatFeatureFlags(*Format);
    if (!(Features & (VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                      VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)))
      return VkSampleCountFlags(VK_SAMPLE_COUNT_1_BIT);
  }
  if (Usage & VK_IMAGE_USAGE_SAMPLED_BIT) {
    if (HasDepth)
      Mask &= Limits.sampledImageDepthSampleCounts;
    if (HasStencil)
      Mask &= Limits.sampledImageStencilSampleCounts;
    if (!HasDepth && !HasStencil)
      Mask &= Limits.sampledImageColorSampleCounts;
    Constrained = true;
  }
  if (Usage & VK_IMAGE_USAGE_STORAGE_BIT) {
    Mask &= Limits.storageImageSampleCounts;
    Constrained = true;
  }
  if (Usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) {
    Mask &= Limits.framebufferColorSampleCounts;
    Constrained = true;
  }
  if (Usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) {
    if (HasDepth)
      Mask &= Limits.framebufferDepthSampleCounts;
    if (HasStencil)
      Mask &= Limits.framebufferStencilSampleCounts;
    if (!HasDepth && !HasStencil)
      Mask &= Limits.framebufferDepthSampleCounts &
              Limits.framebufferStencilSampleCounts;
    Constrained = true;
  }
  // (Roadmap L311) `VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT` is itself a
  // render-pass-attachment usage -- an image bound as a subpass input
  // attachment is read during rendering exactly like a color/depth-
  // stencil attachment is written, so it is bound by the very same
  // `framebuffer*SampleCounts` limits, not left unconstrained. Before
  // this fix, an image created with *only* `INPUT_ATTACHMENT_BIT` (plus
  // any non-attachment usage like `TRANSFER_SRC_BIT`/`_DST_BIT`, and
  // deliberately no `COLOR_ATTACHMENT_BIT`/`DEPTH_STENCIL_ATTACHMENT_BIT`
  // of its own -- a legal combination: a subpass may read an attachment
  // written by an earlier pass without this pass writing it too) matched
  // none of the branches above, left `Constrained` false, and fell
  // through to the unconditional `VK_SAMPLE_COUNT_1_BIT`-only return --
  // wrongly rejecting any multisample request for it, even though this
  // device's own `framebufferColorSampleCounts`/`framebufferDepth
  // SampleCounts`/`framebufferStencilSampleCounts` are all `1|2|4|8`.
  // Found via `dEQP-VK.api.copy_and_blit.{copy_commands2,dedicated_
  // allocation}.resolve_image.whole_copy_before_resolving_no_cab.*`,
  // whose own intermediate "no barrier" copy-destination image uses
  // exactly this `TRANSFER_SRC_BIT | TRANSFER_DST_BIT |
  // INPUT_ATTACHMENT_BIT` combination at 2/4/8 samples.
  if (Usage & VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT) {
    if (HasDepth)
      Mask &= Limits.framebufferDepthSampleCounts;
    if (HasStencil)
      Mask &= Limits.framebufferStencilSampleCounts;
    if (!HasDepth && !HasStencil)
      Mask &= Limits.framebufferColorSampleCounts;
    Constrained = true;
  }
  return Constrained ? Mask : VkSampleCountFlags(VK_SAMPLE_COUNT_1_BIT);
}

/// Returns whether \p CreateInfo's shape (flags/samples/mips/array layers)
/// is one this ICD can create -- split out from the rest of the format
/// check so `vkCreateImage` can keep reporting the more specific
/// `VK_ERROR_FORMAT_NOT_SUPPORTED` for an unmapped format while still
/// sharing this validation with roadmap E4's `VK_KHR_maintenance4`
/// `vkGetDeviceImageMemoryRequirements`/
/// `vkGetDeviceImageSparseMemoryRequirements`, which report their result
/// through a `void`-returning entrypoint with no error code of their own,
/// and (roadmap E24) `vkGetPhysicalDeviceImageFormatProperties`
/// (EntryPoints.cpp), which needs the same shape check to decide whether a
/// `format`/`type`/`tiling`/`usage`/`flags` combination is supported at all.
/// A multisample `samples` is accepted at the object-model level -- see
/// Image.h's file comment -- as long as it is one this device's limits
/// actually advertise for the image's usage and (roadmap H8f) \p Format's
/// depth/stencil-ness (`supportedSampleCounts`); every other image
/// continues to require exactly one sample, same as before multisample
/// support existed.
bool isValidImageShape(const VkImageCreateInfo &CreateInfo,
                       const PhysicalDeviceInfo &Info,
                       std::optional<feme::cpu::ResourceFormat> Format) {
  if (Format && isYcbcrFormat(*Format)) {
    if (CreateInfo.imageType != VK_IMAGE_TYPE_2D || CreateInfo.mipLevels != 1 ||
        CreateInfo.arrayLayers != 1 ||
        CreateInfo.samples != VK_SAMPLE_COUNT_1_BIT ||
        (CreateInfo.flags & (VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT |
                             VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT)) ||
        (CreateInfo.usage &
         ~(VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
           VK_IMAGE_USAGE_TRANSFER_DST_BIT)))
      return false;
  }
  // No sparse binding (see "V5: Images and sampling"'s scope).
  // Roadmap L239: `VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT` is now accepted
  // alongside the pre-existing `VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT` --
  // Vulkan scopes it to a `VK_IMAGE_TYPE_3D` image only (a
  // `VK_IMAGE_VIEW_TYPE_2D`/`_2D_ARRAY` view backed by one addresses depth
  // slices as if they were array layers, see `effectiveViewLayerCount`'s
  // own comment), so it is rejected below for any other image type rather
  // than here.
  // Roadmap L235/L244: `VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT` (a view may
  // use any format-compatible-class format, not only the image's own) and
  // `VK_IMAGE_CREATE_EXTENDED_USAGE_BIT` (a view's own usage need not be a
  // subset of the image's declared usage) are also now accepted -- neither
  // needs any further behavioral change elsewhere in this ICD:
  // `vkCreateImageView` already never validates a view's format against
  // the image's own format at all (any mapped `VkFormat` is accepted
  // unconditionally, effectively already "mutable" regardless of this
  // flag), and no draw-time code path validates a view's usage against
  // `Image::usage()` either (effectively already "extended" regardless of
  // this flag) -- so accepting both flags at creation time is sufficient,
  // with no risk of now-silently-wrong behavior for either.
  // (Roadmap L355) `VK_IMAGE_CREATE_ALIAS_BIT` promises the application
  // will bind this image's memory range to the same bytes another
  // resource is also bound to (and takes responsibility for the data
  // races/undefined-content consequences of reading one while writing the
  // other). `Image::data()` is pure pointer arithmetic into its bound
  // `DeviceMemory`'s own storage, with no per-image exclusive-ownership
  // bookkeeping that aliasing could violate, so accepting it needs no
  // further behavioral change here, mirroring `MUTABLE_FORMAT_BIT`/
  // `EXTENDED_USAGE_BIT`'s own "already effectively supported" precedent
  // immediately above.
  if (CreateInfo.flags &
      ~VkImageCreateFlags(VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT |
                          VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT |
                          VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT |
                          VK_IMAGE_CREATE_EXTENDED_USAGE_BIT |
                          VK_IMAGE_CREATE_ALIAS_BIT))
    return false;
  if ((CreateInfo.flags & VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT) &&
      CreateInfo.imageType != VK_IMAGE_TYPE_3D)
    return false;
  if (!(CreateInfo.samples &
        supportedSampleCounts(Info, CreateInfo.usage, Format)))
    return false;
  if (CreateInfo.mipLevels == 0 || CreateInfo.arrayLayers == 0)
    return false;
  if (CreateInfo.imageType == VK_IMAGE_TYPE_3D && CreateInfo.arrayLayers != 1)
    return false;
  // A multisample image is only ever a flat 2D render-target-shaped
  // resource in real Vulkan (`VUID-VkImageCreateInfo-samples-02257`): no
  // mips, and 2D only.
  if (CreateInfo.samples != VK_SAMPLE_COUNT_1_BIT &&
      (CreateInfo.imageType != VK_IMAGE_TYPE_2D || CreateInfo.mipLevels != 1))
    return false;
  return true;
}

VKAPI_ATTR VkResult VKAPI_CALL
vkCreateImage(VkDevice device, const VkImageCreateInfo *pCreateInfo,
              const VkAllocationCallbacks *pAllocator, VkImage *pImage) {
  const PhysicalDeviceInfo &Info =
      fromHandle<Device>(device)->getPhysicalDevice().getInfo();
  // (Roadmap H8f) Mapped before the shape check now, purely so
  // `isValidImageShape`'s own sample-count narrowing knows this format's
  // depth/stencil-ness -- an unmapped format still fails with the more
  // specific `VK_ERROR_FORMAT_NOT_SUPPORTED` below, not
  // `VK_ERROR_INITIALIZATION_FAILED`, matching the exact precedence this
  // function had before this row.
  std::optional<feme::cpu::ResourceFormat> Format =
      mapVkFormat(pCreateInfo->format);
  if (!isValidImageShape(*pCreateInfo, Info, Format))
    return VK_ERROR_INITIALIZATION_FAILED;
  if (!Format)
    return VK_ERROR_FORMAT_NOT_SUPPORTED;
  // Roadmap E22: a block-compressed `*Format` is no longer rejected here --
  // `blockPointer` (Image.h) and its `CommandBuffer.cpp`/`ImageOps.cpp`
  // callers now address one, the last piece `computeSubresourceLayouts`'
  // own E20 block-layout rework above was waiting on (see this file's own
  // header comment).
  feme::cpu::ImageDimension Dimension =
      mapImageDimension(pCreateInfo->imageType, pCreateInfo->arrayLayers);

  Allocator Alloc(pAllocator);
  Image *Obj = Alloc.create<Image>(
      VK_SYSTEM_ALLOCATION_SCOPE_OBJECT, pCreateInfo->imageType, Dimension,
      *Format, pCreateInfo->extent.width, pCreateInfo->extent.height,
      pCreateInfo->extent.depth, pCreateInfo->mipLevels,
      pCreateInfo->arrayLayers, static_cast<uint32_t>(pCreateInfo->samples),
      pCreateInfo->usage);
  if (!Obj)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  *pImage = toHandle<VkImage>(Obj);
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vkDestroyImage(
    VkDevice, VkImage image, const VkAllocationCallbacks *pAllocator) {
  if (!image)
    return;
  Image *Img = fromHandle<Image>(image);
  // (Roadmap L410) See `vkDestroyPipeline`'s identical comment
  // (`Pipeline.cpp`, `L409`) -- defers freeing `Img` until every
  // `QueueExecutor` task that ever referenced it (as a copy source/
  // destination, a layout-barrier target, or via a still-live `ImageView`)
  // has finished running.
  if (!Img->requestDestroy(pAllocator))
    return;
  Allocator(pAllocator).destroy(Img);
}

namespace {

/// Fills \p Reqs for a `TotalSize`-byte image, mirroring Buffer.cpp's
/// `computeBufferMemoryRequirements`: only memory type 0 exists, and the
/// alignment tracks this ICD's own host allocation granularity since there
/// is no real tiling requirement to report (see Image.h's file comment).
/// Shared by the live `vkGetImageMemoryRequirements(2)` entrypoints (an
/// already-created `Image`'s own `sizeInBytes()`) and roadmap E4's
/// info-only `vkGetDeviceImageMemoryRequirements`.
void fillImageMemoryRequirements(VkDeviceSize TotalSize,
                                 const PhysicalDeviceInfo &Info,
                                 VkMemoryRequirements &Reqs) {
  Reqs.size = TotalSize;
  Reqs.alignment = Info.Properties.limits.minMemoryMapAlignment;
  Reqs.memoryTypeBits = 0x1;
}

} // namespace

/// Computes a `VkImageCreateInfo`'s total packed byte size, without ever
/// constructing an `Image` -- the same `computeSubresourceLayouts` helper
/// `Image`'s own constructor calls, given \p Format's block layout (see
/// Image.h's file comment on why tiling is not distinguished). Exposed
/// (roadmap E24) so `vkGetPhysicalDeviceImageFormatProperties`
/// (EntryPoints.cpp) can report a real `VkImageFormatProperties::
/// maxResourceSize` for the maximal shape it validates through
/// `isValidImageShape`/`supportedSampleCounts` above.
VkDeviceSize computeImageCreateInfoSize(const VkImageCreateInfo &CreateInfo,
                                        feme::cpu::ResourceFormat Format) {
  if (isYcbcrFormat(Format)) {
    auto Planes = computePlaneLayouts(Format, CreateInfo.extent.width,
                                      CreateInfo.extent.height);
    unsigned Last = Format == ResourceFormat::G8_B8R8_2PLANE_420_UNORM ? 1 : 2;
    return Planes[Last].Offset + Planes[Last].SlicePitch;
  }
  return computeSubresourceLayouts(
             CreateInfo.imageType, CreateInfo.extent.width,
             CreateInfo.extent.height, CreateInfo.extent.depth,
             CreateInfo.mipLevels, CreateInfo.arrayLayers,
             static_cast<uint32_t>(CreateInfo.samples), blockWidth(Format),
             blockHeight(Format), bytesPerBlock(Format))
      .second;
}

ImageSubresourceLayout computeImageCreateInfoSubresourceLayout(
    const VkImageCreateInfo &CreateInfo, feme::cpu::ResourceFormat Format,
    uint32_t MipLevel, uint32_t ArrayLayer, VkImageAspectFlags Aspect) {
  if (isYcbcrFormat(Format)) {
    auto Planes = computePlaneLayouts(Format, CreateInfo.extent.width,
                                      CreateInfo.extent.height);
    const auto &L = Planes[aspectPlane(Aspect)];
    return {L.Offset, L.SlicePitch, L.RowPitch, L.SlicePitch, 0};
  }
  std::vector<FemeImageSubresourceLayout> Layouts =
      computeSubresourceLayouts(
          CreateInfo.imageType, CreateInfo.extent.width,
          CreateInfo.extent.height, CreateInfo.extent.depth,
          CreateInfo.mipLevels, CreateInfo.arrayLayers,
          static_cast<uint32_t>(CreateInfo.samples), blockWidth(Format),
          blockHeight(Format), bytesPerBlock(Format))
          .first;
  return computeSubresourceLayout(CreateInfo.imageType, CreateInfo.extent.depth,
                                  Layouts[MipLevel], MipLevel, ArrayLayer);
}

VKAPI_ATTR void VKAPI_CALL vkGetImageMemoryRequirements(
    VkDevice device, VkImage image, VkMemoryRequirements *pMemoryRequirements) {
  const PhysicalDeviceInfo &Info =
      fromHandle<Device>(device)->getPhysicalDevice().getInfo();
  fillImageMemoryRequirements(fromHandle<Image>(image)->sizeInBytes(), Info,
                              *pMemoryRequirements);
}

VKAPI_ATTR void VKAPI_CALL vkGetImageMemoryRequirements2(
    VkDevice device, const VkImageMemoryRequirementsInfo2 *pInfo,
    VkMemoryRequirements2 *pMemoryRequirements) {
  const PhysicalDeviceInfo &Info =
      fromHandle<Device>(device)->getPhysicalDevice().getInfo();
  fillImageMemoryRequirements(fromHandle<Image>(pInfo->image)->sizeInBytes(),
                              Info, pMemoryRequirements->memoryRequirements);
  fillMemoryRequirements2PNextChain(pMemoryRequirements->pNext);
}

// (Roadmap L236(a)) `vkGetImageSparseMemoryRequirements(2)`: per spec, "If
// the image was not created with `VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT`
// then `pSparseMemoryRequirementCount` will be zero" -- `isValidImageShape`
// above already rejects that bit (and `_SPARSE_ALIASED_BIT`/
// `_SPARSE_BINDING_BIT`) for every image this ICD can ever create, so
// zero is not merely an expedient stub here, it is the only value the
// spec permits any live `VkImage` of this ICD's to ever report.
VKAPI_ATTR void VKAPI_CALL vkGetImageSparseMemoryRequirements(
    VkDevice, VkImage, uint32_t *pSparseMemoryRequirementCount,
    VkSparseImageMemoryRequirements *) {
  *pSparseMemoryRequirementCount = 0;
}

VKAPI_ATTR void VKAPI_CALL vkGetImageSparseMemoryRequirements2(
    VkDevice, const VkImageSparseMemoryRequirementsInfo2 *,
    uint32_t *pSparseMemoryRequirementCount,
    VkSparseImageMemoryRequirements2 *) {
  *pSparseMemoryRequirementCount = 0;
}

/// (roadmap E4) `VK_KHR_maintenance4`: computes a `VkImage`'s memory
/// requirements from its `VkImageCreateInfo` alone, without ever creating
/// the image -- shares `isValidImageShape`/`computeImageCreateInfoSize`
/// with `vkCreateImage`'s own validation/sizing and
/// `fillImageMemoryRequirements` with the live
/// `vkGetImageMemoryRequirements(2)` entrypoints above. An unsupported shape or
/// format is reported as an all-zero result: unlike `vkCreateImage`, this
/// entrypoint returns no `VkResult` to report such a `VkImageCreateInfo` as
/// invalid through.
VKAPI_ATTR void VKAPI_CALL vkGetDeviceImageMemoryRequirements(
    VkDevice device, const VkDeviceImageMemoryRequirements *pInfo,
    VkMemoryRequirements2 *pMemoryRequirements) {
  const PhysicalDeviceInfo &Info =
      fromHandle<Device>(device)->getPhysicalDevice().getInfo();
  const VkImageCreateInfo &CreateInfo = *pInfo->pCreateInfo;
  std::optional<feme::cpu::ResourceFormat> Format =
      mapVkFormat(CreateInfo.format);
  if (!isValidImageShape(CreateInfo, Info, Format) || !Format) {
    pMemoryRequirements->memoryRequirements = VkMemoryRequirements{};
  } else {
    fillImageMemoryRequirements(computeImageCreateInfoSize(CreateInfo, *Format),
                                Info, pMemoryRequirements->memoryRequirements);
  }
  fillMemoryRequirements2PNextChain(pMemoryRequirements->pNext);
}

/// Fills \p pLayout from \p L, sharing the field mapping between the live
/// `vkGetImageSubresourceLayout` and info-only
/// `vkGetDeviceImageSubresourceLayoutKHR` entrypoints below.
static void fillSubresourceLayout(const ImageSubresourceLayout &L,
                                  VkSubresourceLayout &pLayout) {
  pLayout.offset = L.Offset;
  pLayout.size = L.Size;
  pLayout.rowPitch = L.RowPitch;
  pLayout.arrayPitch = L.ArrayPitch;
  pLayout.depthPitch = L.DepthPitch;
}

/// (Roadmap H98) `VK_EXT_host_image_copy`'s `VkSubresourceHostMemcpySize`:
/// the byte size the application must allocate to receive (or supply, for
/// a `VK_HOST_IMAGE_COPY_MEMCPY_BIT` copy) one subresource's worth of
/// tightly-packed host-side data, chained onto `vkGetImageSubresourceLayout2`/
/// `vkGetDeviceImageSubresourceLayoutKHR`'s own `pNext`. This driver's own
/// `ImageSubresourceLayout::Size` (the same value `fillSubresourceLayout`
/// reports as `VkSubresourceLayout::size`) already *is* exactly that byte
/// count -- a `VK_HOST_IMAGE_COPY_MEMCPY_BIT` region always names a single
/// `(mipLevel, arrayLayer)` subresource, matching `Size`'s own "one array
/// layer's own byte range" definition -- so no new computation is needed,
/// only wiring this struct up to read it. Left unfilled (as it was before
/// this fix), `size` stays whatever `VkSubresourceHostMemcpySize`'s own
/// caller-side zero-initialization left it at: the real CTS shape this
/// fixes (`vktImageHostImageCopyTests.cpp`'s own `MEMCPY` action) sizes its
/// host buffer directly from this field
/// (`std::vector<uint8_t> data((size_t)subresourceHostMemcpySize.size)`),
/// so a silently-zero `size` allocates a zero-byte buffer whose `.data()`
/// may be null, then hands that null pointer straight to
/// `vkCopyImageToMemory`/`vkCopyMemoryToImage` as `pHostPointer` --
/// `feme::vulkan::copyBufferImageRegion` then crashes with a bare
/// `SIGSEGV` inside its own `std::memcpy`, dereferencing that null
/// pointer.
static void fillSubresourceLayout2PNextChain(const ImageSubresourceLayout &L,
                                             void *PNext) {
  for (auto *Base = static_cast<VkBaseOutStructure *>(PNext); Base;
       Base = Base->pNext) {
    if (Base->sType != VK_STRUCTURE_TYPE_SUBRESOURCE_HOST_MEMCPY_SIZE)
      continue;
    reinterpret_cast<VkSubresourceHostMemcpySize *>(Base)->size = L.Size;
  }
}

VKAPI_ATTR void VKAPI_CALL vkGetImageSubresourceLayout(
    VkDevice, VkImage image, const VkImageSubresource *pSubresource,
    VkSubresourceLayout *pLayout) {
  fillSubresourceLayout(fromHandle<Image>(image)->subresourceLayout(
                            pSubresource->mipLevel, pSubresource->arrayLayer,
                            pSubresource->aspectMask),
                        *pLayout);
}

/// `VK_KHR_maintenance5`'s `pNext`-extensible counterpart to
/// `vkGetImageSubresourceLayout` above, for a live image.
VKAPI_ATTR void VKAPI_CALL vkGetImageSubresourceLayout2KHR(
    VkDevice, VkImage image, const VkImageSubresource2 *pSubresource,
    VkSubresourceLayout2 *pLayout) {
  ImageSubresourceLayout Layout = fromHandle<Image>(image)->subresourceLayout(
      pSubresource->imageSubresource.mipLevel,
      pSubresource->imageSubresource.arrayLayer,
      pSubresource->imageSubresource.aspectMask);
  fillSubresourceLayout(Layout, pLayout->subresourceLayout);
  fillSubresourceLayout2PNextChain(Layout, pLayout->pNext);
}

/// `VK_KHR_maintenance5`: the info-only counterpart to
/// `vkGetImageSubresourceLayout2KHR` above, computed from a
/// `VkImageCreateInfo` alone (mirroring `vkGetDeviceImageMemoryRequirements`'s
/// own relationship to `vkGetImageMemoryRequirements`). An unsupported
/// format reports an all-zero layout, the same convention
/// `vkGetDeviceImageMemoryRequirements` uses.
VKAPI_ATTR void VKAPI_CALL vkGetDeviceImageSubresourceLayoutKHR(
    VkDevice, const VkDeviceImageSubresourceInfo *pInfo,
    VkSubresourceLayout2 *pLayout) {
  const VkImageCreateInfo &CreateInfo = *pInfo->pCreateInfo;
  const VkImageSubresource &Subresource = pInfo->pSubresource->imageSubresource;
  std::optional<feme::cpu::ResourceFormat> Format =
      mapVkFormat(CreateInfo.format);
  if (!Format) {
    pLayout->subresourceLayout = VkSubresourceLayout{};
    return;
  }
  ImageSubresourceLayout Layout = computeImageCreateInfoSubresourceLayout(
      CreateInfo, *Format, Subresource.mipLevel, Subresource.arrayLayer,
      Subresource.aspectMask);
  fillSubresourceLayout(Layout, pLayout->subresourceLayout);
  fillSubresourceLayout2PNextChain(Layout, pLayout->pNext);
}

// (roadmap L412) Thin core-named aliases: both commands above are
// promoted to core by 1.4 (this driver's advertised `apiVersion`), so
// `dEQP-VK.api.version_check.entry_points` resolves each plain name
// through `vkGetDeviceProcAddr` too, not only the `KHR`-suffixed one.
VKAPI_ATTR void VKAPI_CALL
vkGetImageSubresourceLayout2(VkDevice device, VkImage image,
                            const VkImageSubresource2 *pSubresource,
                            VkSubresourceLayout2 *pLayout) {
  feme::vulkan::vkGetImageSubresourceLayout2KHR(device, image, pSubresource,
                                                pLayout);
}

VKAPI_ATTR void VKAPI_CALL
vkGetDeviceImageSubresourceLayout(VkDevice device,
                                 const VkDeviceImageSubresourceInfo *pInfo,
                                 VkSubresourceLayout2 *pLayout) {
  feme::vulkan::vkGetDeviceImageSubresourceLayoutKHR(device, pInfo, pLayout);
}

/// (roadmap E4) `VK_KHR_maintenance4`: no sparse residency is supported
/// (see "Initial Non-Goals"), mirroring
/// `vkGetPhysicalDeviceSparseImageFormatProperties`'s own empty result --
/// no `VkImageCreateInfo` ever reports a sparse memory requirement.
VKAPI_ATTR void VKAPI_CALL vkGetDeviceImageSparseMemoryRequirements(
    VkDevice, const VkDeviceImageMemoryRequirements *,
    uint32_t *pSparseMemoryRequirementCount,
    VkSparseImageMemoryRequirements2 *) {
  *pSparseMemoryRequirementCount = 0;
}

VKAPI_ATTR VkResult VKAPI_CALL vkBindImageMemory(VkDevice, VkImage image,
                                                 VkDeviceMemory memory,
                                                 VkDeviceSize memoryOffset) {
  fromHandle<Image>(image)->bind(fromHandle<DeviceMemory>(memory),
                                 memoryOffset);
  return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
vkBindImageMemory2(VkDevice device, uint32_t bindInfoCount,
                   const VkBindImageMemoryInfo *pBindInfos) {
  for (uint32_t I = 0; I != bindInfoCount; ++I) {
    feme::vulkan::vkBindImageMemory(device, pBindInfos[I].image,
                                    pBindInfos[I].memory,
                                    pBindInfos[I].memoryOffset);
    // (roadmap L355) `VK_KHR_maintenance6`'s `VkBindMemoryStatusKHR`: each
    // bind info may chain one, letting the caller recover a *per-binding*
    // result from a batched call rather than only the aggregate
    // `VkResult` this function itself returns. This ICD's own
    // `bindImageMemory` has no failure path (see its own comment), so
    // every chained status is unconditionally `VK_SUCCESS` -- but it must
    // still be written: left untouched, CTS's own pre-seeded
    // `VK_ERROR_UNKNOWN` sentinel (used to detect "driver never wrote
    // this") survives and is reported as a spurious failure.
    for (const auto *Base =
             static_cast<const VkBaseInStructure *>(pBindInfos[I].pNext);
         Base; Base = Base->pNext) {
      if (Base->sType == VK_STRUCTURE_TYPE_BIND_MEMORY_STATUS_KHR) {
        const auto *Status =
            reinterpret_cast<const VkBindMemoryStatusKHR *>(Base);
        if (Status->pResult)
          *Status->pResult = VK_SUCCESS;
      }
    }
  }
  return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
vkCreateImageView(VkDevice, const VkImageViewCreateInfo *pCreateInfo,
                  const VkAllocationCallbacks *pAllocator, VkImageView *pView) {
  auto *Img = fromHandle<Image>(pCreateInfo->image);
  std::optional<feme::cpu::ResourceFormat> Format =
      mapVkFormat(pCreateInfo->format);
  if (!Format)
    return VK_ERROR_FORMAT_NOT_SUPPORTED;

  const VkImageSubresourceRange &Range = pCreateInfo->subresourceRange;
  uint32_t LevelCount = Range.levelCount == VK_REMAINING_MIP_LEVELS
                            ? Img->mipLevels() - Range.baseMipLevel
                            : Range.levelCount;
  // Roadmap L239: `effectiveViewLayerCount` resolves against this view's
  // own `pCreateInfo->viewType` -- a `VK_IMAGE_VIEW_TYPE_2D`/`_2D_ARRAY`
  // view of a `VK_IMAGE_TYPE_3D` image addresses depth slices here, not
  // real array layers (which a 3D image always has exactly one of) -- see
  // that function's own comment.
  uint32_t ViewLayers = effectiveViewLayerCount(*Img, pCreateInfo->viewType);
  uint32_t LayerCount = Range.layerCount == VK_REMAINING_ARRAY_LAYERS
                            ? ViewLayers - Range.baseArrayLayer
                            : Range.layerCount;
  if (Range.baseMipLevel + LevelCount > Img->mipLevels() ||
      Range.baseArrayLayer + LayerCount > ViewLayers)
    return VK_ERROR_INITIALIZATION_FAILED;

  std::optional<VkSamplerYcbcrConversionCreateInfo> Conversion;
  for (auto *Base = static_cast<const VkBaseInStructure *>(pCreateInfo->pNext);
       Base; Base = Base->pNext)
    if (Base->sType == VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO) {
      auto *Info = reinterpret_cast<const VkSamplerYcbcrConversionInfo *>(Base);
      if (Info->conversion)
        Conversion =
            fromHandle<SamplerYcbcrConversion>(Info->conversion)->info();
    }
  if (Conversion &&
      (LevelCount != 1 || LayerCount != 1 || Img->type() != VK_IMAGE_TYPE_2D ||
       Conversion->format != pCreateInfo->format))
    return VK_ERROR_FORMAT_NOT_SUPPORTED;

  Allocator Alloc(pAllocator);
  ImageView *Obj = Alloc.create<ImageView>(
      VK_SYSTEM_ALLOCATION_SCOPE_OBJECT, Img, pCreateInfo->viewType, *Format,
      Range, pCreateInfo->components, Conversion);
  if (!Obj)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  *pView = toHandle<VkImageView>(Obj);
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vkDestroyImageView(
    VkDevice, VkImageView imageView, const VkAllocationCallbacks *pAllocator) {
  if (!imageView)
    return;
  ImageView *View = fromHandle<ImageView>(imageView);
  // (Roadmap L410) See `vkDestroyImage`'s comment just above -- defers
  // freeing `View` until every `QueueExecutor` task that ever referenced it
  // (as a render-pass/dynamic-rendering attachment) has finished running.
  if (!View->requestDestroy(pAllocator))
    return;
  Allocator(pAllocator).destroy(View);
}

VKAPI_ATTR VkResult VKAPI_CALL
vkCreateSampler(VkDevice, const VkSamplerCreateInfo *pCreateInfo,
                const VkAllocationCallbacks *pAllocator, VkSampler *pSampler) {
  // No custom border color (see `mapBorderColor`'s comment): this ICD
  // advertises no `VK_EXT_customBorderColor`/`VK_EXT_border_color_swizzle`.
  if (pCreateInfo->borderColor == VK_BORDER_COLOR_FLOAT_CUSTOM_EXT ||
      pCreateInfo->borderColor == VK_BORDER_COLOR_INT_CUSTOM_EXT)
    return VK_ERROR_FEATURE_NOT_PRESENT;
  // Neither extension's own `pNext` struct is meaningful without its
  // extension enabled either -- reject a chained
  // `VkSamplerCustomBorderColorCreateInfoEXT`/
  // `VkSamplerBorderColorComponentMappingCreateInfoEXT` explicitly rather
  // than silently ignoring it the way an unrecognized `pNext` struct
  // normally is (see e.g. `fillProperties2Chain`'s comment in
  // EntryPoints.cpp): an application that chained one believing either
  // extension were supported would otherwise get a sampler that silently
  // ignores its custom border color/component swizzle, not a diagnosable
  // failure.
  for (const auto *Base =
           static_cast<const VkBaseInStructure *>(pCreateInfo->pNext);
       Base; Base = Base->pNext) {
    if (Base->sType ==
            VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT ||
        Base->sType ==
            VK_STRUCTURE_TYPE_SAMPLER_BORDER_COLOR_COMPONENT_MAPPING_CREATE_INFO_EXT)
      return VK_ERROR_FEATURE_NOT_PRESENT;
  }

  Allocator Alloc(pAllocator);
  Sampler *Obj =
      Alloc.create<Sampler>(VK_SYSTEM_ALLOCATION_SCOPE_OBJECT, *pCreateInfo);
  if (!Obj)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  *pSampler = toHandle<VkSampler>(Obj);
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vkDestroySampler(
    VkDevice, VkSampler sampler, const VkAllocationCallbacks *pAllocator) {
  if (!sampler)
    return;
  // (roadmap L410) Same deferred-destroy guard as `vkDestroyBufferView`
  // above -- a `Sampler` is reached only through a `DescriptorSet`'s own
  // retain sweep (`Sync.cpp`'s `collectDescriptorSetRefs`).
  auto *Obj = fromHandle<Sampler>(sampler);
  if (!Obj->requestDestroy(pAllocator))
    return;
  Allocator Alloc(pAllocator);
  Alloc.destroy(Obj);
}

VKAPI_ATTR VkResult VKAPI_CALL vkCreateSamplerYcbcrConversion(
    VkDevice, const VkSamplerYcbcrConversionCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkSamplerYcbcrConversion *pYcbcrConversion) {
  auto Format = mapVkFormat(pCreateInfo->format);
  if (!Format || !isYcbcrFormat(*Format))
    return VK_ERROR_FORMAT_NOT_SUPPORTED;
  if (isYcbcrFormat(*Format) &&
      (pCreateInfo->chromaFilter != VK_FILTER_NEAREST ||
       pCreateInfo->xChromaOffset != VK_CHROMA_LOCATION_COSITED_EVEN ||
       pCreateInfo->yChromaOffset != VK_CHROMA_LOCATION_COSITED_EVEN))
    return VK_ERROR_FEATURE_NOT_PRESENT;
  if (pCreateInfo->ycbcrModel <
          VK_SAMPLER_YCBCR_MODEL_CONVERSION_RGB_IDENTITY ||
      pCreateInfo->ycbcrModel > VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_2020 ||
      (pCreateInfo->chromaFilter != VK_FILTER_NEAREST &&
       pCreateInfo->chromaFilter != VK_FILTER_LINEAR))
    return VK_ERROR_FEATURE_NOT_PRESENT;
  Allocator Alloc(pAllocator);
  SamplerYcbcrConversion *Obj = Alloc.create<SamplerYcbcrConversion>(
      VK_SYSTEM_ALLOCATION_SCOPE_OBJECT, *pCreateInfo);
  if (!Obj)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  *pYcbcrConversion = toHandle<VkSamplerYcbcrConversion>(Obj);
  return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vkDestroySamplerYcbcrConversion(
    VkDevice, VkSamplerYcbcrConversion ycbcrConversion,
    const VkAllocationCallbacks *pAllocator) {
  if (!ycbcrConversion)
    return;
  // No deferred-destroy guard needed (unlike `Sampler`'s own, just above):
  // see `SamplerYcbcrConversion`'s own comment (Image.h) -- nothing in
  // this ICD ever binds one to in-flight GPU work.
  Allocator Alloc(pAllocator);
  Alloc.destroy(fromHandle<SamplerYcbcrConversion>(ycbcrConversion));
}

} // namespace feme::vulkan
