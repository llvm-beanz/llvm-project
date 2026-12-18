//===- Image.h - VkImage/VkImageView/VkSampler object model ----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The V5 `VkImage`/`VkImageView`/`VkSampler` object model (see "V5: Images
// and sampling" in feme/docs/FeMeVulkanDesign.md): image memory requirements,
// a packed CPU-side subresource layout (no real hardware tiling exists to
// model, so `VK_IMAGE_TILING_LINEAR` and `_OPTIMAL` resolve to the same
// layout -- see `Image`'s own comment), per-subresource `VkImageLayout`
// bookkeeping, and the `feme::cpu::FemeSamplerDescriptor` a `VkSampler`
// translates to.
//
// As with every other object model file here, only what a real application
// needs to avoid misbehaving is validated (bounds, a supported format,
// binding state); a `VkImageMemoryBarrier`'s layout transition is *tracked*
// but a copy or dispatch does not re-validate that a resource's current
// layout is one the operation permits -- the same "validation layers, not
// this ICD, own precondition checking" precedent every other command here
// follows (see e.g. Buffer.h's `bind`/`isBound` comment and CommandBuffer.h's
// `pipelineBarrier` comment on this ICD's single-threaded, strictly
// sequential execution model).
//
// A multisample image (`samples > VK_SAMPLE_COUNT_1_BIT`) is accepted at the
// object-model level -- every sample of a texel is stored contiguously
// (`FemeImageSubresourceLayout::SampleStride`, R29's own ABI, anticipated
// exactly this), and `vkCmdCopyImage` may copy one whole multisample image
// to another of the same sample count. Nothing can *read* an individual
// sample from a shader or resolve one to single-sample, though: there is no
// render-target/rasterizer path (`VK_QUEUE_GRAPHICS_BIT` is V6+) and no
// `OpImageFetch`-with-sample-index raising yet (R30's own remaining scope).
// A multisample image is therefore only ever useful as an opaque copy
// source/destination today, same as a single-sample one before V5's shader
// consumption gap closes.
//
// Roadmap E20 ("Block-compressed image groundwork + ASTC LDR decode")
// generalized `computeSubresourceLayouts`' per-mip math from a per-texel
// stride to a block-based one (`Format.h`'s `blockWidth`/`blockHeight`/
// `bytesPerBlock`, which fall back to `{1, 1, formatElementSize(Format)}`
// for a non-block-compressed format, so the same formula now covers both).
//
// Roadmap E22 ("ASTC LDR copy/sampling pipeline wiring") finishes the rest:
// `blockPointer` addresses a block-compressed image's storage a whole
// block at a time (`texelPointer`, which still addresses one texel and
// still asserts against a block-compressed `Format`, is meaningless for
// one -- see its own comment), `CommandBuffer.cpp`'s `vkCmdCopyImage`/
// `vkCmdCopyBufferToImage`/`vkCmdCopyImageToBuffer` now use it for a
// block-compressed image's bit-for-bit copy, `ImageOps.cpp`'s
// `runBlitImage` decodes an LDR ASTC source through
// `feme::vulkan::decodeASTCBlock` to resample it (no encoder exists, so a
// block-compressed *destination* is still rejected), and `vkCreateImage`
// no longer rejects a block-compressed `VkFormat` outright. This is
// enough to flip `textureCompressionASTC_LDR` (PhysicalDeviceInfo.cpp)
// from `VK_FALSE` to `VK_TRUE` -- but not to make an ASTC image's shader
// *sampling* path decode real data: `CommandBuffer.cpp`'s
// `materializeImageDescriptor` still hands the CPU runtime
// (`feme/runtime/CPU/FeMeRuntimeCPU.c`) a raw `Image::data()` pointer for
// its own per-texel `femeRTFetchTexel2D` to read directly, and that
// runtime's `femeRTImageFormatElementSize` has no block-compressed case
// (returns 0, so a sample safely reads as all-zero rather than
// misinterpreting compressed bytes as uncompressed ones) -- porting a
// decoder into that separate C runtime module, or bridging it back into
// this C++ one, is genuinely separate follow-up work this milestone's own
// file scope (`Image.{h,cpp}`, `ImageOps.{h,cpp}`) never listed.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_LIB_VULKAN_IMAGE_H
#define FEME_LIB_VULKAN_IMAGE_H

#include "ExecutionLifetime.h"
#include "LiveObjectRegistry.h"
#include "Memory.h"
#include "MemoryBinding.h"
#include "PhysicalDeviceInfo.h"

#include "feme/Image/ViewMaterialization.h"
#include "feme/Target/CPU/RuntimeABI.h"

#include "llvm/ADT/ArrayRef.h"

#include <vulkan/vulkan_core.h>

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

namespace feme::vulkan {

/// The `VkSampleCountFlags` mask a `VkImageCreateInfo::samples` naming
/// \p Usage and (if known) \p Format must intersect to be creatable -- see
/// Image.cpp's own comment. \p Format is `std::nullopt` only for the
/// generic, format-independent shape probe
/// `vkGetPhysicalDeviceImageFormatProperties` (EntryPoints.cpp) runs before
/// it has mapped a `VkFormat` to a `ResourceFormat` at all; every other
/// caller has one by the time it needs a sample-count mask.
VkSampleCountFlags
supportedSampleCounts(const PhysicalDeviceInfo &Info, VkImageUsageFlags Usage,
                      std::optional<feme::cpu::ResourceFormat> Format);

/// Whether \p CreateInfo's shape (flags/samples/mips/array layers) is one
/// this ICD can create -- see Image.cpp's own comment. \p Format only
/// narrows the `samples` check (`supportedSampleCounts` above); every other
/// part of the shape check still does not depend on it, so `std::nullopt`
/// remains a legal way to validate a `format`-independent probe.
bool isValidImageShape(const VkImageCreateInfo &CreateInfo,
                       const PhysicalDeviceInfo &Info,
                       std::optional<feme::cpu::ResourceFormat> Format);

/// \p CreateInfo's total packed byte size for \p Format, without
/// constructing an `Image` -- see Image.cpp's own comment.
VkDeviceSize computeImageCreateInfoSize(const VkImageCreateInfo &CreateInfo,
                                        feme::cpu::ResourceFormat Format);

/// `vkGetImageSubresourceLayout`'s own result shape: the byte layout of one
/// `(MipLevel, ArrayLayer)` subresource. `Size` is one array layer's own
/// byte range for a 2D(-array) image, but the *whole* depth range for a 3D
/// image (since a 3D image has exactly one array layer covering every
/// depth slice) -- matching the real Vulkan spec's own "size of the image
/// subresource" rule for `VkSubresourceLayout`. Shared by `Image::
/// subresourceLayout` (a live, bound image) and
/// `computeImageCreateInfoSubresourceLayout` below (`VK_KHR_maintenance5`'s
/// info-only `vkGetDeviceImageSubresourceLayoutKHR`, mirroring
/// `computeImageCreateInfoSize`'s own relationship to
/// `vkGetDeviceImageMemoryRequirements` above). (WARP roadmap WS0(b))
/// `Image.cpp`'s underlying per-mip layout math now lives in the portable
/// `FeMeImage` library (`feme/Image/SubresourceLayout.h`'s
/// `feme::image::SubresourceLayout`/`computeSubresourceLayout(s)`); this
/// `VkDeviceSize`-typed struct and `computeImageCreateInfoSize`/
/// `computeImageCreateInfoSubresourceLayout` below remain the
/// Vulkan-facing wrappers around it.
struct ImageSubresourceLayout {
  VkDeviceSize Offset;
  VkDeviceSize Size;
  VkDeviceSize RowPitch;
  VkDeviceSize ArrayPitch;
  VkDeviceSize DepthPitch;
};

/// The info-only counterpart to `Image::subresourceLayout`: \p CreateInfo's
/// `(MipLevel, ArrayLayer)` subresource layout for \p Format, without
/// constructing an `Image` -- see `ImageSubresourceLayout`'s own comment.
ImageSubresourceLayout computeImageCreateInfoSubresourceLayout(
    const VkImageCreateInfo &CreateInfo, feme::cpu::ResourceFormat Format,
    uint32_t MipLevel, uint32_t ArrayLayer,
    VkImageAspectFlags Aspect = VK_IMAGE_ASPECT_COLOR_BIT);

/// A `VkImage`. Not dispatchable. Owns the packed subresource layout table
/// (`feme::cpu::FemeImageSubresourceLayout`, one entry per mip level) its
/// bound storage is laid out with, computed once at creation time from the
/// image's dimensions -- see `computeSubresourceLayouts`.
///
/// (Roadmap L410) Inherits `PendingExecutionRefCounted` (see its own file
/// comment, `ExecutionLifetime.h`) for the same reason `Pipeline`/
/// `RenderPass`/`Framebuffer`/`Buffer` do (`L409`/`L410`): `RecordedCommand`
/// captures every `Image *` it references (`SrcImage`/`DstImage`,
/// `ImageBarriers[].Img`, `CommandBuffer.h`) as a raw pointer with no
/// keep-alive, so a `vkDestroyImage` call made right after `vkQueueSubmit`
/// returns, with no wait at all, can otherwise race a still-pending
/// `QueueExecutor` task's own read of it.
class Image : public PendingExecutionRefCounted,
              public LiveObjectTracked<Image> {
public:
  Image(VkImageType Type, feme::cpu::ImageDimension Dimension,
        feme::cpu::ResourceFormat Format, uint32_t Width, uint32_t Height,
        uint32_t Depth, uint32_t MipLevels, uint32_t ArrayLayers,
        uint32_t SampleCount, VkImageUsageFlags Usage);

  VkImageType type() const { return Type; }
  feme::cpu::ImageDimension dimension() const { return Dimension; }
  feme::cpu::ResourceFormat format() const { return Format; }
  uint32_t width() const { return Width; }
  uint32_t height() const { return Height; }
  uint32_t depth() const { return Depth; }
  uint32_t mipLevels() const { return MipLevels; }
  uint32_t arrayLayers() const { return ArrayLayers; }

  /// Resolves a `VkImageSubresourceLayers`/`VkImageSubresourceRange`
  /// `layerCount` field against this image's own layer count: the
  /// `VK_KHR_maintenance5`/long-standing `VkImageSubresourceRange` sentinel
  /// `VK_REMAINING_ARRAY_LAYERS` means "every layer from \p BaseArrayLayer
  /// to the end", not the literal `0xFFFFFFFF` value -- looping to that
  /// value directly (as every copy/blit/resolve region loop over
  /// `layerCount` once did) is an effectively infinite loop, not a
  /// deliberately large one. Callers must not use \p LayerCount without
  /// passing it through this first.
  uint32_t resolvedLayerCount(uint32_t BaseArrayLayer,
                              uint32_t LayerCount) const {
    return LayerCount == VK_REMAINING_ARRAY_LAYERS
               ? ArrayLayers - BaseArrayLayer
               : LayerCount;
  }
  /// Samples per texel (`VkSampleCountFlagBits`'s numeric value, e.g. 1, 2,
  /// 4...). Only meaningful as an object-model/copy-source-of-truth today
  /// -- no shader or render-target path consumes a sample index yet (see
  /// this file's own comment) -- but `vkCmdCopyImage` needs it to require a
  /// matching sample count between its two images, per real Vulkan.
  uint32_t sampleCount() const { return SampleCount; }
  VkImageUsageFlags usage() const { return Usage; }

  /// The total packed byte size every mip level/array layer/depth slice of
  /// this image occupies, i.e. what `vkGetImageMemoryRequirements` reports.
  VkDeviceSize sizeInBytes() const { return TotalSize; }

  llvm::ArrayRef<feme::cpu::FemeImageSubresourceLayout> mipLayouts() const {
    return MipLayouts;
  }

  /// `vkGetImageSubresourceLayout`'s own result for this (already bound)
  /// image's `(MipLevel, ArrayLayer)` subresource -- see
  /// `ImageSubresourceLayout`'s own comment above.
  ImageSubresourceLayout subresourceLayout(
      uint32_t MipLevel, uint32_t ArrayLayer,
      VkImageAspectFlags Aspect = VK_IMAGE_ASPECT_COLOR_BIT) const;

  uint32_t planeCount() const {
    return Format == feme::cpu::ResourceFormat::G8_B8_R8_3PLANE_420_UNORM ? 3
           : feme::cpu::isYcbcrFormat(Format)                             ? 2
                                                                          : 1;
  }
  uint32_t planeElementSize(uint32_t Plane) const {
    return Plane == 1 &&
                   Format == feme::cpu::ResourceFormat::G8_B8R8_2PLANE_420_UNORM
               ? 2
               : 1;
  }
  llvm::ArrayRef<feme::cpu::FemeImageSubresourceLayout> planeLayouts() const {
    return llvm::ArrayRef(PlaneLayouts).take_front(planeCount());
  }
  /// A plane-local texel address, or null for an unbound/out-of-range plane.
  void *planePointer(uint32_t Plane, uint32_t X, uint32_t Y) const;

  /// Records the `(VkDeviceMemory, offset)` pair `vkBindImageMemory` binds
  /// this image to. Must be called exactly once, mirroring `Buffer::bind`.
  void bind(DeviceMemory *Memory, VkDeviceSize Offset) {
    Bindings.bindWhole(Memory, Offset, TotalSize);
  }

  bool isBound() const { return Bindings.isBound(); }

  /// (Roadmap H46) Records one `VkSparseMemoryBind` from
  /// `vkQueueBindSparse`'s `pImageOpaqueBinds` -- an opaque (not
  /// per-tile) bind that addresses the image's backing store as one
  /// flat resource-space range, the same shape `Buffer::bindSparseRange`
  /// handles. See that method's own comment: no live image in this ICD
  /// can require this today (`isValidImageShape`, Image.cpp, already
  /// rejects `VK_IMAGE_CREATE_SPARSE_{BINDING,RESIDENCY,ALIASED}_BIT` at
  /// `vkCreateImage` time). Per-tile `VkSparseImageMemoryBind` (subresource
  /// + offset + extent addressing, `pImageBinds`) is not handled by this
  /// method or by `vkQueueBindSparse` -- that needs a real sparse-image
  /// tile model this ICD does not have, left for whichever future H46
  /// step makes `sparseResidencyImage2D`/`3D` real.
  void bindSparseRange(VkDeviceSize ResourceOffset, DeviceMemory *Memory,
                       VkDeviceSize MemoryOffset, VkDeviceSize Size) {
    Bindings.bindRange(ResourceOffset, Memory, MemoryOffset, Size);
  }

  /// The image's full set of bound ranges -- see `Buffer::ranges()`'s
  /// identical comment.
  llvm::ArrayRef<MemoryRangeBinding> ranges() const {
    return Bindings.ranges();
  }

  /// The image's base data pointer, or null if unbound.
  void *data() const { return Bindings.data(); }

  /// (Roadmap H46) The range-aware generalization of `data()`: resolves a
  /// flat pointer for resource-space sub-range `[Offset, Offset + Size)`,
  /// or `nullptr` if that sub-range is not fully covered by one bound
  /// range -- see `ResourceBindings::dataForRange`'s own comment and
  /// `Buffer::dataForRange`'s identical sibling. `texelPointer`/
  /// `blockPointer` below are this accessor's only callers today, each
  /// resolving one texel's/block's own already-computed byte range
  /// through it in place of `data() + ByteOffset`.
  void *dataForRange(VkDeviceSize Offset, VkDeviceSize Size) const {
    return Bindings.dataForRange(Offset, Size);
  }

  /// A pointer to sample \p Sample (0 for a single-sample image) of texel
  /// `(X, Y, Z)` of mip level \p MipLevel, array layer \p ArrayLayer (0 for
  /// a non-array, non-3D image). `Z` and `ArrayLayer` are never both
  /// nonzero for a supported dimension (a 3D image has exactly one array
  /// layer, and an array image has depth 1), so their sum is always the
  /// correct slice index into `MipLayouts[MipLevel]`'s `SlicePitch`-derived
  /// stride. Null if the image is unbound, *or* if \p MipLevel or
  /// `(X, Y, Z)`/`ArrayLayer` falls outside the image's declared extent at
  /// that mip level (`VK_EXT_image_robustness`'s `robustImageAccess`,
  /// roadmap E16: an out-of-bounds coordinate must not fault, so this
  /// returns null instead of computing a wild pointer -- every caller here
  /// treats null as "read zero" or "discard the write" rather than
  /// dereferencing it). (Roadmap H46) Also null if the one texel's own
  /// byte range is not fully covered by a single bound range -- resolved
  /// through `dataForRange`, not `data() + ByteOffset` (see that method's
  /// own comment).
  void *texelPointer(uint32_t MipLevel, uint32_t ArrayLayer, uint32_t X,
                     uint32_t Y, uint32_t Z, uint32_t Sample = 0) const;

  /// A pointer to the whole compressed block at block-grid coordinates
  /// (\p BlockX, \p BlockY) -- *not* texel coordinates, unlike
  /// `texelPointer`; a caller divides by `blockWidth`/`blockHeight`
  /// (Format.h) itself -- covering array layer/depth slice \p ArrayLayer/
  /// \p Z of mip level \p MipLevel, for a block-compressed `Format`
  /// (roadmap E22: `CommandBuffer.cpp`'s `vkCmdCopyImage`/
  /// `vkCmdCopyBufferToImage`/`vkCmdCopyImageToBuffer` and `ImageOps.cpp`'s
  /// `runBlitImage` are its only callers, since no other operation
  /// supports a block-compressed image at all). Null if the image is
  /// unbound, or (see `texelPointer`'s comment, roadmap E16) if \p MipLevel
  /// or `(BlockX, BlockY)`/`ArrayLayer`/`Z` falls outside the mip level's
  /// own block grid. (Roadmap H46) Also null if the one block's own byte
  /// range is not fully covered by a single bound range -- see
  /// `texelPointer`'s identical `dataForRange` note.
  void *blockPointer(uint32_t MipLevel, uint32_t ArrayLayer, uint32_t BlockX,
                     uint32_t BlockY, uint32_t Z) const;

  /// The current `VkImageLayout` of subresource (\p MipLevel, \p ArrayLayer),
  /// or `VK_IMAGE_LAYOUT_UNDEFINED` if never transitioned.
  VkImageLayout layout(uint32_t MipLevel, uint32_t ArrayLayer) const;

  /// Applies a `VkImageMemoryBarrier`'s layout transition to every
  /// subresource in `[BaseMip, BaseMip+MipCount) x [BaseLayer,
  /// BaseLayer+LayerCount)`, per `vkCmdPipelineBarrier`.
  void setLayout(uint32_t BaseMip, uint32_t MipCount, uint32_t BaseLayer,
                 uint32_t LayerCount, VkImageLayout NewLayout);

private:
  /// Whether unit coordinates `(X, Y)` -- texel units when
  /// `UnitWidth == UnitHeight == 1`, block-grid units otherwise -- plus
  /// slice index `ArrayLayer + Z` fall within mip level \p MipLevel's own
  /// declared extent, expressed in the same `ceil(extent / unit)` grid
  /// `computeSubresourceLayouts` (Image.cpp) sizes each level's storage
  /// with. Shared by `texelPointer` (`UnitWidth == UnitHeight == 1`) and
  /// `blockPointer` (`UnitWidth`/`UnitHeight` == `blockWidth`/`blockHeight`)
  /// so both apply the same out-of-bounds check (roadmap E16). (WARP
  /// roadmap WS0(b)) A thin forwarder onto the portable
  /// `feme::image::isInBoundsSubresource` -- see `feme/Image/
  /// SubresourceLayout.h`.
  bool isInBounds(uint32_t MipLevel, uint32_t ArrayLayer, uint32_t X,
                  uint32_t Y, uint32_t Z, uint32_t UnitWidth,
                  uint32_t UnitHeight) const;

  VkImageType Type;
  feme::cpu::ImageDimension Dimension;
  feme::cpu::ResourceFormat Format;
  uint32_t Width;
  uint32_t Height;
  uint32_t Depth;
  uint32_t MipLevels;
  uint32_t ArrayLayers;
  uint32_t SampleCount;
  VkImageUsageFlags Usage;

  std::vector<feme::cpu::FemeImageSubresourceLayout> MipLayouts;
  std::array<feme::cpu::FemeImageSubresourceLayout, 3> PlaneLayouts{};
  VkDeviceSize TotalSize = 0;

  /// (Roadmap H46) Backed by the general sparse-capable binding model;
  /// see MemoryBinding.h's file comment for why this is only ever empty
  /// or a single whole-image range today.
  ResourceBindings Bindings;

  /// Flat `[MipLevel * SlicesPerLevel + Slice]` tracked layout, where
  /// `SlicesPerLevel` is `max(ArrayLayers, Depth)` -- see `texelPointer`'s
  /// comment for why a single slice index always suffices.
  std::vector<VkImageLayout> Layouts;
};

/// The number of real, addressable "layers" a `VkImageViewType`
/// \p ViewType view of \p Img resolves `VK_REMAINING_ARRAY_LAYERS`
/// against, and validates `baseArrayLayer`/`layerCount` bounds against
/// (roadmap L239). For every dimension but one, this is simply
/// `Img.arrayLayers()`, same as always. The one exception: a
/// `VK_IMAGE_VIEW_TYPE_2D`/`_2D_ARRAY` view of a `VK_IMAGE_TYPE_3D` image
/// (created with `VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT` -- see
/// `isValidImageShape`'s own comment) repurposes the view's
/// `baseArrayLayer`/`layerCount` subresource-range fields to address depth
/// slices instead, per the Vulkan spec -- a 3D image always has exactly
/// one real array layer (`VUID-VkImageCreateInfo-imageType-00961`), so
/// `Img.arrayLayers()` itself would wrongly reject or truncate every
/// slice past the first. A `VK_IMAGE_VIEW_TYPE_3D` view of the same image
/// is unaffected (its own `baseArrayLayer`/`layerCount` still address the
/// (always exactly one) real array layer, not a depth slice -- Vulkan
/// disallows a `VK_IMAGE_VIEW_TYPE_3D` view from ever being partial across
/// depth at all).
uint32_t effectiveViewLayerCount(const Image &Img, VkImageViewType ViewType);

/// A `VkImageView`: an `Image` plus a view type, format, and subresource
/// range. Not dispatchable.
///
/// (Roadmap L410) Inherits `PendingExecutionRefCounted` for the same reason
/// `Image` above does: `RecordedCommand` captures an `ImageView *` directly
/// in several places with no keep-alive (`BeginAttachments`,
/// `RenderingBinding`'s `RenderTargetView::View`/`ResolveView` and
/// `Inputs`, `CommandBuffer.h`), and so does `Framebuffer::attachments()`
/// (`RenderPass.h`) -- a `vkDestroyImageView` call made right after
/// `vkQueueSubmit` returns, with no wait at all, can otherwise race a
/// still-pending `QueueExecutor` task's own read of it, the same as
/// `Image`.
class ImageView : public PendingExecutionRefCounted,
                  public LiveObjectTracked<ImageView> {
public:
  ImageView(Image *Img, VkImageViewType ViewType,
            feme::cpu::ResourceFormat Format,
            const VkImageSubresourceRange &Range,
            const VkComponentMapping &Components = {},
            std::optional<VkSamplerYcbcrConversionCreateInfo> Conversion = {})
      : Img(Img), ViewType(ViewType), Format(Format), Range(Range),
        Components(Components), Conversion(Conversion) {}

  Image *image() const { return Img; }
  VkImageViewType viewType() const { return ViewType; }
  feme::cpu::ResourceFormat format() const { return Format; }
  const VkImageSubresourceRange &range() const { return Range; }
  /// (Roadmap L125(d)) This view's own `VkComponentMapping`, verbatim from
  /// `VkImageViewCreateInfo::components` (i.e. `VK_COMPONENT_SWIZZLE_R`'s
  /// numeric value `0` still means "unset"/identity here, not yet resolved
  /// to a concrete per-channel source -- see
  /// `feme::vulkan::materializeImageDescriptor`'s comment, CommandBuffer.cpp,
  /// for where that resolution happens).
  const VkComponentMapping &components() const { return Components; }
  const std::optional<VkSamplerYcbcrConversionCreateInfo> &conversion() const {
    return Conversion;
  }

  /// The `feme::cpu::ImageDimension` this view's `VkImageViewType`
  /// corresponds to.
  feme::cpu::ImageDimension dimension() const;

  /// This view's own `Range.layerCount`, resolved against
  /// `effectiveViewLayerCount` -- see that function's own comment for why
  /// this is not always simply `Img->resolvedLayerCount(...)` (roadmap
  /// L239). Forwards to the portable counterpart (WS1(d),
  /// ViewMaterialization.h) -- see that function's own comment for why
  /// this deliberately does not clamp an explicit `Range.layerCount` the
  /// way `resolveImageViewExtent` does.
  uint32_t resolvedLayerCount() const {
    return feme::image::resolveAttachmentViewLayerCount(
        Img->type() == VK_IMAGE_TYPE_3D, ViewType == VK_IMAGE_VIEW_TYPE_3D,
        Img->depth(), Img->arrayLayers(), Range.baseArrayLayer,
        Range.layerCount);
  }

private:
  Image *Img;
  VkImageViewType ViewType;
  feme::cpu::ResourceFormat Format;
  VkImageSubresourceRange Range;
  VkComponentMapping Components;
  std::optional<VkSamplerYcbcrConversionCreateInfo> Conversion;
};

/// A `VkSampler`: pure filtering/addressing state translated once, at
/// creation time, into a `feme::cpu::FemeSamplerDescriptor`. Not
/// dispatchable.
///
/// (roadmap L410) Inherits `PendingExecutionRefCounted` (`ExecutionLifetime.h`)
/// for the same reason `BufferView` does (`Buffer.h`'s comment): a
/// `Sampler` can be bound (directly, or via an immutable-sampler binding)
/// into a `DescriptorSet`'s image/sampler binding, reached here only
/// indirectly through `DescriptorSet`'s own retain sweep (`Sync.cpp`'s
/// `collectDescriptorSetRefs`).
class Sampler : public PendingExecutionRefCounted,
                public LiveObjectTracked<Sampler> {
public:
  explicit Sampler(const VkSamplerCreateInfo &CreateInfo);

  const feme::cpu::FemeSamplerDescriptor &descriptor() const {
    return Descriptor;
  }
  const std::optional<VkSamplerYcbcrConversionCreateInfo> &conversion() const {
    return Conversion;
  }

private:
  feme::cpu::FemeSamplerDescriptor Descriptor;
  std::optional<VkSamplerYcbcrConversionCreateInfo> Conversion;
};

/// Immutable conversion state, copied into samplers and views at creation.
/// In-flight sampling never dereferences the conversion object's storage.
class SamplerYcbcrConversion {
public:
  explicit SamplerYcbcrConversion(
      const VkSamplerYcbcrConversionCreateInfo &CreateInfo)
      : Info(CreateInfo) {
    Info.pNext = nullptr;
  }

  VkFormat format() const { return Info.format; }
  const VkSamplerYcbcrConversionCreateInfo &info() const { return Info; }

private:
  VkSamplerYcbcrConversionCreateInfo Info;
};

} // namespace feme::vulkan

#endif // FEME_LIB_VULKAN_IMAGE_H
