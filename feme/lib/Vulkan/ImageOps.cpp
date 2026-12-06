//===- ImageOps.cpp - Attachment clears, blits, and resolves -------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ImageOps.h"
#include "ASTCDecode.h"
#include "BCSamplingBridge.h"
#include "Buffer.h"
#include "ETC2SamplingBridge.h"
#include "Format.h"
#include "Image.h"

#include "feme/Graphics/ImageFixture.h"
#include "feme/Graphics/LayeredRendering.h"
#include "feme/Image/CopyWalk.h"

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/STLFunctionalExtras.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

using namespace feme::vulkan;
using namespace llvm;

namespace {
Expected<unsigned> copyPlane(const Image &Img, VkImageAspectFlags Aspect) {
  if (!feme::cpu::isYcbcrFormat(Img.format()))
    return 0;
  unsigned Plane;
  switch (Aspect) {
  case VK_IMAGE_ASPECT_PLANE_0_BIT:
    Plane = 0;
    break;
  case VK_IMAGE_ASPECT_PLANE_1_BIT:
    Plane = 1;
    break;
  case VK_IMAGE_ASPECT_PLANE_2_BIT:
    Plane = 2;
    break;
  default:
    return createStringError(
        inconvertibleErrorCode(),
        "multi-planar image copies must name exactly one plane");
  }
  if (Plane >= Img.planeCount())
    return createStringError(inconvertibleErrorCode(),
                             "image copy plane is out of range");
  return Plane;
}

/// Rounds \p F to the nearest representable IEEE binary16 (half-precision)
/// value and widens it back to `float` -- mirrors `feme::graphics`'s own
/// private `floatToHalfBits`/`halfBitsToFloat` round-trip
/// (`ImageFixture.cpp`), reimplemented here since that pair is file-local
/// there and this file has no dependency on it. Used by the filtered
/// (non-`VK_FILTER_NEAREST`) ASTC blit-source path below to replicate the
/// precision VK-GL-CTS's own reference decoder stores a decompressed
/// non-sRGB ASTC texture at (`TextureFormat(RGBA, HALF_FLOAT)`,
/// `tcuCompressedTexture.cpp`'s `getUncompressedFormat`) before blending
/// texels together, rather than this ICD's own full-float decode's
/// strictly-higher precision -- see that path's own comment for why the
/// difference matters.
float roundToHalfPrecision(float F) {
  bool LosesInfo;
  APFloat Value(F);
  Value.convert(APFloat::IEEEhalf(), APFloat::rmNearestTiesToEven,
               &LosesInfo);
  Value.convert(APFloat::IEEEsingle(), APFloat::rmNearestTiesToEven,
               &LosesInfo);
  return Value.convertToFloat();
}
} // namespace

std::array<double, 4>
feme::vulkan::unpackClearColorValue(feme::cpu::ResourceFormat Format,
                                    const VkClearColorValue &Color) {
  // Roadmap L251: use the broader-than-attachment-capable
  // `isIntegerResourceFormat` here, not `isIntegerColorAttachmentFormat`
  // -- this function also backs `vkCmdClearColorImage` (`ImageOps.cpp`'s
  // own `clearColorImageRanges`), which may target any image format,
  // not just an attachment-capable one. Using the narrower,
  // attachment-scoped predicate here previously misread
  // `R10G10B10A2_SINT`'s (and would have misread `R32G32B32_{UINT,
  // SINT}`'s) `VkClearColorValue::int32`/`uint32` payload as `float32`
  // bits instead, since none of those three formats support
  // `COLOR_ATTACHMENT_BIT` on this device.
  if (feme::cpu::isIntegerResourceFormat(Format)) {
    if (feme::cpu::isUnsignedIntegerResourceFormat(Format))
      return {static_cast<double>(Color.uint32[0]),
              static_cast<double>(Color.uint32[1]),
              static_cast<double>(Color.uint32[2]),
              static_cast<double>(Color.uint32[3])};
    return {static_cast<double>(Color.int32[0]),
            static_cast<double>(Color.int32[1]),
            static_cast<double>(Color.int32[2]),
            static_cast<double>(Color.int32[3])};
  }
  return {Color.float32[0], Color.float32[1], Color.float32[2],
         Color.float32[3]};
}

namespace {

/// Packs \p Color into one texel of \p Format, or fails for a format the
/// central pack table cannot express.
Expected<std::vector<uint8_t>> packTexel(feme::cpu::ResourceFormat Format,
                                         ArrayRef<double> Color) {
  Expected<uint32_t> ElemSize =
      feme::graphics::getFixtureFormatElementSize(Format);
  if (!ElemSize)
    return ElemSize.takeError();
  std::vector<uint8_t> Texel(*ElemSize);
  if (Error E = feme::graphics::packClearColor(Format, Color, Texel))
    return std::move(E);
  return Texel;
}

/// Fills every texel (and every sample of it) of subresource
/// (\p Level, \p Layer) of \p Img with \p Texel.
void fillSubresource(Image &Img, uint32_t Level, uint32_t Layer,
                     ArrayRef<uint8_t> Texel) {
  uint32_t Width = std::max(1u, Img.width() >> Level);
  uint32_t Height = std::max(1u, Img.height() >> Level);
  uint32_t Depth = std::max(1u, Img.depth() >> Level);
  for (uint32_t Z = 0; Z != Depth; ++Z)
    for (uint32_t Y = 0; Y != Height; ++Y)
      for (uint32_t X = 0; X != Width; ++X)
        for (uint32_t S = 0; S != Img.sampleCount(); ++S)
          std::memcpy(Img.texelPointer(Level, Layer, X, Y, Z, S), Texel.data(),
                      Texel.size());
}

/// Fills the aspect(s) \p AspectMask selects (`DEPTH_BIT`/`STENCIL_BIT`) of
/// every texel (and sample) of subresource (\p Level, \p Layer) of \p Img
/// with \p Value, as a per-texel read-modify-write: a combined
/// depth+stencil format (`D24_UNORM_S8_UINT`, roadmap C1) shares one word
/// of storage between both aspects, so clearing only one must leave the
/// other's existing bits untouched.
Error fillDepthStencilSubresource(Image &Img, uint32_t Level, uint32_t Layer,
                                  VkImageAspectFlags AspectMask,
                                  const VkClearDepthStencilValue &Value) {
  uint32_t Width = std::max(1u, Img.width() >> Level);
  uint32_t Height = std::max(1u, Img.height() >> Level);
  uint32_t Depth = std::max(1u, Img.depth() >> Level);
  uint32_t ElemSize = formatElementSize(Img.format());
  for (uint32_t Z = 0; Z != Depth; ++Z)
    for (uint32_t Y = 0; Y != Height; ++Y)
      for (uint32_t X = 0; X != Width; ++X)
        for (uint32_t S = 0; S != Img.sampleCount(); ++S) {
          MutableArrayRef<uint8_t> Texel(
              static_cast<uint8_t *>(
                  Img.texelPointer(Level, Layer, X, Y, Z, S)),
              ElemSize);
          if (AspectMask & VK_IMAGE_ASPECT_DEPTH_BIT)
            if (Error E = feme::graphics::packDepthClear(
                    Img.format(), Value.depth, Texel))
              return E;
          if (AspectMask & VK_IMAGE_ASPECT_STENCIL_BIT)
            if (Error E = feme::graphics::packStencilClear(
                    Img.format(), Value.stencil, Texel))
              return E;
        }
  return Error::success();
}

Error clearColorImageRanges(Image *Img, const VkClearColorValue &Color,
                            ArrayRef<VkImageSubresourceRange> Ranges) {
  if (!Img || !Img->isBound())
    return createStringError(inconvertibleErrorCode(),
                             "the cleared image is not bound to memory");
  Expected<std::vector<uint8_t>> Texel =
      packTexel(Img->format(), unpackClearColorValue(Img->format(), Color));
  if (!Texel)
    return Texel.takeError();

  for (const VkImageSubresourceRange &Range : Ranges) {
    uint32_t LevelCount = Range.levelCount == VK_REMAINING_MIP_LEVELS
                              ? Img->mipLevels() - Range.baseMipLevel
                              : Range.levelCount;
    uint32_t LayerCount = Range.layerCount == VK_REMAINING_ARRAY_LAYERS
                              ? Img->arrayLayers() - Range.baseArrayLayer
                              : Range.layerCount;
    if (Range.baseMipLevel + LevelCount > Img->mipLevels() ||
        Range.baseArrayLayer + LayerCount > Img->arrayLayers())
      return createStringError(inconvertibleErrorCode(),
                               "a cleared subresource range is out of range "
                               "of its image");
    for (uint32_t L = 0; L != LevelCount; ++L)
      for (uint32_t A = 0; A != LayerCount; ++A)
        fillSubresource(*Img, Range.baseMipLevel + L, Range.baseArrayLayer + A,
                        *Texel);
  }
  return Error::success();
}

Error clearDepthStencilImageRanges(Image *Img,
                                   const VkClearDepthStencilValue &Value,
                                   ArrayRef<VkImageSubresourceRange> Ranges) {
  if (!Img || !Img->isBound())
    return createStringError(inconvertibleErrorCode(),
                             "the cleared image is not bound to memory");

  for (const VkImageSubresourceRange &Range : Ranges) {
    uint32_t LevelCount = Range.levelCount == VK_REMAINING_MIP_LEVELS
                              ? Img->mipLevels() - Range.baseMipLevel
                              : Range.levelCount;
    uint32_t LayerCount = Range.layerCount == VK_REMAINING_ARRAY_LAYERS
                              ? Img->arrayLayers() - Range.baseArrayLayer
                              : Range.layerCount;
    if (Range.baseMipLevel + LevelCount > Img->mipLevels() ||
        Range.baseArrayLayer + LayerCount > Img->arrayLayers())
      return createStringError(inconvertibleErrorCode(),
                               "a cleared subresource range is out of range "
                               "of its image");
    for (uint32_t L = 0; L != LevelCount; ++L)
      for (uint32_t A = 0; A != LayerCount; ++A)
        if (Error E = fillDepthStencilSubresource(
                *Img, Range.baseMipLevel + L, Range.baseArrayLayer + A,
                Range.aspectMask, Value))
          return E;
  }
  return Error::success();
}

/// The two images a resolve names must agree on format and be bound; a
/// resolve, unlike a blit, does not convert between formats (see "Texture
/// layout and formats" in feme/docs/FeMeGraphicsDesign.md for the
/// conversion scope).
Error checkImagePair(Image *Src, Image *Dst, const char *What) {
  if (!Src || !Dst || !Src->isBound() || !Dst->isBound())
    return createStringError(inconvertibleErrorCode(),
                             "a %s image is not bound to memory", What);
  if (Src->format() != Dst->format())
    return createStringError(inconvertibleErrorCode(),
                             "%s between differing formats is not implemented",
                             What);
  return Error::success();
}

/// Whether \p Offsets describes a region this driver can address: nonzero
/// extents on X, Y, and Z (their sign selects mirroring on that axis,
/// handled by the caller). A real Vulkan region's Z range is always
/// exactly one slice for a 2D/2D-array image (`vkCmdBlitImage`'s own
/// VUIDs require `srcOffsets[0].z`/`[1].z` to be `0`/`1`) and only ever
/// spans more than one for a genuine `VK_IMAGE_TYPE_3D` image's own depth
/// (roadmap L228(g)) -- `Image::depth()` itself is always `1` for a
/// non-3D image (`VkImageCreateInfo::extent.depth` must be, per spec), so
/// no separate image-type check is needed here.
bool isSimpleRegion(const VkOffset3D Offsets[2]) {
  return Offsets[1].x != Offsets[0].x && Offsets[1].y != Offsets[0].y &&
         Offsets[1].z != Offsets[0].z;
}

} // namespace

namespace feme::vulkan {

Error copyBufferImageRegion(Image &Img, bool ToImage, void *BufferBase,
                            VkDeviceSize BufferSize,
                            const VkBufferImageCopy &Region) {
  // A combined depth/stencil format (`D24_UNORM_S8_UINT`/
  // `D32_FLOAT_S8X24_UINT`) packs both aspects into one interleaved texel,
  // but a buffer/image copy of one always names exactly one aspect (real
  // Vulkan forbids combining `VK_IMAGE_ASPECT_DEPTH_BIT`/`STENCIL_BIT` in a
  // single copy region's `aspectMask`) with a *buffer*-side layout that is
  // that single aspect's own tightly-packed size, not the combined
  // texel's -- e.g. `D32_FLOAT_S8X24_UINT`'s depth aspect is 4 buffer
  // bytes per texel, its stencil aspect 1, never this format's own 8-byte
  // `bytesPerBlock` (roadmap F11a; `getDepthAspectBufferSize`/
  // `getStencilAspectBufferSize`, ImageFixture.h). Every other aspect
  // combination for this format (neither bit alone) is rejected up front,
  // rather than silently copying a whole combined texel that would
  // clobber the aspect not named.
  bool CombinedDepthStencil =
      Img.format() == feme::cpu::ResourceFormat::D24_UNORM_S8_UINT ||
      Img.format() == feme::cpu::ResourceFormat::D32_FLOAT_S8X24_UINT;
  bool DepthAspect = false;
  if (CombinedDepthStencil) {
    bool WantDepth =
        Region.imageSubresource.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT;
    bool WantStencil =
        Region.imageSubresource.aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT;
    if (WantDepth == WantStencil)
      return createStringError(inconvertibleErrorCode(),
                               "a buffer/image copy of a combined "
                               "depth/stencil format must name exactly one "
                               "of VK_IMAGE_ASPECT_DEPTH_BIT/STENCIL_BIT");
    DepthAspect = WantDepth;
  }

  bool Compressed = feme::cpu::isBlockCompressedFormat(Img.format());
  uint32_t BlockW = blockWidth(Img.format());
  uint32_t BlockH = blockHeight(Img.format());
  uint32_t UnitSize = bytesPerBlock(Img.format());
  auto Plane = copyPlane(Img, Region.imageSubresource.aspectMask);
  if (!Plane)
    return Plane.takeError();
  bool Planar = feme::cpu::isYcbcrFormat(Img.format());
  if (Planar)
    UnitSize = Img.planeElementSize(*Plane);
  if (CombinedDepthStencil) {
    // The buffer side's per-texel size is the single named aspect's own,
    // smaller size, not the combined texel's -- see this function's file
    // comment above.
    Expected<uint32_t> AspectSize =
        DepthAspect ? feme::graphics::getDepthAspectBufferSize(Img.format())
                    : feme::graphics::getStencilAspectBufferSize(Img.format());
    if (!AspectSize)
      return AspectSize.takeError();
    UnitSize = *AspectSize;
  }
  uint32_t RowLength = Region.bufferRowLength ? Region.bufferRowLength
                                              : Region.imageExtent.width;
  uint32_t ImageHeight = Region.bufferImageHeight ? Region.bufferImageHeight
                                                  : Region.imageExtent.height;
  uint32_t RowUnits = (RowLength + BlockW - 1) / BlockW;
  uint32_t HeightUnits = (ImageHeight + BlockH - 1) / BlockH;
  uint32_t ExtentWidthUnits = (Region.imageExtent.width + BlockW - 1) / BlockW;
  uint32_t ExtentHeightUnits =
      (Region.imageExtent.height + BlockH - 1) / BlockH;
  uint32_t OffsetXUnits = uint32_t(Region.imageOffset.x) / BlockW;
  uint32_t OffsetYUnits = uint32_t(Region.imageOffset.y) / BlockH;

  uint64_t BufferRowBytes = uint64_t(RowUnits) * UnitSize;
  uint64_t BufferSliceBytes = BufferRowBytes * HeightUnits;
  uint32_t MipLevel = Region.imageSubresource.mipLevel;
  if (MipLevel >= Img.mipLevels())
    return createStringError(inconvertibleErrorCode(),
                             "buffer/image copy mip level is out of range");

  uint32_t LayerCount =
      Img.resolvedLayerCount(Region.imageSubresource.baseArrayLayer,
                             Region.imageSubresource.layerCount);
  for (uint32_t Layer = 0; Layer != LayerCount; ++Layer) {
    uint32_t ArrayLayer = Region.imageSubresource.baseArrayLayer + Layer;
    for (uint32_t Z = 0; Z != Region.imageExtent.depth; ++Z) {
      uint64_t SliceIndex = uint64_t(Layer) * Region.imageExtent.depth + Z;
      for (uint32_t Y = 0; Y != ExtentHeightUnits; ++Y) {
        uint64_t BufferOffset = Region.bufferOffset +
                                SliceIndex * BufferSliceBytes +
                                uint64_t(Y) * BufferRowBytes;
        uint64_t RowBytes = uint64_t(ExtentWidthUnits) * UnitSize;
        if (BufferOffset + RowBytes > BufferSize)
          return createStringError(inconvertibleErrorCode(),
                                   "buffer/image copy region is out of "
                                   "range of its buffer");
        auto *BufferRow = static_cast<uint8_t *>(BufferBase) + BufferOffset;
        void *ImageRow =
            Planar ? Img.planePointer(*Plane, OffsetXUnits, OffsetYUnits + Y)
            : Compressed
                ? Img.blockPointer(MipLevel, ArrayLayer, OffsetXUnits,
                                   OffsetYUnits + Y, Region.imageOffset.z + Z)
                : Img.texelPointer(MipLevel, ArrayLayer, OffsetXUnits,
                                   OffsetYUnits + Y, Region.imageOffset.z + Z);
        if (Planar &&
            (!ImageRow || !ExtentWidthUnits ||
             !Img.planePointer(*Plane, OffsetXUnits + ExtentWidthUnits - 1,
                               OffsetYUnits + Y) ||
             MipLevel || ArrayLayer || Region.imageOffset.z + Z))
          return createStringError(
              inconvertibleErrorCode(),
              "buffer/image copy plane region is out of range");
        if (CombinedDepthStencil) {
          // Each texel is its own read-modify-write into the shared
          // interleaved word rather than one contiguous row `memcpy`
          // (roadmap F11a; `copyDepthAspectRegion`/`copyStencilAspectRegion`,
          // ImageFixture.h).
          uint32_t ImageElemSize = formatElementSize(Img.format());
          MutableArrayRef<uint8_t> BufferSpan(BufferRow, RowBytes);
          MutableArrayRef<uint8_t> ImageSpan(static_cast<uint8_t *>(ImageRow),
                                             uint64_t(ExtentWidthUnits) *
                                                 ImageElemSize);
          if (Error E = DepthAspect ? feme::graphics::copyDepthAspectRegion(
                                          Img.format(), ToImage, BufferSpan,
                                          ImageSpan, ExtentWidthUnits)
                                    : feme::graphics::copyStencilAspectRegion(
                                          Img.format(), ToImage, BufferSpan,
                                          ImageSpan, ExtentWidthUnits))
            return E;
        } else if (ToImage) {
          std::memcpy(ImageRow, BufferRow, RowBytes);
        } else {
          std::memcpy(BufferRow, ImageRow, RowBytes);
        }
      }
    }
  }
  return Error::success();
}

Error runCopyBufferToImage(Buffer *Src, Image *Dst,
                          llvm::ArrayRef<VkBufferImageCopy> Regions) {
  if (!Src || !Src->isBound() || !Dst || !Dst->isBound())
    return createStringError(inconvertibleErrorCode(),
                             "buffer-to-image copy source/destination is "
                             "not bound");
  // A multisample image's per-sample data has no linear-buffer layout for
  // this command to target (`VUID-vkCmdCopyBufferToImage-srcImage-07973`'s
  // real-Vulkan equivalent): only `vkCmdCopyImage` moves one.
  if (Dst->sampleCount() != 1)
    return createStringError(inconvertibleErrorCode(),
                             "buffer-to-image copy destination must be "
                             "single-sample");
  for (const VkBufferImageCopy &Region : Regions)
    if (Error E = copyBufferImageRegion(*Dst, /*ToImage=*/true, Src->data(),
                                        Src->size(), Region))
      return E;
  return Error::success();
}

Error runCopyImageToBuffer(Image *Src, Buffer *Dst,
                          llvm::ArrayRef<VkBufferImageCopy> Regions) {
  if (!Src || !Src->isBound() || !Dst || !Dst->isBound())
    return createStringError(inconvertibleErrorCode(),
                             "image-to-buffer copy source/destination is "
                             "not bound");
  if (Src->sampleCount() != 1)
    return createStringError(inconvertibleErrorCode(),
                             "image-to-buffer copy source must be "
                             "single-sample");
  for (const VkBufferImageCopy &Region : Regions)
    if (Error E = copyBufferImageRegion(*Src, /*ToImage=*/false, Dst->data(),
                                        Dst->size(), Region))
      return E;
  return Error::success();
}

Error runCopyImage(Image *Src, Image *Dst,
                   llvm::ArrayRef<VkImageCopy> Regions) {
  if (!Src || !Src->isBound() || !Dst || !Dst->isBound())
    return createStringError(inconvertibleErrorCode(),
                             "image copy source/destination is not bound");
  // Roadmap E24: `SrcCompressed`/`DstCompressed` are now tracked
  // independently -- a single `Compressed` flag derived from `Src` alone
  // and applied to *both* sides asserted inside `Dst->blockPointer` the
  // moment a real `dEQP-VK.api.copy_and_blit.*` case (unreachable before
  // E24 made `vkGetPhysicalDeviceImageFormatProperties` answer honestly
  // enough for CTS to create a compressed/uncompressed image pair at all)
  // copied a block-compressed source into an uncompressed destination of
  // matching block/texel byte size (e.g. one ASTC block <-> one
  // `R32G32B32A32_UINT` texel, both 16 bytes) -- a real Vulkan-legal copy
  // this ICD's own "compatible formats" support (this file's own comment)
  // already claimed to allow.
  bool SrcCompressed = feme::cpu::isBlockCompressedFormat(Src->format());
  bool DstCompressed = feme::cpu::isBlockCompressedFormat(Dst->format());
  uint32_t UnitSize = bytesPerBlock(Src->format());
  bool SrcPlanar = feme::cpu::isYcbcrFormat(Src->format());
  bool DstPlanar = feme::cpu::isYcbcrFormat(Dst->format());
  if (!SrcPlanar && !DstPlanar && UnitSize != bytesPerBlock(Dst->format()))
    return createStringError(inconvertibleErrorCode(),
                             "vkCmdCopyImage between formats of differing "
                             "texel/block size is not supported");
  if (Src->sampleCount() != Dst->sampleCount())
    return createStringError(inconvertibleErrorCode(),
                             "vkCmdCopyImage between images of differing "
                             "sample counts is not supported");
  // `Region.extent`/`srcOffset` are always in the source image's own
  // texel/block units (Vulkan's own rule for a copy between a compressed
  // and an uncompressed format); `dstOffset` is in the destination's own
  // units, which only differ from the source's when the two block shapes
  // differ (e.g. a block-compressed source paired with an uncompressed,
  // or differently-shaped block-compressed, destination).
  uint32_t SrcBlockW = blockWidth(Src->format());
  uint32_t SrcBlockH = blockHeight(Src->format());
  uint32_t DstBlockW = blockWidth(Dst->format());
  uint32_t DstBlockH = blockHeight(Dst->format());
  // Every sample of one texel is stored contiguously
  // (`FemeImageSubresourceLayout::SampleStride == TexelSize`, see Image.cpp's
  // `computeSubresourceLayouts`), so one row's `SampleCount` samples of a
  // region's texels are themselves one contiguous span -- a single
  // `memcpy` per row moves every sample, there is no need to loop over
  // samples separately the way looping over `Y`/`Z`/array layer does. A
  // block-compressed image's `SampleCount` is always 1 (never
  // multisampled in real Vulkan), so this multiplies by 1 for one.
  uint32_t SampleCount = Src->sampleCount();
  bool SrcIs3D = Src->type() == VK_IMAGE_TYPE_3D;
  bool DstIs3D = Dst->type() == VK_IMAGE_TYPE_3D;
  for (const VkImageCopy &Region : Regions) {
    auto SrcPlane = copyPlane(*Src, Region.srcSubresource.aspectMask);
    auto DstPlane = copyPlane(*Dst, Region.dstSubresource.aspectMask);
    if (!SrcPlane)
      return SrcPlane.takeError();
    if (!DstPlane)
      return DstPlane.takeError();
    UnitSize = SrcPlanar ? Src->planeElementSize(*SrcPlane)
                         : bytesPerBlock(Src->format());
    uint32_t DstUnitSize = DstPlanar ? Dst->planeElementSize(*DstPlane)
                                     : bytesPerBlock(Dst->format());
    if (UnitSize != DstUnitSize)
      return createStringError(inconvertibleErrorCode(),
                               "image copy plane texel sizes differ");
    if (Region.srcSubresource.mipLevel >= Src->mipLevels() ||
        Region.dstSubresource.mipLevel >= Dst->mipLevels())
      return createStringError(inconvertibleErrorCode(),
                               "image copy mip level is out of range");
    uint32_t LayerCount = Src->resolvedLayerCount(
        Region.srcSubresource.baseArrayLayer, Region.srcSubresource.layerCount);
    feme::image::ImageCopyRegionWalk Walk =
        feme::image::computeImageCopyRegionWalk(
            SrcBlockW, SrcBlockH, DstBlockW, DstBlockH, UnitSize, SampleCount,
            SrcIs3D, DstIs3D, Region.extent.width, Region.extent.height,
            Region.extent.depth, uint32_t(Region.srcOffset.x),
            uint32_t(Region.srcOffset.y), uint32_t(Region.dstOffset.x),
            uint32_t(Region.dstOffset.y), LayerCount);
    for (uint32_t S = 0; S != Walk.SliceCount; ++S) {
      feme::image::ImageCopySliceLocation Slice =
          feme::image::computeImageCopySliceLocation(
              SrcIs3D, DstIs3D, Region.srcSubresource.baseArrayLayer,
              uint32_t(Region.srcOffset.z), Region.dstSubresource.baseArrayLayer,
              uint32_t(Region.dstOffset.z), S);
      for (uint32_t Y = 0; Y != Walk.HeightUnits; ++Y) {
        void *SrcRow =
            SrcPlanar ? Src->planePointer(*SrcPlane, Walk.SrcOffsetXUnits,
                                          Walk.SrcOffsetYUnits + Y)
            : SrcCompressed
                ? Src->blockPointer(Region.srcSubresource.mipLevel,
                                    Slice.SrcLayer, Walk.SrcOffsetXUnits,
                                    Walk.SrcOffsetYUnits + Y, Slice.SrcZ)
                : Src->texelPointer(Region.srcSubresource.mipLevel,
                                    Slice.SrcLayer, Walk.SrcOffsetXUnits,
                                    Walk.SrcOffsetYUnits + Y, Slice.SrcZ);
        void *DstRow =
            DstPlanar ? Dst->planePointer(*DstPlane, Walk.DstOffsetXUnits,
                                          Walk.DstOffsetYUnits + Y)
            : DstCompressed
                ? Dst->blockPointer(Region.dstSubresource.mipLevel,
                                    Slice.DstLayer, Walk.DstOffsetXUnits,
                                    Walk.DstOffsetYUnits + Y, Slice.DstZ)
                : Dst->texelPointer(Region.dstSubresource.mipLevel,
                                    Slice.DstLayer, Walk.DstOffsetXUnits,
                                    Walk.DstOffsetYUnits + Y, Slice.DstZ);
        if ((SrcPlanar && (!SrcRow || Slice.SrcLayer || Slice.SrcZ ||
                           !Src->planePointer(*SrcPlane,
                                              Walk.SrcOffsetXUnits +
                                                  Walk.RowBytes / UnitSize - 1,
                                              Walk.SrcOffsetYUnits + Y))) ||
            (DstPlanar && (!DstRow || Slice.DstLayer || Slice.DstZ ||
                           !Dst->planePointer(*DstPlane,
                                              Walk.DstOffsetXUnits +
                                                  Walk.RowBytes / UnitSize - 1,
                                              Walk.DstOffsetYUnits + Y))))
          return createStringError(inconvertibleErrorCode(),
                                   "image copy plane region is out of range");
        std::memcpy(DstRow, SrcRow, Walk.RowBytes);
      }
    }
  }
  return Error::success();
}

Error runClearColorImage(Image *Img, const VkClearColorValue &Color,
                         ArrayRef<VkImageSubresourceRange> Ranges) {
  return clearColorImageRanges(Img, Color, Ranges);
}

Error runClearDepthStencilImage(Image *Img,
                                const VkClearDepthStencilValue &DepthStencil,
                                ArrayRef<VkImageSubresourceRange> Ranges) {
  return clearDepthStencilImageRanges(Img, DepthStencil, Ranges);
}

/// Clears one attachment over one rectangle, writing directly into each
/// covered texel's own bytes via \p Write -- a per-pixel read-modify-write
/// rather than a precomputed uniform value, so a partial (single-aspect)
/// clear of a combined depth+stencil attachment never clobbers the other
/// aspect's bits (roadmap C1).
///
/// (Roadmap H2h) Inside a multiview render pass instance, \p ViewMask
/// (`RenderTargetBinding::ViewMask`, 0 outside multiview) makes the clear
/// apply once per set bit, to that bit's own attachment array layer --
/// exactly the replication `CommandBuffer.cpp`'s own `runDraw` already
/// applies via `sliceAttachmentLayer` -- because each \p Rect's own
/// `baseArrayLayer`/`layerCount` must both be `0`/`1` under multiview (the
/// mask, not the rect, names the layers there) per the Vulkan spec's
/// `vkCmdClearAttachments` rule ("if there is no
/// `VkRenderPassMultiviewCreateInfo`... clears `baseArrayLayer`/
/// `layerCount`; otherwise clears the views listed in the mask").
///
/// (Roadmap L228(c)) Outside multiview (`ViewMask == 0`), each \p Rect's
/// own `baseArrayLayer`/`layerCount` instead name the actual attachment
/// array-layer range *that rect* clears -- previously ignored entirely (a
/// single shared range was hoisted above the whole rect loop, always
/// `layer 0` alone), so a `VK_ATTACHMENT_LOAD_OP_CLEAR`-then-
/// `vkCmdClearAttachments` sequence over more than one layer only ever
/// touched layer `0`, leaving every other named layer at its pre-clear
/// (render-pass load-op) value. Each rect can name a different layer
/// range, so the per-layer iteration is keyed off each rect rather than
/// the whole call.
Error clearAttachmentRects(const RenderTargetView &Target,
                          ArrayRef<VkClearRect> Rects, uint32_t ViewMask,
                          llvm::function_ref<Error(MutableArrayRef<uint8_t>)>
                              Write) {
  Expected<feme::graphics::AttachmentView> View =
      resolveAttachmentView(Target.View);
  if (!View)
    return View.takeError();
  Expected<uint32_t> ElemSize =
      feme::graphics::getFixtureFormatElementSize(View->Format);
  if (!ElemSize)
    return ElemSize.takeError();

  for (const VkClearRect &Rect : Rects) {
    uint32_t MinX = std::max<int32_t>(0, Rect.rect.offset.x);
    uint32_t MinY = std::max<int32_t>(0, Rect.rect.offset.y);
    uint32_t MaxX = std::min<uint64_t>(
        View->Width, uint64_t(MinX) + Rect.rect.extent.width);
    uint32_t MaxY = std::min<uint64_t>(
        View->Height, uint64_t(MinY) + Rect.rect.extent.height);

    auto ClearLayer = [&](uint32_t Layer) -> Error {
      feme::graphics::AttachmentView Sliced = *View;
      if (!Sliced.Data.empty() && Sliced.ArrayLayers > 1) {
        uint64_t LayerSizeBytes = Sliced.Data.size() / Sliced.ArrayLayers;
        uint64_t Offset =
            feme::graphics::getAttachmentLayerByteOffset(Layer, LayerSizeBytes);
        Sliced.Data = Sliced.Data.slice(Offset, LayerSizeBytes);
        Sliced.ArrayLayers = 1;
      }
      for (uint32_t Y = MinY; Y < MaxY; ++Y)
        for (uint32_t X = MinX; X < MaxX; ++X)
          for (uint32_t S = 0; S != Target.SampleCount; ++S) {
            size_t Offset =
                (((size_t)Y * Sliced.Width + X) * Target.SampleCount + S) *
                *ElemSize;
            if (Error E = Write(MutableArrayRef<uint8_t>(
                    Sliced.Data.data() + Offset, *ElemSize)))
              return E;
          }
      return Error::success();
    };

    if (ViewMask) {
      for (uint32_t Mask = ViewMask, ViewIndex = 0; Mask != 0;
           ++ViewIndex, Mask >>= 1) {
        if ((Mask & 1u) == 0)
          continue;
        if (Error E = ClearLayer(ViewIndex))
          return E;
      }
    } else {
      for (uint32_t Layer = Rect.baseArrayLayer,
                    End = Rect.baseArrayLayer + Rect.layerCount;
           Layer != End; ++Layer)
        if (Error E = ClearLayer(Layer))
          return E;
    }
  }
  return Error::success();
}

Error runClearAttachments(const RenderTargetBinding &Binding,
                          ArrayRef<VkClearAttachment> Attachments,
                          ArrayRef<VkClearRect> Rects) {
  for (const VkClearAttachment &Clear : Attachments) {
    bool WantColor = Clear.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT;
    bool WantDepth = Clear.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT;
    bool WantStencil = Clear.aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT;
    if (!WantColor && !WantDepth && !WantStencil)
      return createStringError(inconvertibleErrorCode(),
                               "vkCmdClearAttachments names no aspect");

    if (WantColor) {
      if (Clear.colorAttachment >= Binding.Colors.size())
        return createStringError(inconvertibleErrorCode(),
                                 "vkCmdClearAttachments names color "
                                 "attachment %u, which is not bound",
                                 Clear.colorAttachment);
      const RenderTargetView &Target = Binding.Colors[Clear.colorAttachment];
      // (roadmap H11) A present-but-unused color slot (`VK_KHR_
      // maintenance5`'s `VkRenderingAttachmentInfo::imageView ==
      // VK_NULL_HANDLE`, `Target.View == nullptr`) still counts against
      // `Binding.Colors.size()` -- so the range check above does not catch
      // it -- but a `vkCmdClearAttachments` naming it has nothing to
      // clear, the same "present but unused" no-op every other attachment
      // consumer in this codebase already gives it (see e.g.
      // `CommandBuffer.cpp`'s own load-op-clear skip and
      // `resolveDrawAttachments`'s render-target-binding loop). CTS's own
      // `dEQP-VK.renderpasses.*.unused_clear_attachments.*` exercises
      // exactly this: clearing an attachment it deliberately left unused.
      if (!Target.View)
        continue;
      Expected<feme::graphics::AttachmentView> View =
          resolveAttachmentView(Target.View);
      if (!View)
        return View.takeError();
      Expected<std::vector<uint8_t>> Texel = packTexel(
          View->Format,
          unpackClearColorValue(View->Format, Clear.clearValue.color));
      if (!Texel)
        return Texel.takeError();
      if (Error E = clearAttachmentRects(
              Target, Rects, Binding.ViewMask,
              [&](MutableArrayRef<uint8_t> Texel_) -> Error {
                std::memcpy(Texel_.data(), Texel->data(), Texel_.size());
                return Error::success();
              }))
        return E;
    }
    // Depth and stencil, unlike color, may be named together in one
    // `VkClearAttachment` (a single combined-format attachment cleared in
    // one call); handle them independently rather than as mutually
    // exclusive so that case clears both halves.
    if (WantDepth) {
      // (roadmap L399) A subpass that never references a depth/stencil
      // attachment at all (`VkSubpassDescription{,2}::pDepthStencilAttachment
      // == VK_ATTACHMENT_UNUSED`, so `Binding.Depth` itself is unset, not
      // merely its `View`) is a distinct, equally legal "unused" shape from
      // the present-but-unused one the comment below already handles --
      // `dEQP-VK.renderpasses.{renderpass1,renderpass2}.suballocation.
      // unused_clear_attachments.*` exercises exactly this (and the
      // `dynamic_rendering` sibling of the same case shape already passes
      // cleanly, confirming a silent no-op, not an error, is the expected
      // outcome). Guarded by `if`, not `continue`, for the same reason as
      // the `Binding.Depth->View` check just below: a stencil clear on the
      // very same `VkClearAttachment` entry must still run even when depth
      // itself has nothing to clear.
      if (Binding.Depth && Binding.Depth->View) {
        feme::cpu::ResourceFormat Format = Binding.Depth->Format;
        double Depth = Clear.clearValue.depthStencil.depth;
        if (Error E = clearAttachmentRects(
                *Binding.Depth, Rects, Binding.ViewMask,
                [&](MutableArrayRef<uint8_t> Texel) {
                  return feme::graphics::packDepthClear(Format, Depth, Texel);
                }))
          return E;
      }
    }
    if (WantStencil) {
      // (roadmap L399) See the matching depth-slot comment above -- an
      // unreferenced-by-the-subpass stencil attachment (`Binding.Stencil`
      // itself unset) is just as legal a no-op as a present-but-unused one.
      if (Binding.Stencil && Binding.Stencil->View) {
        feme::cpu::ResourceFormat Format = Binding.Stencil->Format;
        uint32_t Stencil = Clear.clearValue.depthStencil.stencil;
        if (Error E = clearAttachmentRects(
                *Binding.Stencil, Rects, Binding.ViewMask,
                [&](MutableArrayRef<uint8_t> Texel) {
                  return feme::graphics::packStencilClear(Format, Stencil,
                                                          Texel);
                }))
          return E;
      }
    }
  }
  return Error::success();
}

Error resolveSubpassColorAttachments(const RenderTargetBinding &Binding) {
  for (const RenderTargetView &Target : Binding.Colors) {
    if (!Target.View || !Target.ResolveView || Target.SampleCount <= 1)
      continue;
    Expected<feme::graphics::AttachmentView> Src =
        resolveAttachmentView(Target.View);
    if (!Src)
      return Src.takeError();
    Expected<feme::graphics::AttachmentView> Dst =
        resolveAttachmentView(Target.ResolveView);
    if (!Dst)
      return Dst.takeError();
    Expected<uint32_t> ElemSize =
        feme::graphics::getFixtureFormatElementSize(Src->Format);
    if (!ElemSize)
      return ElemSize.takeError();

    uint32_t LayerCount = std::min(Src->ArrayLayers, Dst->ArrayLayers);
    for (uint32_t Layer = 0; Layer != LayerCount; ++Layer) {
      auto SliceLayer =
          [](feme::graphics::AttachmentView View,
             uint32_t Layer) -> feme::graphics::AttachmentView {
        if (View.Data.empty() || View.ArrayLayers <= 1)
          return View;
        uint64_t LayerSizeBytes = View.Data.size() / View.ArrayLayers;
        uint64_t Offset = feme::graphics::getAttachmentLayerByteOffset(
            Layer, LayerSizeBytes);
        View.Data = View.Data.slice(Offset, LayerSizeBytes);
        View.ArrayLayers = 1;
        return View;
      };
      feme::graphics::AttachmentView SrcLayer = SliceLayer(*Src, Layer);
      feme::graphics::AttachmentView DstLayer = SliceLayer(*Dst, Layer);
      // (roadmap L379(a)) This is a *second*, independent resolve pass
      // from the per-draw one `resolveDrawAttachments`/`Executor.cpp`
      // already perform (roadmap R33): it runs once more at
      // `vkCmdEndRenderPass`/`vkCmdNextSubpass` so that a subpass with no
      // draws at all, or one whose only draws didn't cover every pixel,
      // still gets every covered sample resolved exactly once at
      // subpass-end (see `resolveSubpassColorAttachments`'s own doc
      // comment at its call sites). Before this fix it unconditionally
      // box-filter-averaged every attachment here, silently re-clobbering
      // the per-draw pass's correct `SAMPLE_ZERO_BIT` result for an
      // integer color format with an averaged one -- exactly the
      // `View.ColorResolveMode` this function must honor too.
      bool UseSampleZero =
          Target.ColorResolveMode == VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
      for (uint32_t Y = 0; Y != Src->Height; ++Y) {
        for (uint32_t X = 0; X != Src->Width; ++X) {
          size_t DstOff = ((size_t)Y * Dst->Width + X) * *ElemSize;
          if (UseSampleZero) {
            size_t SrcOff =
                (((size_t)Y * Src->Width + X) * Target.SampleCount + 0) *
                *ElemSize;
            std::memcpy(DstLayer.Data.data() + DstOff,
                       SrcLayer.Data.data() + SrcOff, *ElemSize);
            continue;
          }
          std::array<double, 4> Sum{};
          for (uint32_t S = 0; S != Target.SampleCount; ++S) {
            size_t Off =
                (((size_t)Y * Src->Width + X) * Target.SampleCount + S) *
                *ElemSize;
            std::array<double, 4> Sample{};
            if (Error E = feme::graphics::unpackColor(
                    SrcLayer.Format,
                    ArrayRef(SrcLayer.Data.data() + Off, *ElemSize), Sample))
              return E;
            for (unsigned C = 0; C != 4; ++C)
              Sum[C] += Sample[C];
          }
          std::array<double, 4> Avg{};
          for (unsigned C = 0; C != 4; ++C)
            Avg[C] = Sum[C] / Target.SampleCount;
          if (Error E = feme::graphics::packClearColor(
                  DstLayer.Format, Avg,
                  MutableArrayRef(DstLayer.Data.data() + DstOff, *ElemSize)))
            return E;
        }
      }
    }
  }
  return Error::success();
}

/// The two images a blit names must be bound; a blit, unlike a copy or
/// resolve, is explicitly permitted to convert between formats.
Error checkBlitImagePair(Image *Src, Image *Dst) {
  if (!Src || !Dst || !Src->isBound() || !Dst->isBound())
    return createStringError(inconvertibleErrorCode(),
                             "a blit image is not bound to memory");
  return Error::success();
}

Error runBlitImage(Image *Src, Image *Dst, ArrayRef<VkImageBlit> Regions,
                   VkFilter Filter) {
  if (Error E = checkBlitImagePair(Src, Dst))
    return E;
  // Real Vulkan itself disallows a multisample source or destination for
  // vkCmdBlitImage (`vkCmdResolveImage` exists for that); this is not a
  // narrower deviation.
  if (Src->sampleCount() != 1 || Dst->sampleCount() != 1)
    return createStringError(inconvertibleErrorCode(),
                             "blitting a multisample image is not "
                             "implemented (use vkCmdResolveImage)");
  if (Filter != VK_FILTER_NEAREST && Filter != VK_FILTER_LINEAR)
    return createStringError(inconvertibleErrorCode(),
                             "only nearest and linear blit filters are "
                             "implemented");
  // Roadmap E22: a block-compressed *destination* is rejected outright --
  // this ICD's ASTC support is decode-only (ASTCDecode.h), and a blit's
  // own resample-then-repack pipeline has no encoder to repack into one.
  // (Roadmap H8n: the same holds for every `VK_FORMAT_BC*` destination --
  // isBlockCompressedFormat already covers both families.)
  // A block-compressed *source* is supported for every recognized format
  // except HDR ASTC: `decodeASTCBlockHDR` produces floats through a
  // different interface than the UNORM8 one every other format's
  // unpack/pack path here shares (roadmap E22 already excluded it), and
  // (roadmap H8o) every one of the 16 `VK_FORMAT_BC*` formats now decodes
  // through `bcSamplingTarget`/`decodeBCBlock` into whichever
  // already-runtime-supported `ResourceFormat` matches its own shape
  // (`R8G8B8A8_UNORM`(`_SRGB`)/`R8_UNORM`(`_SNORM`)/
  // `R8G8_UNORM`(`_SNORM`)/`R16G16B16A16_FLOAT`), all of which
  // `feme::graphics::unpackColor`/`packClearColor` now have a case for.
  // (Roadmap H8j) Every one of the 10 `VK_FORMAT_ETC2_*`/`VK_FORMAT_EAC_*`
  // formats decodes the same way, through `etc2SamplingTarget`/
  // `decodeETC2FormatBlock`, into `R8G8B8A8_UNORM`(`_SRGB`)/
  // `R16_UNORM`(`_SNORM`)/`R16G16_UNORM`(`_SNORM`) -- all also already
  // covered by `unpackColor`/`packClearColor`.
  if (feme::cpu::isBlockCompressedFormat(Dst->format()))
    return createStringError(inconvertibleErrorCode(),
                             "blitting to a block-compressed destination is "
                             "not implemented (no ASTC/BC encoder exists)");
  bool SrcCompressed = feme::cpu::isBlockCompressedFormat(Src->format());
  bool SrcIsBC = feme::cpu::isBCFormat(Src->format());
  bool SrcIsETC2 = feme::cpu::isETC2Format(Src->format());
  if (SrcCompressed && !SrcIsBC && !SrcIsETC2 &&
      !feme::cpu::isASTCLdrFormat(Src->format()))
    return createStringError(inconvertibleErrorCode(),
                             "blitting an HDR ASTC source is not "
                             "implemented (decodeASTCBlock is LDR-only)");
  // (Roadmap H8o) The already-runtime-supported `ResourceFormat`/
  // per-texel byte size a BC source's own blocks decode into; unused
  // (default-constructed) for a non-BC source.
  BCSamplingTarget SrcBCTarget{};
  if (SrcIsBC)
    SrcBCTarget = bcSamplingTarget(Src->format());
  // (Roadmap H8j) Likewise for an ETC2/EAC source.
  ETC2SamplingTarget SrcETC2Target{};
  if (SrcIsETC2)
    SrcETC2Target = etc2SamplingTarget(Src->format());
  uint32_t SrcTexelSize = SrcCompressed ? 0 : formatElementSize(Src->format());
  uint32_t DstTexelSize = formatElementSize(Dst->format());
  uint32_t SrcBlockW = blockWidth(Src->format());
  uint32_t SrcBlockH = blockHeight(Src->format());
  // Reused across every decoded source texel a compressed blit's own
  // region loop below fetches, rather than reallocated per texel. Sized
  // for the larger of an ASTC block's own always-RGBA8 decode (4 bytes/
  // texel), a BC source's own per-format target (`SrcBCTarget`, up to
  // `R16G16B16A16_FLOAT`'s 8 bytes/texel for BC6H), or an ETC2/EAC source's
  // own per-format target (`SrcETC2Target`, up to `R16G16_UNORM`/`_SNORM`'s
  // 4 bytes/texel for `EAC_R11G11_*`) the filtered (non-`VK_FILTER_NEAREST`)
  // path below uses instead of the plain 4-byte RGBA8 one. (Roadmap L424)
  // non-sRGB LDR ASTC sources under filtering bypass `DecodeBuf` entirely
  // via `SrcASTCFilteredHighPrecision` (see that path's own comment), so
  // they don't need a `DecodeBuf` sizing case here.
  bool SrcIsASTC = SrcCompressed && !SrcIsBC && !SrcIsETC2;
  bool SrcASTCFilteredHighPrecision = SrcIsASTC && Filter != VK_FILTER_NEAREST &&
                                      !isASTCSRGBFormat(Src->format());
  uint32_t DecodeBytesPerTexel =
      SrcIsBC ? SrcBCTarget.BytesPerTexel
              : SrcIsETC2 ? SrcETC2Target.BytesPerTexel : 4;
  std::vector<uint8_t> DecodeBuf(size_t(SrcBlockW) * SrcBlockH *
                                 DecodeBytesPerTexel);
  // A same-format nearest blit copies raw bytes verbatim (no unpack/repack
  // rounding); anything else goes through the central pack table, exactly
  // as the bilinear path always has. Never true when `SrcCompressed` (its
  // destination is always rejected above, so the formats can never match).
  bool SameFormat = Src->format() == Dst->format();

  for (const VkImageBlit &Region : Regions) {
    if (!isSimpleRegion(Region.srcOffsets) ||
        !isSimpleRegion(Region.dstOffsets))
      return createStringError(inconvertibleErrorCode(),
                               "a degenerate (zero-extent) blit region is "
                               "not implemented");
    uint32_t SrcLevel = Region.srcSubresource.mipLevel;
    uint32_t DstLevel = Region.dstSubresource.mipLevel;
    if (SrcLevel >= Src->mipLevels() || DstLevel >= Dst->mipLevels())
      return createStringError(inconvertibleErrorCode(),
                               "a blit region names a mip level out of range");
    // VK_EXT_image_robustness/robustImageAccess (roadmap E16): a region
    // naming a source/destination coordinate beyond this mip level's own
    // declared extent must read a defined value or discard the write,
    // never fault -- the source rectangle's own corners below are clamped
    // into `[0, SrcLevelWidth)`/`[0, SrcLevelHeight)` before every texel
    // fetch, and a destination coordinate outside `[0, DstLevelWidth)`/
    // `[0, DstLevelHeight)` (`texelPointer` returning null) discards that
    // texel's write.
    uint32_t SrcLevelWidth = std::max(1u, Src->width() >> SrcLevel);
    uint32_t SrcLevelHeight = std::max(1u, Src->height() >> SrcLevel);
    // (Roadmap L228(g)) Only ever greater than 1 for a genuine
    // `VK_IMAGE_TYPE_3D` source/destination -- `Image::depth()` is always
    // 1 otherwise (see `isSimpleRegion`'s comment above).
    uint32_t SrcLevelDepth = std::max(1u, Src->depth() >> SrcLevel);
    // Signed corner-to-corner extents: a negative one mirrors that axis
    // ("Blits" in feme/docs/FeMeVulkanDesign.md), matching Vulkan's own
    // "opposite corners flip the region" rule.
    int64_t SrcX0 = Region.srcOffsets[0].x, SrcX1 = Region.srcOffsets[1].x;
    int64_t SrcY0 = Region.srcOffsets[0].y, SrcY1 = Region.srcOffsets[1].y;
    int64_t SrcZ0 = Region.srcOffsets[0].z, SrcZ1 = Region.srcOffsets[1].z;
    int64_t DstX0 = Region.dstOffsets[0].x, DstX1 = Region.dstOffsets[1].x;
    int64_t DstY0 = Region.dstOffsets[0].y, DstY1 = Region.dstOffsets[1].y;
    int64_t DstZ0 = Region.dstOffsets[0].z, DstZ1 = Region.dstOffsets[1].z;
    int64_t SrcMinX = std::min(SrcX0, SrcX1), SrcMaxX = std::max(SrcX0, SrcX1);
    int64_t SrcMinY = std::min(SrcY0, SrcY1), SrcMaxY = std::max(SrcY0, SrcY1);
    int64_t SrcMinZ = std::min(SrcZ0, SrcZ1), SrcMaxZ = std::max(SrcZ0, SrcZ1);
    uint32_t DstWidth = uint32_t(std::abs(DstX1 - DstX0));
    uint32_t DstHeight = uint32_t(std::abs(DstY1 - DstY0));
    // (Roadmap L228(g)) Always 1 for a 2D/2D-array region (real Vulkan
    // requires it); only a genuine 3D region's own depth range can be
    // greater.
    uint32_t DstDepth = uint32_t(std::abs(DstZ1 - DstZ0));
    int64_t DstStepX = DstX1 >= DstX0 ? 1 : -1;
    int64_t DstStepY = DstY1 >= DstY0 ? 1 : -1;
    int64_t DstStepZ = DstZ1 >= DstZ0 ? 1 : -1;
    // Maps a destination loop index (always counting up from `0`) to the
    // actual pixel coordinate along one axis, for either direction a
    // `Base`/`Step` pair can describe. The *unmirrored* case (`Step ==
    // 1`) is the easy one: `Base` (`DstX0` et al.) already names the
    // first covered pixel, so index `0` maps straight to it. The
    // *mirrored* case (`Step == -1`, `Base` is the axis' numerically
    // larger corner) is not simply `Base - index`: per "Blits" (feme/docs/
    // FeMeVulkanDesign.md) and Vulkan's own corner convention, whichever
    // corner is numerically larger is the exclusive "one past the last
    // covered pixel" bound regardless of which corner the application
    // listed first -- so the first pixel this mirrored axis actually
    // covers is `Base - 1`, not `Base` itself (roadmap L305(a): the old
    // `Base + index * Step` formula wrote one pixel past the image's own
    // edge at index `0` and never reached the axis' own `0` pixel,
    // exactly the two-ended one-pixel skew `simple_tests.mirror_*`
    // surfaced as a wrong-image-contents failure, not a crash).
    auto mirroredCoord = [](int64_t Base, int64_t Step, int64_t Index) {
      return Step > 0 ? Base + Index : Base - 1 - Index;
    };
    uint32_t LayerCount =
        std::min(Src->resolvedLayerCount(Region.srcSubresource.baseArrayLayer,
                                         Region.srcSubresource.layerCount),
                 Dst->resolvedLayerCount(Region.dstSubresource.baseArrayLayer,
                                         Region.dstSubresource.layerCount));

    for (uint32_t Layer = 0; Layer != LayerCount; ++Layer) {
      uint32_t SrcLayer = Region.srcSubresource.baseArrayLayer + Layer;
      uint32_t DstLayer = Region.dstSubresource.baseArrayLayer + Layer;
      // (Roadmap L228(g)) `LayerCount` is always 1 whenever `DstDepth`
      // could ever be greater than 1 (a 3D image's own subresource is
      // always `baseArrayLayer=0`/`layerCount=1`, per spec), so nesting
      // this loop inside the layer loop never iterates both dimensions at
      // once in practice -- it is written this way only so the same code
      // handles a 2D-array region (`DstDepth == 1`, `LayerCount > 1`) and
      // a 3D region (`DstDepth > 1`, `LayerCount == 1`) uniformly.
      for (uint32_t Z = 0; Z != DstDepth; ++Z) {
        double Tz = (Z + 0.5) / DstDepth;
        double W = SrcZ0 + Tz * (SrcZ1 - SrcZ0);
        int64_t DstZ = mirroredCoord(DstZ0, DstStepZ, int64_t(Z));
        for (uint32_t Y = 0; Y != DstHeight; ++Y) {
          for (uint32_t X = 0; X != DstWidth; ++X) {
            // Interpolate the destination texel's fraction across [0, 1]
            // of the destination rectangle, then find the source-space
            // position that same fraction names between the source
            // rectangle's own two (possibly reversed) corners -- one
            // formula for every combination of mirrored/unmirrored source
            // and destination.
            double Tx = (X + 0.5) / DstWidth;
            double Ty = (Y + 0.5) / DstHeight;
            double U = SrcX0 + Tx * (SrcX1 - SrcX0);
            double V = SrcY0 + Ty * (SrcY1 - SrcY0);
            int64_t DstX = mirroredCoord(DstX0, DstStepX, int64_t(X));
            int64_t DstY = mirroredCoord(DstY0, DstStepY, int64_t(Y));
            void *DstTexel = Dst->texelPointer(
                DstLevel, DstLayer, uint32_t(DstX), uint32_t(DstY),
                uint32_t(DstZ));
            // Roadmap E16: a destination coordinate outside the image's
            // declared extent discards this texel's write rather than
            // faulting through a null pointer.
            if (!DstTexel)
              continue;

            auto srcTexel = [&](int64_t SX, int64_t SY, int64_t SZ) {
              SX = std::clamp<int64_t>(SX, SrcMinX, SrcMaxX - 1);
              SY = std::clamp<int64_t>(SY, SrcMinY, SrcMaxY - 1);
              SZ = std::clamp<int64_t>(SZ, SrcMinZ, SrcMaxZ - 1);
              // Roadmap E16: clamp again into the mip's own declared
              // extent, so a source rectangle naming out-of-bounds
              // coordinates still reads a defined (edge-clamped) texel
              // instead of faulting.
              SX = std::clamp<int64_t>(SX, 0, int64_t(SrcLevelWidth) - 1);
              SY = std::clamp<int64_t>(SY, 0, int64_t(SrcLevelHeight) - 1);
              SZ = std::clamp<int64_t>(SZ, 0, int64_t(SrcLevelDepth) - 1);
              return Src->texelPointer(SrcLevel, SrcLayer, uint32_t(SX),
                                       uint32_t(SY), uint32_t(SZ));
            };

            // Unpacks the source texel at (\p SX, \p SY, \p SZ) (clamped
            // into the source rectangle) into a normalized color: through
            // `feme::vulkan::decodeASTCBlock` and then `R8G8B8A8_UNORM`'s
            // own unpack case when `SrcCompressed` (roadmap E22's only
            // caller of `decodeASTCBlock` -- a copy never decodes, it
            // reinterprets whole blocks verbatim; see `runCopyImage`'s
            // comment), or through the ordinary per-format unpack table
            // otherwise.
            auto srcColor = [&](int64_t SX, int64_t SY, int64_t SZ,
                                std::array<double, 4> &Out) -> Error {
              SX = std::clamp<int64_t>(SX, SrcMinX, SrcMaxX - 1);
              SY = std::clamp<int64_t>(SY, SrcMinY, SrcMaxY - 1);
              SZ = std::clamp<int64_t>(SZ, SrcMinZ, SrcMaxZ - 1);
              // Roadmap E16: same additional clamp into the mip's own
              // declared extent as `srcTexel` above.
              SX = std::clamp<int64_t>(SX, 0, int64_t(SrcLevelWidth) - 1);
              SY = std::clamp<int64_t>(SY, 0, int64_t(SrcLevelHeight) - 1);
              SZ = std::clamp<int64_t>(SZ, 0, int64_t(SrcLevelDepth) - 1);
              if (!SrcCompressed)
                return feme::graphics::unpackColor(
                    Src->format(),
                    ArrayRef<uint8_t>(
                        static_cast<const uint8_t *>(Src->texelPointer(
                            SrcLevel, SrcLayer, uint32_t(SX), uint32_t(SY),
                            uint32_t(SZ))),
                        SrcTexelSize),
                    Out);
              uint32_t TX = uint32_t(SX), TY = uint32_t(SY);
              uint32_t BlockX = TX / SrcBlockW, BlockY = TY / SrcBlockH;
              const auto *Block = static_cast<const uint8_t *>(
                  Src->blockPointer(SrcLevel, SrcLayer, BlockX, BlockY,
                                    uint32_t(SZ)));
              // (Roadmap H8o) A BC source decodes through `decodeBCBlock`
              // into whichever already-runtime-supported `ResourceFormat`
              // its own sub-family maps to (`SrcBCTarget`); (roadmap H8j)
              // an ETC2/EAC source likewise through `decodeETC2FormatBlock`
              // (`SrcETC2Target`); an ASTC source decodes through
              // `decodeASTCBlock` into RGBA8 (reported as
              // `R8G8B8A8_UNORM_SRGB` rather than plain `R8G8B8A8_UNORM`
              // when `Src->format()` is one of the 14 `_SRGB` ASTC
              // footprints, roadmap L228(b)) for `VK_FILTER_NEAREST` and
              // every sRGB ASTC footprint, or (roadmap L424) through
              // `decodeASTCBlockHDR`'s higher-precision path
              // (`SrcASTCFilteredHighPrecision`, see below) for a
              // filtered non-sRGB ASTC source -- `decodeASTCBlock` itself
              // has no notion of sRGB (it unpacks the same raw bytes
              // either way), so `unpackColor` below is what must apply
              // the sRGB decode curve, exactly like `CommandBuffer.cpp`'s
              // `decodeASTCImageForSampling` caller already does for
              // sampling via this same `isASTCSRGBFormat` check.
              feme::cpu::ResourceFormat DecodedFormat =
                  isASTCSRGBFormat(Src->format())
                      ? feme::cpu::ResourceFormat::R8G8B8A8_UNORM_SRGB
                      : feme::cpu::ResourceFormat::R8G8B8A8_UNORM;
              uint32_t DecodedBytesPerTexel = 4;
              if (SrcIsBC) {
                decodeBCBlock(Src->format(), Block, DecodeBuf.data());
                DecodedFormat = SrcBCTarget.Format;
                DecodedBytesPerTexel = SrcBCTarget.BytesPerTexel;
              } else if (SrcIsETC2) {
                decodeETC2FormatBlock(Src->format(), Block, DecodeBuf.data());
                DecodedFormat = SrcETC2Target.Format;
                DecodedBytesPerTexel = SrcETC2Target.BytesPerTexel;
              } else if (SrcASTCFilteredHighPrecision) {
                // (Roadmap L424) `decodeASTCBlock`'s UNORM8 output loses
                // precision `decodeASTCBlockHDR`'s full-float LDR decode
                // does not (ASTC's own weight-interpolation formula is
                // defined over a 16-bit numerator, per the specification's
                // "Weight Application" text -- see ASTCDecode.h's file
                // comment) -- invisible for a single unfiltered fetch, but
                // significant once this filtered path *blends* several
                // texels together: VK-GL-CTS's own reference decompresses
                // a non-sRGB ASTC source into a `HALF_FLOAT`-precision
                // texture (`tcuCompressedTexture.cpp`'s
                // `getUncompressedFormat`) *before* its own blit/copy
                // filtering blends texels, so its blended result reflects
                // each texel's own half-precision rounding -- not the
                // higher-precision value a full-float (or UNORM8) decode
                // would blend from. An exact-prior-rounding blend average
                // (e.g. two texels' decoded alpha averaging to precisely
                // `0.5`) can land off that half-precision-rounded tie by a
                // few ULPs once CTS's own rounding is applied first,
                // which -- for a channel as narrow as
                // `a2b10g10r10_snorm_pack32`'s 2-bit alpha -- is enough to
                // flip which of the field's only three representable
                // values (`-1`/`0`/`1`) the final round-ties-to-even pack
                // step lands on. Rounding each decoded component to the
                // nearest half-precision value here reproduces that
                // rounding-before-blend behavior. The half-rounded value
                // is written straight into `Out` (bypassing `DecodeBuf`'s
                // `unpackColor` path entirely): any fixed-width integer
                // round-trip here (e.g. widening to UNORM16) would itself
                // introduce a *new*, unrelated tie -- 65535 is odd, so an
                // exact `0.5` scaled to a 16-bit numerator lands exactly
                // on `32767.5`, which cannot round-trip back to exactly
                // `0.5` under any integer rounding rule, reintroducing
                // the very kind of spurious tie-breaking bias this path
                // exists to eliminate.
                std::vector<float> FloatBuf(size_t(SrcBlockW) * SrcBlockH * 4);
                decodeASTCBlockHDR(Block, SrcBlockW, SrcBlockH,
                                  FloatBuf.data());
                for (float &F : FloatBuf)
                  F = roundToHalfPrecision(F);
                uint32_t InBlockX = TX % SrcBlockW, InBlockY = TY % SrcBlockH;
                size_t TexelIdx = size_t(InBlockY) * SrcBlockW + InBlockX;
                for (unsigned C = 0; C != 4; ++C)
                  Out[C] = std::clamp(FloatBuf[TexelIdx * 4 + C], 0.0f, 1.0f);
                return Error::success();
              } else {
                decodeASTCBlock(Block, SrcBlockW, SrcBlockH, DecodeBuf.data());
              }
              uint32_t InBlockX = TX % SrcBlockW, InBlockY = TY % SrcBlockH;
              const uint8_t *Texel =
                  &DecodeBuf[(size_t(InBlockY) * SrcBlockW + InBlockX) *
                            DecodedBytesPerTexel];
              return feme::graphics::unpackColor(
                  DecodedFormat, ArrayRef<uint8_t>(Texel, DecodedBytesPerTexel),
                  Out);
            };

            if (Filter == VK_FILTER_NEAREST) {
              if (SameFormat) {
                std::memcpy(DstTexel,
                            srcTexel(int64_t(U), int64_t(V), int64_t(W)),
                            SrcTexelSize);
                continue;
              }
              std::array<double, 4> Sample{};
              if (Error E =
                      srcColor(int64_t(U), int64_t(V), int64_t(W), Sample))
                return E;
              MutableArrayRef<uint8_t> Out(static_cast<uint8_t *>(DstTexel),
                                           DstTexelSize);
              if (Error E = feme::graphics::packClearColor(Dst->format(),
                                                           Sample, Out))
                return E;
              continue;
            }

            // Trilinear (roadmap L228(g) generalized the pre-existing
            // bilinear X/Y-only case to a third, Z axis): unpack the
            // eight neighbors (four per Z-plane, following the same
            // scheme the original four-neighbor X/Y case used), weight
            // them, repack into the destination's own format. A 2D/
            // 2D-array region's own `W` is always an integer plus exactly
            // 0.5 (`DstDepth == 1` forces `Tz == 0.5` and `SrcZ0 == SrcZ1
            // - 1`), so `WZ` collapses to `0` and this reduces to the
            // original bilinear case's four-neighbor result exactly (the
            // `Z0 + 1` neighbor's own weight is always `0` in that case).
            double FX = U - 0.5, FY = V - 0.5, FZ = W - 0.5;
            int64_t X0 = int64_t(std::floor(FX)), Y0 = int64_t(std::floor(FY)),
                    Z0 = int64_t(std::floor(FZ));
            double WX = FX - X0, WY = FY - Y0, WZ = FZ - Z0;
            std::array<double, 4> Accum{};
            const std::tuple<int64_t, int64_t, int64_t> Neighbors[8] = {
                {X0, Y0, Z0},         {X0 + 1, Y0, Z0},
                {X0, Y0 + 1, Z0},     {X0 + 1, Y0 + 1, Z0},
                {X0, Y0, Z0 + 1},     {X0 + 1, Y0, Z0 + 1},
                {X0, Y0 + 1, Z0 + 1}, {X0 + 1, Y0 + 1, Z0 + 1}};
            const double Weights[8] = {
                (1 - WX) * (1 - WY) * (1 - WZ), WX * (1 - WY) * (1 - WZ),
                (1 - WX) * WY * (1 - WZ),       WX * WY * (1 - WZ),
                (1 - WX) * (1 - WY) * WZ,       WX * (1 - WY) * WZ,
                (1 - WX) * WY * WZ,             WX * WY * WZ};
            for (unsigned N = 0; N != 8; ++N) {
              std::array<double, 4> Sample{};
              if (Error E =
                      srcColor(std::get<0>(Neighbors[N]),
                              std::get<1>(Neighbors[N]),
                              std::get<2>(Neighbors[N]), Sample))
                return E;
              for (unsigned C = 0; C != 4; ++C)
                Accum[C] += Sample[C] * Weights[N];
            }
            MutableArrayRef<uint8_t> Out(static_cast<uint8_t *>(DstTexel),
                                         DstTexelSize);
            if (Error E =
                    feme::graphics::packClearColor(Dst->format(), Accum, Out))
              return E;
          }
        }
      }
    }
  }
  return Error::success();
}

Error runResolveImage(Image *Src, Image *Dst,
                      ArrayRef<VkImageResolve> Regions) {
  if (Error E = checkImagePair(Src, Dst, "resolve"))
    return E;
  if (Dst->sampleCount() != 1)
    return createStringError(inconvertibleErrorCode(),
                             "a resolve destination must be single-sample");
  // Roadmap E22: a block-compressed format is never multisampled in real
  // Vulkan (`Image.h`'s file comment already relied on this to keep
  // `computeSubresourceLayouts`'s `SampleStride` math simple), so a
  // resolve of one is meaningless input rather than a case this ICD
  // silently mishandles by calling the now block-compressed-unaware
  // `texelPointer` below.
  if (feme::cpu::isBlockCompressedFormat(Src->format()))
    return createStringError(inconvertibleErrorCode(),
                             "resolving a block-compressed image is not "
                             "meaningful (never multisampled)");
  uint32_t Samples = Src->sampleCount();
  uint32_t TexelSize = formatElementSize(Src->format());

  for (const VkImageResolve &Region : Regions) {
    uint32_t SrcLevel = Region.srcSubresource.mipLevel;
    uint32_t DstLevel = Region.dstSubresource.mipLevel;
    if (SrcLevel >= Src->mipLevels() || DstLevel >= Dst->mipLevels())
      return createStringError(inconvertibleErrorCode(),
                               "a resolve region names a mip level out of "
                               "range");
    uint32_t LayerCount =
        std::min(Src->resolvedLayerCount(Region.srcSubresource.baseArrayLayer,
                                         Region.srcSubresource.layerCount),
                 Dst->resolvedLayerCount(Region.dstSubresource.baseArrayLayer,
                                         Region.dstSubresource.layerCount));
    for (uint32_t Layer = 0; Layer != LayerCount; ++Layer)
      for (uint32_t Z = 0; Z != Region.extent.depth; ++Z)
        for (uint32_t Y = 0; Y != Region.extent.height; ++Y)
          for (uint32_t X = 0; X != Region.extent.width; ++X) {
            void *DstTexel = Dst->texelPointer(
                DstLevel, Region.dstSubresource.baseArrayLayer + Layer,
                Region.dstOffset.x + X, Region.dstOffset.y + Y,
                Region.dstOffset.z + Z);
            // Roadmap E16 (VK_EXT_image_robustness/robustImageAccess): a
            // destination coordinate beyond Dst's declared extent
            // discards this whole texel (read and write) rather than
            // faulting through a null pointer.
            if (!DstTexel)
              continue;

            std::array<double, 4> Accum{};
            bool SrcOutOfBounds = false;
            for (uint32_t S = 0; S != Samples; ++S) {
              const void *SrcTexel = Src->texelPointer(
                  SrcLevel, Region.srcSubresource.baseArrayLayer + Layer,
                  Region.srcOffset.x + X, Region.srcOffset.y + Y,
                  Region.srcOffset.z + Z, S);
              // Same discard for a source coordinate beyond Src's own
              // declared extent.
              if (!SrcTexel) {
                SrcOutOfBounds = true;
                break;
              }
              std::array<double, 4> Sample{};
              if (Error E = feme::graphics::unpackColor(
                      Src->format(),
                      ArrayRef<uint8_t>(static_cast<const uint8_t *>(SrcTexel),
                                        TexelSize),
                      Sample))
                return E;
              for (unsigned C = 0; C != 4; ++C)
                Accum[C] += Sample[C];
            }
            if (SrcOutOfBounds)
              continue;
            for (unsigned C = 0; C != 4; ++C)
              Accum[C] /= Samples;
            MutableArrayRef<uint8_t> Out(static_cast<uint8_t *>(DstTexel),
                                         TexelSize);
            if (Error E =
                    feme::graphics::packClearColor(Src->format(), Accum, Out))
              return E;
          }
  }
  return Error::success();
}

} // namespace feme::vulkan
