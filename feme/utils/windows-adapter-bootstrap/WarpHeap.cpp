//===- WarpHeap.cpp - Owned buffer heap DDIs
//-------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "WarpHeap.h"

#include "BootstrapAudit.h"
#include "WarpAllocationInfo.h"

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
#include "feme/Image/SubresourceLayout.h"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <limits>
#include <memory>
#include <new>
#include <utility>

namespace feme {
namespace probe {
UINT warpFormatElementSize(DXGI_FORMAT Format) {
  switch (Format) {
  case DXGI_FORMAT_R8_UNORM:
  case DXGI_FORMAT_R8_SNORM:
  case DXGI_FORMAT_R8_UINT:
  case DXGI_FORMAT_R8_SINT:
    return 1;
  case DXGI_FORMAT_R16_FLOAT:
  case DXGI_FORMAT_R16_UNORM:
  case DXGI_FORMAT_R16_SNORM:
  case DXGI_FORMAT_R16_UINT:
  case DXGI_FORMAT_R16_SINT:
  case DXGI_FORMAT_R8G8_UNORM:
  case DXGI_FORMAT_R8G8_SNORM:
  case DXGI_FORMAT_R8G8_UINT:
  case DXGI_FORMAT_R8G8_SINT:
  case DXGI_FORMAT_B5G6R5_UNORM:
  case DXGI_FORMAT_B5G5R5A1_UNORM:
  case DXGI_FORMAT_B4G4R4A4_UNORM:
  case DXGI_FORMAT_A4B4G4R4_UNORM:
    return 2;
  case DXGI_FORMAT_R8G8B8A8_UNORM:
  case DXGI_FORMAT_R8G8B8A8_SNORM:
  case DXGI_FORMAT_R8G8B8A8_UINT:
  case DXGI_FORMAT_R8G8B8A8_SINT:
  case DXGI_FORMAT_B8G8R8A8_UNORM:
  case DXGI_FORMAT_B8G8R8X8_UNORM:
  case DXGI_FORMAT_R32_FLOAT:
  case DXGI_FORMAT_R32_UINT:
  case DXGI_FORMAT_R32_SINT:
  case DXGI_FORMAT_R16G16_UNORM:
  case DXGI_FORMAT_R16G16_SNORM:
  case DXGI_FORMAT_R16G16_UINT:
  case DXGI_FORMAT_R16G16_SINT:
  case DXGI_FORMAT_R16G16_FLOAT:
  case DXGI_FORMAT_R10G10B10A2_UNORM:
  case DXGI_FORMAT_R10G10B10A2_UINT:
  case DXGI_FORMAT_R11G11B10_FLOAT:
  case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
    return 4;
  case DXGI_FORMAT_R32G32_FLOAT:
  case DXGI_FORMAT_R32G32_UINT:
  case DXGI_FORMAT_R32G32_SINT:
  case DXGI_FORMAT_R16G16B16A16_FLOAT:
  case DXGI_FORMAT_R16G16B16A16_UNORM:
  case DXGI_FORMAT_R16G16B16A16_SNORM:
  case DXGI_FORMAT_R16G16B16A16_UINT:
  case DXGI_FORMAT_R16G16B16A16_SINT:
    return 8;
  case DXGI_FORMAT_R32G32B32_FLOAT:
  case DXGI_FORMAT_R32G32B32_UINT:
  case DXGI_FORMAT_R32G32B32_SINT:
    return 12;
  case DXGI_FORMAT_R32G32B32A32_FLOAT:
  case DXGI_FORMAT_R32G32B32A32_UINT:
  case DXGI_FORMAT_R32G32B32A32_SINT:
    return 16;
  default:
    return 0;
  }
}

bool warpTypedUAVFormat(DXGI_FORMAT Format) {
  switch (Format) {
  case DXGI_FORMAT_A8_UNORM:
    return true;
  case DXGI_FORMAT_B8G8R8X8_UNORM:
  case DXGI_FORMAT_R32G32B32_FLOAT:
  case DXGI_FORMAT_R32G32B32_UINT:
  case DXGI_FORMAT_R32G32B32_SINT:
    return false;
  default:
    return warpFormatElementSize(Format) != 0;
  }
}

DXGI_FORMAT warpTextureFormatFamily(DXGI_FORMAT Format) {
  switch (Format) {
  case DXGI_FORMAT_BC1_TYPELESS:
  case DXGI_FORMAT_BC1_UNORM:
  case DXGI_FORMAT_BC1_UNORM_SRGB:
    return DXGI_FORMAT_BC1_TYPELESS;
  case DXGI_FORMAT_BC2_TYPELESS:
  case DXGI_FORMAT_BC2_UNORM:
  case DXGI_FORMAT_BC2_UNORM_SRGB:
    return DXGI_FORMAT_BC2_TYPELESS;
  case DXGI_FORMAT_BC3_TYPELESS:
  case DXGI_FORMAT_BC3_UNORM:
  case DXGI_FORMAT_BC3_UNORM_SRGB:
    return DXGI_FORMAT_BC3_TYPELESS;
  case DXGI_FORMAT_BC4_TYPELESS:
  case DXGI_FORMAT_BC4_UNORM:
  case DXGI_FORMAT_BC4_SNORM:
    return DXGI_FORMAT_BC4_TYPELESS;
  case DXGI_FORMAT_BC5_TYPELESS:
  case DXGI_FORMAT_BC5_UNORM:
  case DXGI_FORMAT_BC5_SNORM:
    return DXGI_FORMAT_BC5_TYPELESS;
  case DXGI_FORMAT_BC6H_TYPELESS:
  case DXGI_FORMAT_BC6H_UF16:
  case DXGI_FORMAT_BC6H_SF16:
    return DXGI_FORMAT_BC6H_TYPELESS;
  case DXGI_FORMAT_BC7_TYPELESS:
  case DXGI_FORMAT_BC7_UNORM:
  case DXGI_FORMAT_BC7_UNORM_SRGB:
    return DXGI_FORMAT_BC7_TYPELESS;
  case DXGI_FORMAT_R8_TYPELESS:
  case DXGI_FORMAT_R8_UNORM:
  case DXGI_FORMAT_R8_SNORM:
  case DXGI_FORMAT_R8_UINT:
  case DXGI_FORMAT_R8_SINT:
    return DXGI_FORMAT_R8_TYPELESS;
  case DXGI_FORMAT_R8G8_TYPELESS:
  case DXGI_FORMAT_R8G8_UNORM:
  case DXGI_FORMAT_R8G8_SNORM:
  case DXGI_FORMAT_R8G8_UINT:
  case DXGI_FORMAT_R8G8_SINT:
    return DXGI_FORMAT_R8G8_TYPELESS;
  case DXGI_FORMAT_R16_TYPELESS:
  case DXGI_FORMAT_R16_UNORM:
  case DXGI_FORMAT_R16_SNORM:
  case DXGI_FORMAT_R16_FLOAT:
  case DXGI_FORMAT_R16_UINT:
  case DXGI_FORMAT_R16_SINT:
  case DXGI_FORMAT_D16_UNORM:
    return DXGI_FORMAT_R16_TYPELESS;
  case DXGI_FORMAT_R8G8B8A8_TYPELESS:
  case DXGI_FORMAT_R8G8B8A8_UNORM:
  case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
  case DXGI_FORMAT_R8G8B8A8_SNORM:
  case DXGI_FORMAT_R8G8B8A8_UINT:
  case DXGI_FORMAT_R8G8B8A8_SINT:
    return DXGI_FORMAT_R8G8B8A8_TYPELESS;
  case DXGI_FORMAT_R16G16_TYPELESS:
  case DXGI_FORMAT_R16G16_UNORM:
  case DXGI_FORMAT_R16G16_SNORM:
  case DXGI_FORMAT_R16G16_UINT:
  case DXGI_FORMAT_R16G16_SINT:
  case DXGI_FORMAT_R16G16_FLOAT:
    return DXGI_FORMAT_R16G16_TYPELESS;
  case DXGI_FORMAT_R10G10B10A2_TYPELESS:
  case DXGI_FORMAT_R10G10B10A2_UNORM:
  case DXGI_FORMAT_R10G10B10A2_UINT:
  // Like stock, XR_BIAS shares the 10:10:10:2 cast set; D3D12 creates and
  // copies it but exposes no views.
  case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM:
    return DXGI_FORMAT_R10G10B10A2_TYPELESS;
  case DXGI_FORMAT_B8G8R8A8_TYPELESS:
  case DXGI_FORMAT_B8G8R8A8_UNORM:
  case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    return DXGI_FORMAT_B8G8R8A8_TYPELESS;
  case DXGI_FORMAT_B8G8R8X8_TYPELESS:
  case DXGI_FORMAT_B8G8R8X8_UNORM:
  case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    return DXGI_FORMAT_B8G8R8X8_TYPELESS;
  // Formats without a typeless family only cast to themselves.
  case DXGI_FORMAT_R11G11B10_FLOAT:
  case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
  case DXGI_FORMAT_A8_UNORM:
  case DXGI_FORMAT_B5G6R5_UNORM:
  case DXGI_FORMAT_B5G5R5A1_UNORM:
  case DXGI_FORMAT_B4G4R4A4_UNORM:
  case DXGI_FORMAT_A4B4G4R4_UNORM:
  case DXGI_FORMAT_R8G8_B8G8_UNORM:
  case DXGI_FORMAT_G8R8_G8B8_UNORM:
  case DXGI_FORMAT_AYUV:
  case DXGI_FORMAT_Y410:
  case DXGI_FORMAT_Y416:
  case DXGI_FORMAT_YUY2:
  case DXGI_FORMAT_Y210:
  case DXGI_FORMAT_Y216:
    return Format;
  case DXGI_FORMAT_R32_TYPELESS:
  case DXGI_FORMAT_R32_FLOAT:
  case DXGI_FORMAT_R32_UINT:
  case DXGI_FORMAT_R32_SINT:
  case DXGI_FORMAT_D32_FLOAT:
    return DXGI_FORMAT_R32_TYPELESS;
  case DXGI_FORMAT_R24G8_TYPELESS:
  case DXGI_FORMAT_D24_UNORM_S8_UINT:
  case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
  case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    return DXGI_FORMAT_R24G8_TYPELESS;
  case DXGI_FORMAT_R32G8X24_TYPELESS:
  case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
  case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
  case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    return DXGI_FORMAT_R32G8X24_TYPELESS;
  case DXGI_FORMAT_R32G32B32_TYPELESS:
  case DXGI_FORMAT_R32G32B32_FLOAT:
  case DXGI_FORMAT_R32G32B32_UINT:
  case DXGI_FORMAT_R32G32B32_SINT:
    return DXGI_FORMAT_R32G32B32_TYPELESS;
  case DXGI_FORMAT_R16G16B16A16_TYPELESS:
  case DXGI_FORMAT_R16G16B16A16_FLOAT:
  case DXGI_FORMAT_R16G16B16A16_UNORM:
  case DXGI_FORMAT_R16G16B16A16_SNORM:
  case DXGI_FORMAT_R16G16B16A16_UINT:
  case DXGI_FORMAT_R16G16B16A16_SINT:
    return DXGI_FORMAT_R16G16B16A16_TYPELESS;
  case DXGI_FORMAT_R32G32_TYPELESS:
  case DXGI_FORMAT_R32G32_FLOAT:
  case DXGI_FORMAT_R32G32_UINT:
  case DXGI_FORMAT_R32G32_SINT:
    return DXGI_FORMAT_R32G32_TYPELESS;
  case DXGI_FORMAT_R32G32B32A32_TYPELESS:
  case DXGI_FORMAT_R32G32B32A32_FLOAT:
  case DXGI_FORMAT_R32G32B32A32_UINT:
  case DXGI_FORMAT_R32G32B32A32_SINT:
    return DXGI_FORMAT_R32G32B32A32_TYPELESS;
  default:
    return DXGI_FORMAT_UNKNOWN;
  }
}

UINT warpTextureElementSize(DXGI_FORMAT Format) {
  switch (warpTextureFormatFamily(Format)) {
  case DXGI_FORMAT_BC1_TYPELESS:
  case DXGI_FORMAT_BC4_TYPELESS:
    return 8;
  case DXGI_FORMAT_BC2_TYPELESS:
  case DXGI_FORMAT_BC3_TYPELESS:
  case DXGI_FORMAT_BC5_TYPELESS:
  case DXGI_FORMAT_BC6H_TYPELESS:
  case DXGI_FORMAT_BC7_TYPELESS:
    return 16;
  case DXGI_FORMAT_R8_TYPELESS:
  case DXGI_FORMAT_A8_UNORM:
    return 1;
  case DXGI_FORMAT_R8G8_TYPELESS:
  case DXGI_FORMAT_R16_TYPELESS:
  case DXGI_FORMAT_B5G6R5_UNORM:
  case DXGI_FORMAT_B5G5R5A1_UNORM:
  case DXGI_FORMAT_B4G4R4A4_UNORM:
  case DXGI_FORMAT_A4B4G4R4_UNORM:
    return 2;
  case DXGI_FORMAT_R8G8B8A8_TYPELESS:
  case DXGI_FORMAT_B8G8R8A8_TYPELESS:
  case DXGI_FORMAT_B8G8R8X8_TYPELESS:
  case DXGI_FORMAT_R10G10B10A2_TYPELESS:
  case DXGI_FORMAT_R11G11B10_FLOAT:
  case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
  case DXGI_FORMAT_R16G16_TYPELESS:
  case DXGI_FORMAT_R32_TYPELESS:
  case DXGI_FORMAT_R24G8_TYPELESS:
  // Packed 4:2:2 formats store one 4-byte block per horizontal pixel pair.
  case DXGI_FORMAT_R8G8_B8G8_UNORM:
  case DXGI_FORMAT_G8R8_G8B8_UNORM:
  case DXGI_FORMAT_YUY2:
  case DXGI_FORMAT_AYUV:
  case DXGI_FORMAT_Y410:
    return 4;
  case DXGI_FORMAT_R16G16B16A16_TYPELESS:
  case DXGI_FORMAT_R32G32_TYPELESS:
  case DXGI_FORMAT_R32G8X24_TYPELESS:
  case DXGI_FORMAT_Y416:
  case DXGI_FORMAT_Y210:
  case DXGI_FORMAT_Y216:
    return 8;
  case DXGI_FORMAT_R32G32B32_TYPELESS:
    return 12;
  case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    return 16;
  default:
    return 0;
  }
}

UINT warpTextureBlockExtent(DXGI_FORMAT Format) {
  switch (warpTextureFormatFamily(Format)) {
  case DXGI_FORMAT_BC1_TYPELESS:
  case DXGI_FORMAT_BC2_TYPELESS:
  case DXGI_FORMAT_BC3_TYPELESS:
  case DXGI_FORMAT_BC4_TYPELESS:
  case DXGI_FORMAT_BC5_TYPELESS:
  case DXGI_FORMAT_BC6H_TYPELESS:
  case DXGI_FORMAT_BC7_TYPELESS:
    return 4;
  default:
    return 1;
  }
}

UINT warpTextureBlockWidth(DXGI_FORMAT Format) {
  switch (Format) {
  case DXGI_FORMAT_R8G8_B8G8_UNORM:
  case DXGI_FORMAT_G8R8_G8B8_UNORM:
  case DXGI_FORMAT_YUY2:
  case DXGI_FORMAT_Y210:
  case DXGI_FORMAT_Y216:
    return 2;
  default:
    return warpTextureBlockExtent(Format);
  }
}

// Formats that shaders read through SRVs but never write through typed UAVs.
static bool isSampledOnlyFormat(DXGI_FORMAT Format) {
  return Format == DXGI_FORMAT_R8G8_B8G8_UNORM ||
         Format == DXGI_FORMAT_G8R8_G8B8_UNORM ||
         Format == DXGI_FORMAT_R24_UNORM_X8_TYPELESS ||
         Format == DXGI_FORMAT_X24_TYPELESS_G8_UINT ||
         Format == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS ||
         Format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT ||
         Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
         Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
         Format == DXGI_FORMAT_B8G8R8X8_UNORM ||
         Format == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB ||
         Format == DXGI_FORMAT_R32G32B32_FLOAT ||
         Format == DXGI_FORMAT_R32G32B32_UINT ||
         Format == DXGI_FORMAT_R32G32B32_SINT;
}

// Like stock, a resource may carry UAV permission when a member of its cast
// family has typed UAVs; the sRGB views themselves stay sampled-only.
static bool rejectsUAVPermission(DXGI_FORMAT Format) {
  return isSampledOnlyFormat(Format) &&
         Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB &&
         Format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
}

bool warpTextureViewFormatCompatible(DXGI_FORMAT Resource, DXGI_FORMAT View) {
  if (!warpTypedUAVFormat(View) && !isSampledOnlyFormat(View) &&
      View != DXGI_FORMAT_BC1_UNORM && View != DXGI_FORMAT_BC1_UNORM_SRGB &&
      View != DXGI_FORMAT_BC2_UNORM && View != DXGI_FORMAT_BC2_UNORM_SRGB &&
      View != DXGI_FORMAT_BC3_UNORM && View != DXGI_FORMAT_BC3_UNORM_SRGB &&
      View != DXGI_FORMAT_BC4_UNORM && View != DXGI_FORMAT_BC4_SNORM &&
      View != DXGI_FORMAT_BC5_UNORM && View != DXGI_FORMAT_BC5_SNORM &&
      View != DXGI_FORMAT_BC6H_UF16 && View != DXGI_FORMAT_BC6H_SF16 &&
      View != DXGI_FORMAT_BC7_UNORM && View != DXGI_FORMAT_BC7_UNORM_SRGB)
    return false;
  if (Resource == View || Resource == warpTextureFormatFamily(View))
    return true;
  // Relaxed format casting views a fully typed resource in any format of its
  // family; the runtime has already validated the cast.
  if (DXGI_FORMAT Family = warpTextureFormatFamily(Resource);
      Family != DXGI_FORMAT_UNKNOWN && Family == warpTextureFormatFamily(View))
    return true;
  // Stock admits same-interpretation casts of fully typed depth formats, and
  // video formats only through the stock RGBA alias of their packed texels.
  switch (Resource) {
  case DXGI_FORMAT_D32_FLOAT:
    return View == DXGI_FORMAT_R32_FLOAT;
  case DXGI_FORMAT_D16_UNORM:
    return View == DXGI_FORMAT_R16_UNORM;
  case DXGI_FORMAT_D24_UNORM_S8_UINT:
    return View == DXGI_FORMAT_R24_UNORM_X8_TYPELESS ||
           View == DXGI_FORMAT_X24_TYPELESS_G8_UINT;
  case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    return View == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS ||
           View == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
  case DXGI_FORMAT_AYUV:
  case DXGI_FORMAT_YUY2:
    return View == DXGI_FORMAT_R8G8B8A8_UNORM ||
           View == DXGI_FORMAT_R8G8B8A8_UINT;
  case DXGI_FORMAT_Y410:
    return View == DXGI_FORMAT_R10G10B10A2_UNORM ||
           View == DXGI_FORMAT_R10G10B10A2_UINT;
  case DXGI_FORMAT_Y416:
  case DXGI_FORMAT_Y210:
  case DXGI_FORMAT_Y216:
    return View == DXGI_FORMAT_R16G16B16A16_UNORM ||
           View == DXGI_FORMAT_R16G16B16A16_UINT;
  default:
    return false;
  }
}

bool warpRenderTargetFormat(DXGI_FORMAT Format) {
  switch (Format) {
  case DXGI_FORMAT_R32G32B32A32_FLOAT:
  case DXGI_FORMAT_R32G32B32A32_UINT:
  case DXGI_FORMAT_R32G32B32A32_SINT:
  case DXGI_FORMAT_R32G32B32_FLOAT:
  case DXGI_FORMAT_R32G32B32_UINT:
  case DXGI_FORMAT_R32G32B32_SINT:
  case DXGI_FORMAT_R16G16B16A16_FLOAT:
  case DXGI_FORMAT_R16G16B16A16_UNORM:
  case DXGI_FORMAT_R16G16B16A16_UINT:
  case DXGI_FORMAT_R16G16B16A16_SNORM:
  case DXGI_FORMAT_R16G16B16A16_SINT:
  case DXGI_FORMAT_R32G32_FLOAT:
  case DXGI_FORMAT_R32G32_UINT:
  case DXGI_FORMAT_R32G32_SINT:
  case DXGI_FORMAT_R10G10B10A2_UNORM:
  case DXGI_FORMAT_R10G10B10A2_UINT:
  case DXGI_FORMAT_R11G11B10_FLOAT:
  case DXGI_FORMAT_R8G8B8A8_UNORM:
  case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
  case DXGI_FORMAT_R8G8B8A8_UINT:
  case DXGI_FORMAT_R8G8B8A8_SNORM:
  case DXGI_FORMAT_R8G8B8A8_SINT:
  case DXGI_FORMAT_R16G16_FLOAT:
  case DXGI_FORMAT_R16G16_UNORM:
  case DXGI_FORMAT_R16G16_UINT:
  case DXGI_FORMAT_R16G16_SNORM:
  case DXGI_FORMAT_R16G16_SINT:
  case DXGI_FORMAT_R32_FLOAT:
  case DXGI_FORMAT_R32_UINT:
  case DXGI_FORMAT_R32_SINT:
  case DXGI_FORMAT_R8G8_UNORM:
  case DXGI_FORMAT_R8G8_UINT:
  case DXGI_FORMAT_R8G8_SNORM:
  case DXGI_FORMAT_R8G8_SINT:
  case DXGI_FORMAT_R16_FLOAT:
  case DXGI_FORMAT_R16_UNORM:
  case DXGI_FORMAT_R16_UINT:
  case DXGI_FORMAT_R16_SNORM:
  case DXGI_FORMAT_R16_SINT:
  case DXGI_FORMAT_R8_UNORM:
  case DXGI_FORMAT_R8_UINT:
  case DXGI_FORMAT_R8_SNORM:
  case DXGI_FORMAT_R8_SINT:
  case DXGI_FORMAT_A8_UNORM:
  case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
  case DXGI_FORMAT_B5G6R5_UNORM:
  case DXGI_FORMAT_B5G5R5A1_UNORM:
  case DXGI_FORMAT_B8G8R8A8_UNORM:
  case DXGI_FORMAT_B8G8R8X8_UNORM:
  case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
  case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
  case DXGI_FORMAT_B4G4R4A4_UNORM:
  case DXGI_FORMAT_A4B4G4R4_UNORM:
    return true;
  default:
    return false;
  }
}

bool warpMultisampleRenderTargetFormat(DXGI_FORMAT Format) {
  return warpRenderTargetFormat(Format) || Format == DXGI_FORMAT_D16_UNORM ||
         Format == DXGI_FORMAT_D24_UNORM_S8_UINT ||
         Format == DXGI_FORMAT_D32_FLOAT ||
         Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
}

bool warpMultisampleLoadFormat(DXGI_FORMAT Format) {
  return warpRenderTargetFormat(Format) ||
         Format == DXGI_FORMAT_R24_UNORM_X8_TYPELESS ||
         Format == DXGI_FORMAT_X24_TYPELESS_G8_UINT ||
         Format == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS ||
         Format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
}

UINT warpMultisampleQualityLevels(DXGI_FORMAT Format, UINT SampleCount) {
  if (SampleCount != 2 && SampleCount != 4 && SampleCount != 8 &&
      SampleCount != 16)
    return 0;
  if (warpMultisampleRenderTargetFormat(Format))
    return 1;
  // A typeless format inherits multisampling from its cast set.
  auto Family = warpTextureFormatFamily(Format);
  if (Family != Format)
    return 0;
  for (UINT Value = 1; Value <= DXGI_FORMAT_A4B4G4R4_UNORM; ++Value) {
    auto Member = static_cast<DXGI_FORMAT>(Value);
    if (Member != Format && warpTextureFormatFamily(Member) == Family &&
        warpMultisampleRenderTargetFormat(Member))
      return 1;
  }
  return 0;
}

bool warpTextureCopyFormatsCompatible(DXGI_FORMAT Source,
                                      DXGI_FORMAT Destination) {
  auto Family = warpTextureFormatFamily(Source);
  return Family != DXGI_FORMAT_UNKNOWN &&
         Family == warpTextureFormatFamily(Destination);
}

UINT warpFormatComponentType(DXGI_FORMAT Format) {
  switch (Format) {
  case DXGI_FORMAT_R8_UINT:
  case DXGI_FORMAT_R8G8_UINT:
  case DXGI_FORMAT_R8G8B8A8_UINT:
  case DXGI_FORMAT_R16_UINT:
  case DXGI_FORMAT_R16G16_UINT:
  case DXGI_FORMAT_R16G16B16A16_UINT:
  case DXGI_FORMAT_R32_UINT:
  case DXGI_FORMAT_R32G32_UINT:
  case DXGI_FORMAT_R32G32B32_UINT:
  case DXGI_FORMAT_R32G32B32A32_UINT:
  case DXGI_FORMAT_R10G10B10A2_UINT:
  case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
  case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    return 2;
  case DXGI_FORMAT_R8_SINT:
  case DXGI_FORMAT_R8G8_SINT:
  case DXGI_FORMAT_R8G8B8A8_SINT:
  case DXGI_FORMAT_R16_SINT:
  case DXGI_FORMAT_R16G16_SINT:
  case DXGI_FORMAT_R16G16B16A16_SINT:
  case DXGI_FORMAT_R32_SINT:
  case DXGI_FORMAT_R32G32_SINT:
  case DXGI_FORMAT_R32G32B32_SINT:
  case DXGI_FORMAT_R32G32B32A32_SINT:
    return 3;
  case DXGI_FORMAT_R32G32B32_FLOAT:
    return 1;
  default:
    return warpTextureViewFormatCompatible(Format, Format) ? 1 : 0;
  }
}

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
bool warpTiledFormat(DXGI_FORMAT Format) {
  // The formats the runtime reports D3D12_FORMAT_SUPPORT2_TILED for at
  // tier 3 (it derives the bit itself; stock WARP's DDI never sets it):
  // power-of-two element texture formats except the depth-stencil families
  // and 4:2:2 pairs.
  UINT Value = static_cast<UINT>(Format);
  return (Value >= DXGI_FORMAT_R32G32B32A32_TYPELESS &&
          Value <= DXGI_FORMAT_R32G32B32A32_SINT) ||
         (Value >= DXGI_FORMAT_R16G16B16A16_TYPELESS &&
          Value <= DXGI_FORMAT_R32G32_SINT) ||
         (Value >= DXGI_FORMAT_R10G10B10A2_TYPELESS &&
          Value <= DXGI_FORMAT_R32_SINT) ||
         (Value >= DXGI_FORMAT_R8G8_TYPELESS &&
          Value <= DXGI_FORMAT_A8_UNORM) ||
         Value == DXGI_FORMAT_R9G9B9E5_SHAREDEXP ||
         (Value >= DXGI_FORMAT_BC1_TYPELESS &&
          Value <= DXGI_FORMAT_BC7_UNORM_SRGB) ||
         Value == DXGI_FORMAT_B4G4R4A4_UNORM ||
         Value == DXGI_FORMAT_A4B4G4R4_UNORM;
}
#endif

namespace {
constexpr UINT32 BufferAlignment = 64 * 1024;
std::atomic<UINT> AppCreated{0}, AppDestroyed{0}, AppMaps{0}, AppUnmaps{0};
std::atomic<UINT> AppMakeResident{0}, AppEvict{0};
std::atomic<bool> HasRTPagingQueue{false};

struct HeapState {
  WarpDeviceState *Owner;
  HANDLE RTResource;
  SIZE_T ByteSize;
  D3D12DDI_CPU_PAGE_PROPERTY CPUPageProperty;
  D3DKMT_HANDLE Allocation = 0;
  void *Memory = nullptr;
  bool Locked = false;
  SRWLOCK MapLock = SRWLOCK_INIT;
  SIZE_T MapCount = 0;
  SIZE_T ResourceCount = 0;
  // Residents of ResourceCount that never write the heap memory directly:
  // tiled shadows, which reach it only by flushing, and the resource created
  // with the heap. A heap mapped into tiles is either an application heap,
  // whose creation resource is the runtime's unaddressable backing buffer, or
  // a shadowed resource's own committed heap.
  SIZE_T IndirectCount = 0;
  WarpCpuPageableRegistration Registration{};
  SIZE_T AllocationByteSize = 0;
  WarpMemoryReservation Charge{};
};

/// Pin registered handles through validation and use.
class PageableAccess {
  WarpDeviceState *Owner;

public:
  explicit PageableAccess(WarpDeviceState *Owner) : Owner(Owner) {
    AcquireSRWLockShared(&Owner->CpuPageableLock);
  }
  ~PageableAccess() { ReleaseSRWLockShared(&Owner->CpuPageableLock); }
  PageableAccess(const PageableAccess &) = delete;
  PageableAccess &operator=(const PageableAccess &) = delete;

  bool contains(const void *Handle, D3D12DDI_HANDLETYPE Type) const {
    for (auto *Entry = Owner->CpuPageableList; Entry; Entry = Entry->Next)
      if (Entry->Handle == Handle && Entry->Type == Type)
        return true;
    return false;
  }
};

struct ResourceGeometry {
  UINT64 ByteSize = 0;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  std::array<feme::cpu::FemeImageSubresourceLayout,
             WarpSharedTextureLayout::MaxMips>
      Mips{};
  UINT MipCount = 0;
#endif
};

struct PendingTransition {
  bool Active = false;
  D3D12DDI_RESOURCE_STATES Before = D3D12DDI_RESOURCE_STATE_COMMON;
  D3D12DDI_RESOURCE_STATES After = D3D12DDI_RESOURCE_STATE_COMMON;
};

struct ExecutionState {
  D3D12DDI_RESOURCE_STATES State = D3D12DDI_RESOURCE_STATE_COMMON;
  UINT64 LastBatch = 0;
  bool PromotedRead = false;
};

struct ResourceHistory {
  std::unique_ptr<PendingTransition[]> Pending;
  std::unique_ptr<ExecutionState[]> Execution;

  HRESULT allocate(const D3D12DDIARG_CREATERESOURCE_0003 &Desc);
};

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
constexpr UINT64 TileBytes = 64 * 1024;

/// A resource tile's backing: a heap and byte offset, or null when unmapped.
struct TileRef {
  HeapState *Heap = nullptr;
  UINT64 Offset = 0;
};

struct TiledSubresource {
  UINT64 FirstTile = 0;
  UINT TilesX = 0, TilesY = 0, TilesZ = 0;
  UINT BlocksX = 0, BlocksY = 0, BlocksZ = 0;
};
// FeMeWarpTileResidency reads these layouts directly.
static_assert(offsetof(TileRef, Heap) == 0 && sizeof(HeapState *) == 8);
static_assert(offsetof(TiledSubresource, FirstTile) == 0 &&
              offsetof(TiledSubresource, TilesX) == 8 &&
              offsetof(TiledSubresource, TilesY) == 12);

/// 64KB-tiled storage. Shaders and copies address a linear shadow in FeMe's
/// usual geometry; execution batches and barriers gather it from the mapped
/// tiles and write changed runs back, so tile memory always holds stock's
/// in-tile layout for CPU access, aliasing and CopyTiles.
struct TiledState {
  HeapState Shadow;
  unsigned char *Snapshot = nullptr;
  UINT64 ShadowBytes = 0;
  // Committed or placed storage; reserved resources have none.
  HeapState *Backing = nullptr;
  bool Reserved = false;
  bool Buffer = false;
  bool Is3D = false;
  UINT Element = 0;
  UINT Samples = 1;
  UINT TileWidth = 0, TileHeight = 0, TileDepth = 0;
  UINT MipLevels = 1;
  // In-tile element offsets, or-ed per coordinate.
  std::array<UINT, 256> XOffsets{}, YOffsets{};
  std::array<UINT, 64> ZOffsets{};
  std::array<UINT, 16> SampleOffsets{};
  bool RowRuns = false;
  // Committed and placed multisample storage: see forEachQuadRun.
  bool Quads = false;
  UINT Width = 0, Height = 0;
  UINT64 TileCount = 0;
  std::unique_ptr<TileRef[]> Tiles;
  UINT SubresourceCount = 0;
  std::unique_ptr<TiledSubresource[]> Subresources;
  // Synchronization skips shadows that match their tiles: the shadow is
  // write-watched, Dirty holds its written pages, and Stale marks a shadow
  // whose tiles another writer changed since it was loaded at Epoch.
  std::unique_ptr<UINT64[]> Dirty;
  bool Stale = true;
  UINT64 Epoch = 0;
  WarpMemoryReservation Charge{};

  explicit TiledState(WarpDeviceState *Owner)
      : Shadow{Owner, nullptr, 0, D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE} {}
  ~TiledState() {
    if (Shadow.Memory)
      VirtualFree(Shadow.Memory, 0, MEM_RELEASE);
    if (Snapshot)
      VirtualFree(Snapshot, 0, MEM_RELEASE);
  }
  TiledState(const TiledState &) = delete;
  TiledState &operator=(const TiledState &) = delete;
};

bool isTiledLayout(D3D12DDI_TEXTURE_LAYOUT Layout) {
  return Layout == D3D12DDI_TL_64KB_TILE_UNDEFINED_SWIZZLE ||
         Layout == D3D12DDI_TL_64KB_TILE_STANDARD_SWIZZLE;
}

/// The runtime creates resources with the layout allocation info reported:
/// the undefined swizzle comes back as a device-dependent layout, and
/// reserved multisample textures come back as UNDEFINED. Restore the 64KB
/// undefined swizzle the application asked for.
const D3D12DDIARG_CREATERESOURCE_0003 *
normalizeTiledLayout(const D3D12DDIARG_CREATERESOURCE_0003 *Args, bool Reserved,
                     D3D12DDIARG_CREATERESOURCE_0003 &Storage) {
  if (!Args || Args->ResourceType == D3D12DDI_RT_BUFFER)
    return Args;
  UINT Layout = Args->Layout;
  bool DeviceDependent = Layout >= D3D12DDI_TL_DEVICE_DEPENDENT_SWIZZLE_0 &&
                         Layout < D3D12DDI_TL_DEVICE_DEPENDENT_SWIZZLE_0 + 5;
  if (!DeviceDependent && !(Reserved && Layout == D3D12DDI_TL_UNDEFINED))
    return Args;
  Storage = *Args;
  Storage.Layout = D3D12DDI_TL_64KB_TILE_UNDEFINED_SWIZZLE;
  return &Storage;
}

UINT log2Exact(UINT Value) {
  UINT Bits = 0;
  while ((1u << Bits) < Value)
    ++Bits;
  return Bits;
}

// The standard 64KB swizzle's element-address bits, low to high, by
// log2(element bytes): each character consumes that coordinate's next bit.
constexpr const char *StandardSwizzle2D[] = {
    "xxxxyyyyyxyxyxyx", "xxxyyyxyxyxyxyx", "xxyyyxyxyxyxyx", "xyyxxyxyxyxyx",
    "yyxxyxyxyxyx"};
constexpr const char *StandardSwizzle3D[] = {
    "xxxxyyzzzyzyxzyx", "xxxyyzzzyzyxzyx", "xxyyzzyxzyxzyx", "xyyzzxxzyxzyx",
    "yyzzxxzyxzyx"};

/// Fill a tiled texture's tile shape and in-tile offsets.
void describeTileShape(const D3D12DDIARG_CREATERESOURCE_0003 &Desc,
                       TiledState &T) {
  T.Buffer = Desc.ResourceType == D3D12DDI_RT_BUFFER;
  if (T.Buffer) {
    T.Element = 1;
    T.TileWidth = static_cast<UINT>(TileBytes);
    T.TileHeight = T.TileDepth = 1;
    return;
  }
  T.Is3D = Desc.ResourceType == D3D12DDI_RT_TEXTURE3D;
  T.Element = warpTextureElementSize(Desc.Format);
  T.Samples = Desc.SampleDesc.Count;
  T.MipLevels = Desc.MipLevels;
  UINT Bytes = log2Exact(T.Element);
  constexpr UINT Width2D[] = {256, 256, 128, 128, 64};
  constexpr UINT Height2D[] = {256, 128, 128, 64, 64};
  constexpr UINT Width3D[] = {64, 32, 32, 32, 16};
  constexpr UINT Height3D[] = {32, 32, 32, 16, 16};
  constexpr UINT Depth3D[] = {32, 32, 16, 16, 16};
  T.TileWidth = T.Is3D ? Width3D[Bytes] : Width2D[Bytes];
  T.TileHeight = T.Is3D ? Height3D[Bytes] : Height2D[Bytes];
  T.TileDepth = T.Is3D ? Depth3D[Bytes] : 1;
  UINT SampleBits = log2Exact(T.Samples);
  T.TileWidth >>= (SampleBits + 1) / 2;
  T.TileHeight >>= SampleBits / 2;
  UINT WidthBits = log2Exact(T.TileWidth);
  UINT HeightBits = log2Exact(T.TileHeight);
  if (T.Samples > 1) {
    // Pixel quads hold each sample's 2x2 block together.
    for (UINT X = 0; X < T.TileWidth; ++X)
      T.XOffsets[X] = ((X >> 1) << (SampleBits + 2)) | (X & 1);
    for (UINT Y = 0; Y < T.TileHeight; ++Y)
      T.YOffsets[Y] =
          ((Y & 1) << 1) | ((Y >> 1) << (SampleBits + WidthBits + 1));
    for (UINT S = 0; S < T.Samples; ++S)
      T.SampleOffsets[S] = S << 2;
    return;
  }
  if (Desc.Layout == D3D12DDI_TL_64KB_TILE_STANDARD_SWIZZLE) {
    const char *Pattern =
        T.Is3D ? StandardSwizzle3D[Bytes] : StandardSwizzle2D[Bytes];
    UINT Next[3] = {};
    for (UINT Bit = 0; Pattern[Bit]; ++Bit) {
      UINT Axis = Pattern[Bit] - 'x';
      UINT Source = Next[Axis]++;
      auto Deposit = [&](auto &Table, UINT Extent) {
        for (UINT V = 0; V < Extent; ++V)
          if (V & (1u << Source))
            Table[V] |= 1u << Bit;
      };
      if (Axis == 0)
        Deposit(T.XOffsets, T.TileWidth);
      else if (Axis == 1)
        Deposit(T.YOffsets, T.TileHeight);
      else
        Deposit(T.ZOffsets, T.TileDepth);
    }
    return;
  }
  // The deterministic undefined swizzle is row-major within each tile.
  T.RowRuns = true;
  for (UINT X = 0; X < T.TileWidth; ++X)
    T.XOffsets[X] = X;
  for (UINT Y = 0; Y < T.TileHeight; ++Y)
    T.YOffsets[Y] = Y << WidthBits;
  for (UINT Z = 0; Z < T.TileDepth; ++Z)
    T.ZOffsets[Z] = Z << (WidthBits + HeightBits);
}

/// Count tiles in subresource order (mip fastest); every mip has whole tiles.
UINT64 countTiles(const D3D12DDIARG_CREATERESOURCE_0003 &Desc,
                  const TiledState &T, TiledSubresource *Out) {
  if (T.Buffer) {
    UINT64 Count = (Desc.Width + TileBytes - 1) / TileBytes;
    if (Out)
      *Out = {0,
              static_cast<UINT>(Count),
              1,
              1,
              static_cast<UINT>(std::min<UINT64>(Desc.Width, UINT_MAX)),
              1,
              1};
    return Count;
  }
  UINT Block = warpTextureBlockExtent(Desc.Format);
  UINT BlockWidth = warpTextureBlockWidth(Desc.Format);
  UINT Layers = T.Is3D ? 1 : Desc.DepthOrArraySize;
  UINT64 Count = 0;
  for (UINT Layer = 0; Layer < Layers; ++Layer)
    for (UINT Mip = 0; Mip < Desc.MipLevels; ++Mip) {
      UINT Width = std::max(1u, static_cast<UINT>(Desc.Width) >> Mip);
      UINT Height = std::max(1u, Desc.Height >> Mip);
      TiledSubresource S;
      S.FirstTile = Count;
      S.BlocksX = (Width + BlockWidth - 1) / BlockWidth;
      S.BlocksY = (Height + Block - 1) / Block;
      S.BlocksZ = T.Is3D ? std::max(1u, UINT(Desc.DepthOrArraySize) >> Mip) : 1;
      S.TilesX = (S.BlocksX + T.TileWidth - 1) / T.TileWidth;
      S.TilesY = (S.BlocksY + T.TileHeight - 1) / T.TileHeight;
      S.TilesZ = (S.BlocksZ + T.TileDepth - 1) / T.TileDepth;
      Count += UINT64(S.TilesX) * S.TilesY * S.TilesZ;
      if (Out)
        Out[Layer * Desc.MipLevels + Mip] = S;
    }
  return Count;
}

/// Refuse tiled textures stock refuses: reserved resources need a stock TILED
/// format, the standard swizzle is single-sample, and reserved textures use
/// the undefined swizzle. Every mip owns whole tiles, so reserved arrays may
/// have mips; the runtime refuses them below tiled resources tier 4.
HRESULT validateTiledDesc(const D3D12DDIARG_CREATERESOURCE_0003 &Desc,
                          bool Reserved) {
  // Like stock, placed and committed 64KB layouts also hold 4:2:2 pixel
  // pairs, one 2x1 block per tile element; only reserved resources need the
  // runtime's TILED format bit.
  bool PairBlocks = !Reserved && warpTextureBlockWidth(Desc.Format) == 2 &&
                    warpTextureBlockExtent(Desc.Format) == 1;
  if (Desc.ResourceType == D3D12DDI_RT_TEXTURE1D ||
      (!warpTiledFormat(Desc.Format) && !PairBlocks) || Desc.pRowMajorLayout ||
      (Desc.Layout == D3D12DDI_TL_64KB_TILE_STANDARD_SWIZZLE &&
       Desc.SampleDesc.Count > 1))
    return E_INVALIDARG;
  if (Reserved && (Desc.Layout != D3D12DDI_TL_64KB_TILE_UNDEFINED_SWIZZLE ||
                   (Desc.SampleDesc.Count > 1 && Desc.SampleDesc.Count != 4)))
    return E_INVALIDARG;
  return S_OK;
}
#else
struct TiledState {};
#endif

// The castable formats of the 0109 creation in progress on this thread, which
// the legacy description the creation paths share does not carry.
thread_local const WarpCastableFormats *PendingCastable = nullptr;

struct PendingCastableScope {
  explicit PendingCastableScope(const WarpCastableFormats &Set) {
    PendingCastable = &Set;
  }
  ~PendingCastableScope() { PendingCastable = nullptr; }
  PendingCastableScope(const PendingCastableScope &) = delete;
  PendingCastableScope &operator=(const PendingCastableScope &) = delete;
};

WarpCastableFormats pendingCastable() {
  return PendingCastable ? *PendingCastable : WarpCastableFormats{};
}

// Whether a castable format views a block-compressed resource one block per
// texel, which lets the resource be written through that view.
bool castsToUncompressed(DXGI_FORMAT Format) {
  if (!PendingCastable || warpTextureBlockExtent(Format) == 1)
    return false;
  for (UINT Value = 1; Value < 256; ++Value) {
    auto Candidate = static_cast<DXGI_FORMAT>(Value);
    if (warpCastableTo(*PendingCastable, Candidate) &&
        warpTextureBlockExtent(Candidate) == 1 &&
        warpTextureBlockWidth(Candidate) == 1)
      return true;
  }
  return false;
}

struct ResourceState {
  WarpDeviceState *Owner;
  HeapState *Heap;
  D3D12DDIARG_CREATERESOURCE_0003 Desc;
  WarpMemoryReservation Charge{};
  ResourceGeometry Geometry;
  ResourceHistory History;
  ResourceState *Next = nullptr;
  UINT64 Offset = 0;
  bool PlacementBacking = false;
  bool HasSplitHistory = false;
  bool HasExecutionHistory = false;
  // The runtime creates acceleration structure buffers without their flag, so
  // the first acceleration structure use marks them.
  bool AccelerationStructure = false;
  WarpCastableFormats Castable{};
  SRWLOCK TransitionLock = SRWLOCK_INIT;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  // Tiled resources point Heap at Tiled->Shadow with a zero Offset.
  std::unique_ptr<TiledState> Tiled;
  // Counted in its storage's IndirectCount.
  bool Indirect = false;
#endif
};

// The heap that owns a resource's storage: null for reserved resources.
HeapState *ownerHeap(const ResourceState &Resource) {
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  if (Resource.Tiled)
    return Resource.Tiled->Backing;
#endif
  return Resource.Heap;
}

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
bool isTiledTexture(const D3D12DDIARG_CREATERESOURCE_0003 &Desc) {
  return Desc.ResourceType != D3D12DDI_RT_BUFFER && isTiledLayout(Desc.Layout);
}

/// The layout allocation info reports: stock names each 64KB undefined swizzle
/// by its element size, through the layout and swizzle caps.
D3D12DDI_TEXTURE_LAYOUT
reportedLayout(const D3D12DDIARG_CREATERESOURCE_0003 &Desc) {
  if (!isTiledTexture(Desc))
    return D3D12DDI_TL_ROW_MAJOR;
  if (Desc.Layout == D3D12DDI_TL_64KB_TILE_STANDARD_SWIZZLE)
    return D3D12DDI_TL_64KB_TILE_STANDARD_SWIZZLE;
  if (Desc.SampleDesc.Count > 1)
    return D3D12DDI_TL_UNDEFINED;
  return static_cast<D3D12DDI_TEXTURE_LAYOUT>(
      0x100 + log2Exact(warpTextureElementSize(Desc.Format)));
}

/// Stock stores a multisample texture by 2x2 pixel quads, each holding every
/// sample of its four pixels, in tightly packed rows; array slices start on
/// 16 bytes.
UINT64 multisampleQuadSlice(UINT64 Width, UINT Height, UINT Samples,
                            UINT Element) {
  return ((Width + 1) / 2 * ((Height + 1) / 2) * 4 * Samples * Element + 15) &
         ~UINT64(15);
}

UINT64 multisampleQuadBytes(const D3D12DDIARG_CREATERESOURCE_0003 &Desc) {
  return multisampleQuadSlice(Desc.Width, Desc.Height, Desc.SampleDesc.Count,
                              warpTextureElementSize(Desc.Format)) *
         Desc.DepthOrArraySize;
}
/// Allocate tiled storage: a zeroed shadow and snapshot in FeMe's usual
/// geometry and a tile table that maps consecutive tiles of Backing from Base,
/// or null tiles for reserved resources.
HRESULT makeTiledState(WarpDeviceState *Owner,
                       const D3D12DDIARG_CREATERESOURCE_0003 &Desc,
                       const ResourceGeometry &Geometry, bool Reserved,
                       HeapState *Backing, UINT64 Base,
                       std::unique_ptr<TiledState> &Out) {
  // Multisample textures without a 64KB layout keep only their quad storage,
  // addressed through 64KB tiles of the backing.
  const bool QuadsOnly =
      Desc.SampleDesc.Count > 1 && !isTiledLayout(Desc.Layout);
  TiledState Shape(nullptr);
  UINT64 Tiles = 0;
  UINT Subresources = 0;
  if (QuadsOnly) {
    Tiles = (multisampleQuadBytes(Desc) + TileBytes - 1) / TileBytes;
  } else {
    describeTileShape(Desc, Shape);
    Tiles = countTiles(Desc, Shape, nullptr);
    Subresources = Shape.Buffer ? 1
                                : (Shape.Is3D ? 1 : Desc.DepthOrArraySize) *
                                      Desc.MipLevels;
  }
  UINT64 ShadowBytes =
      (std::max<UINT64>(Geometry.ByteSize, 1) + 4095) & ~UINT64(4095);
  WarpMemoryReservation Charge;
  HRESULT Result = Charge.reserve(
      sizeof(TiledState) + 2 * ShadowBytes + Tiles * sizeof(TileRef) +
      UINT64(Subresources) * sizeof(TiledSubresource) +
      (ShadowBytes / 4096 + 63) / 64 * sizeof(UINT64));
  if (FAILED(Result))
    return Result;
  std::unique_ptr<TiledState> T(new (std::nothrow) TiledState(Owner));
  if (!T)
    return E_OUTOFMEMORY;
  if (QuadsOnly) {
    T->Element = warpTextureElementSize(Desc.Format);
    T->Samples = Desc.SampleDesc.Count;
  } else
    describeTileShape(Desc, *T);
  T->Tiles.reset(new (std::nothrow) TileRef[Tiles]);
  T->Subresources.reset(new (std::nothrow) TiledSubresource[Subresources]);
  T->Dirty.reset(new (std::nothrow) UINT64[(ShadowBytes / 4096 + 63) / 64]());
  T->Shadow.Memory =
      VirtualAlloc(nullptr, ShadowBytes,
                   MEM_COMMIT | MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE);
  T->Snapshot = static_cast<unsigned char *>(VirtualAlloc(
      nullptr, ShadowBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
  if (!T->Tiles || !T->Subresources || !T->Dirty || !T->Shadow.Memory ||
      !T->Snapshot)
    return E_OUTOFMEMORY;
  T->TileCount =
      QuadsOnly ? Tiles : countTiles(Desc, *T, T->Subresources.get());
  T->SubresourceCount = Subresources;
  T->Quads = !Reserved && Desc.SampleDesc.Count > 1;
  T->Width = static_cast<UINT>(Desc.Width);
  T->Height = Desc.Height;
  T->ShadowBytes = ShadowBytes;
  T->Shadow.ByteSize = static_cast<SIZE_T>(ShadowBytes);
  T->Shadow.Locked = true;
  T->Reserved = Reserved;
  T->Backing = Backing;
  if (!Reserved)
    for (UINT64 I = 0; I < Tiles; ++I)
      T->Tiles[I] = {Backing, Base + I * TileBytes};
  T->Charge.swap(Charge);
  Out = std::move(T);
  return S_OK;
}

/// Visit a tile region's tile indices in D3D order, or fail without visiting
/// when any tile lies outside the resource.
template <typename Fn>
HRESULT walkRegion(const TiledState &T,
                   const D3D12DDI_TILED_RESOURCE_COORDINATE &Start,
                   const D3D12DDI_TILE_REGION_SIZE *Size, Fn Visit) {
  if (Start.Subresource >= T.SubresourceCount)
    return E_INVALIDARG;
  const auto &S = T.Subresources[Start.Subresource];
  if (!Size || !Size->UseBox) {
    // Like stock WARP, a linear region starts at the coordinate's linear
    // tile index, whose components may exceed the subresource's tile grid.
    UINT64 Count = Size ? Size->NumTiles : 1;
    UINT64 Y = T.Buffer ? 0 : Start.Y, Z = T.Is3D ? Start.Z : 0;
    UINT64 First =
        S.FirstTile + Start.X + Y * S.TilesX + Z * S.TilesX * S.TilesY;
    if (First > T.TileCount || Count > T.TileCount - First)
      return E_INVALIDARG;
    for (UINT64 I = 0; I < Count; ++I)
      Visit(First + I);
    return S_OK;
  }
  if (Start.X >= S.TilesX || Start.Y >= S.TilesY || Start.Z >= S.TilesZ)
    return E_INVALIDARG;
  UINT Width = Size->Width, Height = Size->Height, Depth = Size->Depth;
  bool Slices = !T.Is3D && !T.Buffer;
  UINT Layers = T.SubresourceCount / T.MipLevels;
  if (UINT64(Width) * Height * Depth != Size->NumTiles ||
      Width > S.TilesX - Start.X || Height > S.TilesY - Start.Y ||
      (Slices ? Depth > Layers - Start.Subresource / T.MipLevels
              : Depth > S.TilesZ - Start.Z))
    return E_INVALIDARG;
  for (UINT Z = 0; Z < Depth; ++Z) {
    const auto &Sub =
        T.Subresources[Start.Subresource + (Slices ? Z * T.MipLevels : 0)];
    UINT TileZ = Slices ? Start.Z : Start.Z + Z;
    for (UINT Y = 0; Y < Height; ++Y)
      for (UINT X = 0; X < Width; ++X)
        Visit(Sub.FirstTile + (Start.X + X) + UINT64(Start.Y + Y) * Sub.TilesX +
              UINT64(TileZ) * Sub.TilesX * Sub.TilesY);
  }
  return S_OK;
}

unsigned char *tileMemory(const TileRef &Tile) {
  if (!Tile.Heap || !Tile.Heap->Locked || !Tile.Heap->Memory ||
      Tile.Offset + TileBytes > Tile.Heap->ByteSize)
    return nullptr;
  return static_cast<unsigned char *>(Tile.Heap->Memory) + Tile.Offset;
}

/// Visit a multisample texture's elements in stock's quad order: element
/// (x, y, layer, sample) is stored at layer * slice plus element
/// ((y / 2) * QW + x / 2) * 4S + 4s + 2(y & 1) + (x & 1).
template <typename Fn> void forEachQuadRun(const ResourceState &R, Fn Visit) {
  const TiledState &T = *R.Tiled;
  const UINT64 Element = T.Element, Samples = T.Samples;
  const UINT64 QuadWidth = (T.Width + 1) / 2;
  const UINT64 Slice =
      multisampleQuadSlice(T.Width, T.Height, T.Samples, T.Element);
  const auto &L = R.Geometry.Mips[0];
  auto Store = [&](UINT64 Offset, UINT64 ShadowOffset, UINT64 Bytes) {
    while (Bytes) {
      UINT64 Index = Offset / TileBytes, Inside = Offset % TileBytes;
      UINT64 Run = std::min(Bytes, TileBytes - Inside);
      Visit(Index < T.TileCount ? tileMemory(T.Tiles[Index]) : nullptr, Inside,
            ShadowOffset, Run);
      Offset += Run;
      ShadowOffset += Run;
      Bytes -= Run;
    }
  };
  for (UINT Layer = 0; Layer < R.Desc.DepthOrArraySize; ++Layer)
    for (UINT Y = 0; Y < T.Height; ++Y) {
      UINT64 Row = L.Offset + Layer * L.SlicePitch + UINT64(Y) * L.RowPitch;
      UINT64 Quads = UINT64(Y / 2) * QuadWidth;
      for (UINT X = 0; X < T.Width; ++X)
        for (UINT64 S = 0; S < Samples; ++S)
          Store(Layer * Slice + ((Quads + X / 2) * 4 * Samples + 4 * S +
                                 2 * (Y & 1) + (X & 1)) *
                                    Element,
                Row + (X * Samples + S) * Element, Element);
    }
}

/// Visit each contiguous run shared by a tile and the shadow as
/// (tile memory or null, byte offset in tile, byte offset in shadow, bytes).
template <typename Fn> void forEachTiledRun(const ResourceState &R, Fn Visit) {
  const TiledState &T = *R.Tiled;
  if (T.Quads) {
    forEachQuadRun(R, Visit);
    return;
  }
  if (T.Buffer) {
    for (UINT64 I = 0; I < T.TileCount; ++I) {
      UINT64 Start = I * TileBytes;
      Visit(tileMemory(T.Tiles[I]), UINT64(0), Start,
            std::min(TileBytes, R.Geometry.ByteSize - Start));
    }
    return;
  }
  const UINT Element = T.Element;
  for (UINT Index = 0; Index < T.SubresourceCount; ++Index) {
    UINT Mip = Index % T.MipLevels, Layer = Index / T.MipLevels;
    const auto &L = R.Geometry.Mips[Mip];
    const auto &S = T.Subresources[Index];
    UINT64 Base = L.Offset + (T.Is3D ? 0 : UINT64(Layer) * L.SlicePitch);
    for (UINT TZ = 0; TZ < S.TilesZ; ++TZ)
      for (UINT TY = 0; TY < S.TilesY; ++TY)
        for (UINT TX = 0; TX < S.TilesX; ++TX) {
          unsigned char *Tile =
              tileMemory(T.Tiles[S.FirstTile + TX + UINT64(TY) * S.TilesX +
                                 UINT64(TZ) * S.TilesX * S.TilesY]);
          UINT X0 = TX * T.TileWidth, Y0 = TY * T.TileHeight,
               Z0 = TZ * T.TileDepth;
          UINT Wide = std::min(T.TileWidth, S.BlocksX - X0);
          UINT High = std::min(T.TileHeight, S.BlocksY - Y0);
          UINT Deep = std::min(T.TileDepth, S.BlocksZ - Z0);
          for (UINT Z = 0; Z < Deep; ++Z)
            for (UINT Y = 0; Y < High; ++Y) {
              UINT64 Row = Base + UINT64(Z0 + Z) * L.SlicePitch +
                           UINT64(Y0 + Y) * L.RowPitch;
              UINT Inner = T.ZOffsets[Z] | T.YOffsets[Y];
              if (T.RowRuns) {
                Visit(Tile, UINT64(Inner) * Element, Row + UINT64(X0) * Element,
                      UINT64(Wide) * Element);
                continue;
              }
              for (UINT X = 0; X < Wide; ++X)
                for (UINT Sample = 0; Sample < T.Samples; ++Sample)
                  Visit(
                      Tile,
                      UINT64(Inner | T.XOffsets[X] | T.SampleOffsets[Sample]) *
                          Element,
                      Row + (UINT64(X0 + X) * T.Samples + Sample) * Element,
                      UINT64(Element));
            }
        }
  }
}

constexpr UINT64 WatchPage = 4096;

void markAllDirty(TiledState &T) {
  std::fill_n(T.Dirty.get(), (T.ShadowBytes / WatchPage + 63) / 64, ~UINT64(0));
}

/// Add the shadow pages written since the last reset to Dirty, resetting the
/// watch when \p Reset; returns whether any page was written.
bool collectDirty(TiledState &T, bool Reset) {
  auto *Base = static_cast<unsigned char *>(T.Shadow.Memory);
  const UINT64 Pages = T.ShadowBytes / WatchPage;
  constexpr UINT64 Chunk = 512;
  PVOID Addresses[Chunk];
  bool Any = false;
  for (UINT64 First = 0; First < Pages; First += Chunk) {
    ULONG_PTR Count = Chunk;
    ULONG Granularity = 0;
    if (GetWriteWatch(Reset ? WRITE_WATCH_FLAG_RESET : 0,
                      Base + First * WatchPage,
                      std::min(Chunk, Pages - First) * WatchPage, Addresses,
                      &Count, &Granularity) ||
        Granularity != WatchPage) {
      // Without a watch every page may have been written.
      markAllDirty(T);
      if (Reset)
        ResetWriteWatch(Base, T.ShadowBytes);
      return true;
    }
    for (ULONG_PTR I = 0; I < Count; ++I) {
      UINT64 Page =
          (static_cast<unsigned char *>(Addresses[I]) - Base) / WatchPage;
      T.Dirty[Page / 64] |= UINT64(1) << (Page % 64);
      Any = true;
    }
  }
  return Any;
}

bool dirtyRun(const TiledState &T, UINT64 Offset, UINT64 Bytes) {
  for (UINT64 Page = Offset / WatchPage,
              Last = (Offset + Bytes - 1) / WatchPage;
       Page <= Last; ++Page)
    if (T.Dirty[Page / 64] & (UINT64(1) << (Page % 64)))
      return true;
  return false;
}

/// Load a tiled shadow and its snapshot from the mapped tiles. Outside the
/// pages written since the last reset the shadow equals the snapshot, so only
/// runs whose tiles changed or whose shadow pages were written are copied.
void refreshTiled(const ResourceState &R) {
  TiledState &T = *R.Tiled;
  collectDirty(T, true);
  auto *Shadow = static_cast<unsigned char *>(T.Shadow.Memory);
  auto *Snapshot = T.Snapshot;
  bool Wrote = false;
  forEachTiledRun(R, [&](unsigned char *Tile, UINT64 TileOffset,
                         UINT64 ShadowOffset, UINT64 Bytes) {
    unsigned char *Snap = Snapshot + ShadowOffset;
    bool Changed;
    if (Tile) {
      Changed = std::memcmp(Snap, Tile + TileOffset, Bytes) != 0;
      if (Changed)
        std::memcpy(Snap, Tile + TileOffset, Bytes);
    } else {
      Changed = Bytes && (Snap[0] || std::memcmp(Snap, Snap + 1, Bytes - 1));
      if (Changed)
        std::memset(Snap, 0, Bytes);
    }
    if (Changed || dirtyRun(T, ShadowOffset, Bytes)) {
      std::memcpy(Shadow + ShadowOffset, Snap, Bytes);
      Wrote = true;
    }
  });
  if (Wrote)
    ResetWriteWatch(Shadow, T.ShadowBytes);
  std::fill_n(T.Dirty.get(), (T.ShadowBytes / WatchPage + 63) / 64, UINT64(0));
  T.Stale = false;
}

/// Write the runs a shadow changed since its snapshot to the mapped tiles;
/// writes to null tiles are discarded. Whole runs are written so a changed
/// alias replaces the tile contents rather than merging bytes with another.
/// Only runs on written pages can differ. Returns whether any tile changed.
bool flushTiled(const ResourceState &R) {
  TiledState &T = *R.Tiled;
  if (!collectDirty(T, true))
    return false;
  auto *Shadow = static_cast<unsigned char *>(T.Shadow.Memory);
  auto *Snapshot = T.Snapshot;
  bool Wrote = false;
  forEachTiledRun(R, [&](unsigned char *Tile, UINT64 TileOffset,
                         UINT64 ShadowOffset, UINT64 Bytes) {
    if (!dirtyRun(T, ShadowOffset, Bytes) ||
        !std::memcmp(Shadow + ShadowOffset, Snapshot + ShadowOffset, Bytes))
      return;
    if (!Tile) {
      // The discarded write must read back as zero after synchronization.
      std::memset(Shadow + ShadowOffset, 0, Bytes);
      std::memset(Snapshot + ShadowOffset, 0, Bytes);
      return;
    }
    std::memcpy(Tile + TileOffset, Shadow + ShadowOffset, Bytes);
    std::memcpy(Snapshot + ShadowOffset, Shadow + ShadowOffset, Bytes);
    Wrote = true;
  });
  std::fill_n(T.Dirty.get(), (T.ShadowBytes / WatchPage + 63) / 64, UINT64(0));
  return Wrote;
}

/// Tiles in heaps that other writers can change hold contents no flush
/// produced, so their shadows reload. Within a batch only resources the
/// executor writes directly qualify; between batches the CPU and other
/// devices sharing the allocation may also have written it.
bool volatileTiles(const TiledState &T, bool External) {
  for (UINT64 I = 0; I < T.TileCount; ++I)
    if (const HeapState *Heap = T.Tiles[I].Heap) {
      if (Heap->ResourceCount > Heap->IndirectCount)
        return true;
      if (External &&
          (Heap->ResourceCount || Heap->MapCount ||
           Heap->CPUPageProperty != D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE))
        return true;
    }
  return false;
}

/// Callers hold the tiled lock and the resource lock.
void synchronizeAllTiled(WarpDeviceState &Owner, bool Flush, bool Refresh) {
  auto ForEach = [&](auto Visit) {
    for (auto *R = static_cast<ResourceState *>(Owner.ResourceList); R;
         R = R->Next)
      if (R->Tiled)
        Visit(*R);
  };
  if (Flush) {
    // Shadows sharing a heap with another resource's flushed write reload;
    // heaps stand in for the tiles written. Only reserved resources can map
    // one tile twice, so only they reload after their own writes.
    constexpr size_t MaxWritten = 16;
    struct WrittenHeap {
      const HeapState *Heap;
      const TiledState *Writer;
    } Written[MaxWritten];
    size_t WrittenCount = 0;
    bool AllStale = false;
    ForEach([&](ResourceState &R) {
      if (!flushTiled(R))
        return;
      const TiledState &T = *R.Tiled;
      for (UINT64 I = 0; I < T.TileCount && !AllStale; ++I) {
        const HeapState *Heap = T.Tiles[I].Heap;
        if (!Heap || std::any_of(Written, Written + WrittenCount,
                                 [&](const WrittenHeap &W) {
                                   return W.Heap == Heap && W.Writer == &T;
                                 }))
          continue;
        if (WrittenCount == MaxWritten)
          AllStale = true;
        else
          Written[WrittenCount++] = {Heap, &T};
      }
    });
    if (WrittenCount || AllStale)
      ForEach([&](ResourceState &R) {
        TiledState &T = *R.Tiled;
        for (UINT64 I = 0; I < T.TileCount && !T.Stale; ++I)
          if (AllStale || (T.Tiles[I].Heap &&
                           std::any_of(Written, Written + WrittenCount,
                                       [&](const WrittenHeap &W) {
                                         return W.Heap == T.Tiles[I].Heap &&
                                                (W.Writer != &T || T.Reserved);
                                       })))
            T.Stale = true;
      });
  }
  if (Refresh) {
    const UINT64 Epoch = Owner.TiledEpoch.load();
    ForEach([&](ResourceState &R) {
      TiledState &T = *R.Tiled;
      if (T.Stale || T.Epoch != Epoch || volatileTiles(T, !Flush) ||
          collectDirty(T, false)) {
        refreshTiled(R);
        T.Epoch = Epoch;
      }
    });
  }
}
#endif

UINT layerCount(const D3D12DDIARG_CREATERESOURCE_0003 &Desc) {
  return Desc.ResourceType == D3D12DDI_RT_TEXTURE3D ? 1 : Desc.DepthOrArraySize;
}

DXGI_FORMAT planeStorageFormat(DXGI_FORMAT Format, UINT Plane) {
  switch (Format) {
  case DXGI_FORMAT_NV12:
    return Plane ? DXGI_FORMAT_R8G8_TYPELESS : DXGI_FORMAT_R8_TYPELESS;
  case DXGI_FORMAT_P010:
  case DXGI_FORMAT_P016:
    return Plane ? DXGI_FORMAT_R16G16_TYPELESS : DXGI_FORMAT_R16_TYPELESS;
  default:
    return DXGI_FORMAT_UNKNOWN;
  }
}

// Stock WARP interleaves depth and stencil within each texel, so both D3D12
// planes share one mip geometry: depth at byte 0 (three bytes for D24, four
// for D32) and stencil at byte 3 (D24S8) or byte 4 (D32S8X24).
bool isInterleavedDepthStencil(DXGI_FORMAT Format) {
  auto Family = warpTextureFormatFamily(Format);
  return Family == DXGI_FORMAT_R24G8_TYPELESS ||
         Family == DXGI_FORMAT_R32G8X24_TYPELESS;
}

WarpTexelAccess depthStencilPlaneAccess(DXGI_FORMAT Format, UINT Plane) {
  bool D24 = warpTextureFormatFamily(Format) == DXGI_FORMAT_R24G8_TYPELESS;
  UINT Stride = D24 ? 4 : 8;
  return Plane ? WarpTexelAccess{Stride, D24 ? 3u : 4u, 1}
               : WarpTexelAccess{Stride, 0, D24 ? 3u : 4u};
}

UINT planeCount(DXGI_FORMAT Format) {
  return planeStorageFormat(Format, 0) != DXGI_FORMAT_UNKNOWN ||
                 isInterleavedDepthStencil(Format)
             ? 2
             : 1;
}

// Index of the stored mip geometry for one D3D12 plane.
UINT geometryPlane(DXGI_FORMAT Format, UINT Plane) {
  return planeStorageFormat(Format, 0) != DXGI_FORMAT_UNKNOWN ? Plane : 0;
}

UINT subresourceCount(const D3D12DDIARG_CREATERESOURCE_0003 &Desc) {
  return Desc.MipLevels * layerCount(Desc) * planeCount(Desc.Format);
}

UINT64 resourceMetadataBytes(const D3D12DDIARG_CREATERESOURCE_0003 &Desc) {
  UINT64 Count = subresourceCount(Desc);
  return sizeof(ResourceState) +
         Count * (sizeof(PendingTransition) + sizeof(ExecutionState));
}

WarpDeviceState *deviceState(D3D12DDI_HDEVICE Device) {
  return static_cast<WarpDeviceState *>(Device.pDrvPrivate);
}

void reportError(WarpDeviceState *State, HRESULT Result) {
  HRESULT Wake = retainWarpDeviceRemoval(State, Result);
  if (FAILED(Wake))
    reportError(State, Wake);
  std::fprintf(stderr, "FeMe WARP heap DDI error: 0x%08lx\n",
               static_cast<unsigned long>(Result));
  if (State && State->RTDevice && State->UMCallbacks &&
      State->UMCallbacks->pfnSetErrorCb) {
    D3D12DDI_HRTDEVICE RTDevice{};
    RTDevice.handle = State->RTDevice;
    State->UMCallbacks->pfnSetErrorCb(RTDevice, Result);
    return;
  }
  OutputDebugStringA(
      "FeMe WARP heap DDI failed without a runtime error callback.\n");
}

HRESULT retainCallbackResult(WarpDeviceState *State, HRESULT Result) {
  HRESULT Wake = retainWarpDeviceRemoval(State, Result);
  if (FAILED(Wake))
    reportError(State, Wake);
  return Result;
}

// The 0109 DDI passes an initial barrier layout. Layouts that name no single
// legacy state (buffers' undefined layout, the read layouts) start resources
// in this state, which accepts any use and any first barrier. The value is a
// bit no DDI resource state uses, inside the enumeration's range.
constexpr auto UnknownResourceState =
    static_cast<D3D12DDI_RESOURCE_STATES>(0x00008000u);

// The legacy state an enhanced-barrier layout stands for. Read layouts name
// any combination of legacy read states, so they and UNDEFINED leave State
// as UnknownResourceState. So do the common layouts: they allow copies and
// reads (and, queue-specifically, UAV writes) in any order across lists, which
// the sticky legacy COMMON promotion of textures would refuse.
HRESULT layoutState(D3D12DDI_BARRIER_LAYOUT Layout,
                    D3D12DDI_RESOURCE_STATES &State) {
  State = UnknownResourceState;
  switch (Layout) {
  case D3D12DDI_BARRIER_LAYOUT_RENDER_TARGET:
    State = D3D12DDI_RESOURCE_STATE_RENDER_TARGET;
    return S_OK;
  case D3D12DDI_BARRIER_LAYOUT_UNORDERED_ACCESS:
  case D3D12DDI_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS:
  case D3D12DDI_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS:
    State = D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS;
    return S_OK;
  case D3D12DDI_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE:
    State = D3D12DDI_RESOURCE_STATE_DEPTH_WRITE;
    return S_OK;
  case D3D12DDI_BARRIER_LAYOUT_COPY_DEST:
  case D3D12DDI_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_DEST:
  case D3D12DDI_BARRIER_LAYOUT_COMPUTE_QUEUE_COPY_DEST:
  case D3D12DDI_BARRIER_LAYOUT_LEGACY_COPY_DEST:
    State = D3D12DDI_RESOURCE_STATE_COPY_DEST;
    return S_OK;
  case D3D12DDI_BARRIER_LAYOUT_RESOLVE_DEST:
    State = D3D12DDI_RESOURCE_STATE_RESOLVE_DEST;
    return S_OK;
  case D3D12DDI_BARRIER_LAYOUT_UNDEFINED:
  case D3D12DDI_BARRIER_LAYOUT_COMMON:
  case D3D12DDI_BARRIER_LAYOUT_DIRECT_QUEUE_COMMON:
  case D3D12DDI_BARRIER_LAYOUT_COMPUTE_QUEUE_COMMON:
  case D3D12DDI_BARRIER_LAYOUT_GENERIC_READ:
  case D3D12DDI_BARRIER_LAYOUT_DEPTH_STENCIL_READ:
  case D3D12DDI_BARRIER_LAYOUT_SHADER_RESOURCE:
  case D3D12DDI_BARRIER_LAYOUT_COPY_SOURCE:
  case D3D12DDI_BARRIER_LAYOUT_RESOLVE_SOURCE:
  case D3D12DDI_BARRIER_LAYOUT_DIRECT_QUEUE_GENERIC_READ:
  case D3D12DDI_BARRIER_LAYOUT_DIRECT_QUEUE_SHADER_RESOURCE:
  case D3D12DDI_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_SOURCE:
  case D3D12DDI_BARRIER_LAYOUT_COMPUTE_QUEUE_GENERIC_READ:
  case D3D12DDI_BARRIER_LAYOUT_COMPUTE_QUEUE_SHADER_RESOURCE:
  case D3D12DDI_BARRIER_LAYOUT_COMPUTE_QUEUE_COPY_SOURCE:
  case D3D12DDI_BARRIER_LAYOUT_DIRECT_QUEUE_GENERIC_READ_COMPUTE_QUEUE_ACCESSIBLE:
  case D3D12DDI_BARRIER_LAYOUT_LEGACY_COPY_SOURCE:
  case D3D12DDI_BARRIER_LAYOUT_LEGACY_SHADER_RESOURCE:
  case D3D12DDI_BARRIER_LAYOUT_LEGACY_PIXEL_SHADER_RESOURCE:
    return S_OK;
  case D3D12DDI_BARRIER_LAYOUT_SHADING_RATE_SOURCE:
  case D3D12DDI_BARRIER_LAYOUT_VIDEO_DECODE_READ:
  case D3D12DDI_BARRIER_LAYOUT_VIDEO_DECODE_WRITE:
  case D3D12DDI_BARRIER_LAYOUT_VIDEO_PROCESS_READ:
  case D3D12DDI_BARRIER_LAYOUT_VIDEO_PROCESS_WRITE:
  case D3D12DDI_BARRIER_LAYOUT_VIDEO_ENCODE_READ:
  case D3D12DDI_BARRIER_LAYOUT_VIDEO_ENCODE_WRITE:
  case D3D12DDI_BARRIER_LAYOUT_VIDEO_QUEUE_COMMON:
    return E_NOTIMPL;
  default:
    return E_INVALIDARG;
  }
}

HRESULT validateResourceState(const D3D12DDIARG_CREATERESOURCE_0003 &Desc,
                              D3D12DDI_RESOURCE_STATES State) {
  constexpr UINT Supported =
      D3D12DDI_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER |
      D3D12DDI_RESOURCE_STATE_INDEX_BUFFER |
      D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS |
      D3D12DDI_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
      D3D12DDI_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
      D3D12DDI_RESOURCE_STATE_INDIRECT_ARGUMENT |
      D3D12DDI_RESOURCE_STATE_COPY_DEST | D3D12DDI_RESOURCE_STATE_COPY_SOURCE |
      D3D12DDI_RESOURCE_STATE_RENDER_TARGET |
      D3D12DDI_RESOURCE_STATE_DEPTH_WRITE | D3D12DDI_RESOURCE_STATE_DEPTH_READ |
      D3D12DDI_RESOURCE_STATE_RESOLVE_DEST |
      D3D12DDI_RESOURCE_STATE_RESOLVE_SOURCE |
      D3D12DDI_RESOURCE_STATE_STREAM_OUT
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
      | D3D12DDI_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE
#endif
      ;
  constexpr UINT Unsupported =
      D3D12DDI_RESOURCE_STATE_0020_VIDEO_DECODE_READ |
      D3D12DDI_RESOURCE_STATE_0020_VIDEO_DECODE_WRITE |
      D3D12DDI_RESOURCE_STATE_0020_VIDEO_PROCESS_READ |
      D3D12DDI_RESOURCE_STATE_0020_VIDEO_PROCESS_WRITE |
      D3D12DDI_RESOURCE_STATE_0060_VIDEO_ENCODE_READ |
      D3D12DDI_RESOURCE_STATE_0060_VIDEO_ENCODE_WRITE |
      D3D12DDI_RESOURCE_STATE_0062_SHADING_RATE_SOURCE
#ifndef FEME_BOOTSTRAP_WARP_COMPILER
      | D3D12DDI_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE
#endif
      ;
  UINT Bits = static_cast<UINT>(State);
  if (Bits & ~(Supported | Unsupported))
    return E_INVALIDARG;
  // An acceleration structure buffer is read and written only by
  // acceleration-structure work, so its state combines with nothing.
  constexpr UINT Writes =
      D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS |
      D3D12DDI_RESOURCE_STATE_COPY_DEST |
      D3D12DDI_RESOURCE_STATE_RENDER_TARGET |
      D3D12DDI_RESOURCE_STATE_DEPTH_WRITE | D3D12DDI_RESOURCE_STATE_STREAM_OUT |
      D3D12DDI_RESOURCE_STATE_RESOLVE_DEST |
      D3D12DDI_RESOURCE_STATE_0020_VIDEO_DECODE_WRITE |
      D3D12DDI_RESOURCE_STATE_0020_VIDEO_PROCESS_WRITE |
      D3D12DDI_RESOURCE_STATE_0060_VIDEO_ENCODE_WRITE |
      D3D12DDI_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
  if ((Bits & Writes) && (Bits & (Bits - 1)))
    return E_INVALIDARG;
  if (Bits & Unsupported)
    return E_NOTIMPL;
  if ((Bits & D3D12DDI_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE) &&
      Desc.ResourceType != D3D12DDI_RT_BUFFER)
    return E_INVALIDARG;
  if ((Bits & D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS) &&
      !(Desc.Flags & D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS))
    return E_INVALIDARG;
  if ((Bits & D3D12DDI_RESOURCE_STATE_RENDER_TARGET) &&
      !(Desc.Flags & D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET))
    return E_INVALIDARG;
  if ((Bits & (D3D12DDI_RESOURCE_STATE_DEPTH_WRITE |
               D3D12DDI_RESOURCE_STATE_DEPTH_READ)) &&
      !(Desc.Flags & D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL))
    return E_INVALIDARG;
  return S_OK;
}

// Stock WARP does not validate legacy resource states: the debug layer
// reports misuse and execution proceeds. FEME_WARP_VALIDATE_RESOURCE_STATES=1
// (or the test hook) instead fails executions that disagree with the
// tracked history.
std::atomic<int> StrictResourceStates{-1};

bool strictResourceStates() {
  int Strict = StrictResourceStates.load(std::memory_order_relaxed);
  if (Strict < 0) {
    wchar_t Value[4]{};
    DWORD Length = GetEnvironmentVariableW(
        L"FEME_WARP_VALIDATE_RESOURCE_STATES", Value, ARRAYSIZE(Value));
    Strict = Length == 1 && Value[0] == L'1';
    int Unset = -1;
    StrictResourceStates.compare_exchange_strong(Unset, Strict);
    Strict = StrictResourceStates.load(std::memory_order_relaxed);
  }
  return Strict;
}

bool readOnlyState(D3D12DDI_RESOURCE_STATES State) {
  constexpr UINT Reads = D3D12DDI_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER |
                         D3D12DDI_RESOURCE_STATE_INDEX_BUFFER |
                         D3D12DDI_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                         D3D12DDI_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                         D3D12DDI_RESOURCE_STATE_INDIRECT_ARGUMENT |
                         D3D12DDI_RESOURCE_STATE_COPY_SOURCE |
                         D3D12DDI_RESOURCE_STATE_RESOLVE_SOURCE |
                         D3D12DDI_RESOURCE_STATE_DEPTH_READ;
  return State && !(static_cast<UINT>(State) & ~Reads);
}

bool promotableState(const ResourceState &Resource,
                     D3D12DDI_RESOURCE_STATES State) {
  if (FAILED(validateResourceState(Resource.Desc, State)) ||
      (State & D3D12DDI_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE))
    return false;
  if (Resource.Desc.ResourceType == D3D12DDI_RT_BUFFER ||
      (Resource.Desc.Flags & D3D12DDI_RESOURCE_FLAG_0003_SIMULTANEOUS_ACCESS))
    return true;
  constexpr UINT TextureStates =
      D3D12DDI_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
      D3D12DDI_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
      D3D12DDI_RESOURCE_STATE_COPY_SOURCE | D3D12DDI_RESOURCE_STATE_COPY_DEST;
  return !(static_cast<UINT>(State) & ~TextureStates);
}

#ifdef FEME_WARP_HEAP_TEST_LIBRARY
thread_local bool FailHistoryAllocation = false;
#endif

template <typename T> T *allocateHistory(UINT Count) {
#ifdef FEME_WARP_HEAP_TEST_LIBRARY
  if (FailHistoryAllocation)
    return nullptr;
#endif
  return new (std::nothrow) T[Count];
}

HRESULT ResourceHistory::allocate(const D3D12DDIARG_CREATERESOURCE_0003 &Desc) {
  UINT Count = subresourceCount(Desc);
  ResourceHistory History;
  History.Pending.reset(allocateHistory<PendingTransition>(Count));
  if (!History.Pending)
    return E_OUTOFMEMORY;
  History.Execution.reset(allocateHistory<ExecutionState>(Count));
  if (!History.Execution)
    return E_OUTOFMEMORY;
  for (UINT I = 0; I < Count; ++I)
    History.Execution[I].State = Desc.InitialResourceState;
  *this = std::move(History);
  return S_OK;
}

// The caller holds the registry and per-resource transition locks.
HRESULT
applyTransition(ResourceState &Resource,
                const D3D12DDI_RESOURCE_TRANSITION_BARRIER_0003 &Transition,
                UINT Flags, UINT64 Batch) {
  if (Flags != D3D12DDI_RESOURCE_BARRIER_FLAG_NONE &&
      Flags != D3D12DDI_RESOURCE_BARRIER_FLAG_BEGIN_ONLY &&
      Flags != D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY)
    return E_INVALIDARG;
  UINT Count = subresourceCount(Resource.Desc);
  bool All = Transition.Subresource == std::numeric_limits<UINT>::max();
  UINT First = All ? 0 : Transition.Subresource;
  UINT End = All ? Count : First + 1;
  // Unless strict, a before-state or split pairing that disagrees with the
  // history is not an execution error; the barrier publishes its after-state.
  for (UINT I = First; I < End && strictResourceStates(); ++I) {
    const auto &Pending = Resource.History.Pending[I];
    if (Flags == D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY) {
      if (!Pending.Active || Pending.Before != Transition.StateBefore ||
          Pending.After != Transition.StateAfter)
        return E_INVALIDARG;
    } else if (Pending.Active)
      return E_INVALIDARG;
    if (Batch && Flags != D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY) {
      auto State = Resource.History.Execution[I].State;
      if (State != Transition.StateBefore && State != UnknownResourceState &&
          !(State == D3D12DDI_RESOURCE_STATE_COMMON &&
            promotableState(Resource, Transition.StateBefore)))
        return E_INVALIDARG;
    }
  }
  Resource.HasSplitHistory |=
      Flags == D3D12DDI_RESOURCE_BARRIER_FLAG_BEGIN_ONLY;
  Resource.HasExecutionHistory |= Batch != 0;
  for (UINT I = First; I < End; ++I) {
    if (Flags != D3D12DDI_RESOURCE_BARRIER_FLAG_NONE)
      Resource.History.Pending[I] = {
          Flags == D3D12DDI_RESOURCE_BARRIER_FLAG_BEGIN_ONLY,
          Transition.StateBefore, Transition.StateAfter};
    if (Batch) {
      auto &State = Resource.History.Execution[I];
      State.LastBatch = Batch;
      if (Flags != D3D12DDI_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) {
        State.State = Transition.StateAfter;
        State.PromotedRead = false;
      }
    }
  }
  return S_OK;
}

bool overlapsSubresource(const ResourceState &Resource, UINT I, UINT64 Offset,
                         UINT64 Size) {
  if (Resource.Desc.ResourceType == D3D12DDI_RT_BUFFER)
    return true;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  bool Is3D = Resource.Desc.ResourceType == D3D12DDI_RT_TEXTURE3D;
  UINT Mip = I % Resource.Desc.MipLevels;
  UINT Layers = layerCount(Resource.Desc);
  UINT Layer = (I / Resource.Desc.MipLevels) % Layers;
  UINT Plane = I / (Layers * Resource.Desc.MipLevels);
  const auto &MipLayout =
      Resource.Geometry.Mips[geometryPlane(Resource.Desc.Format, Plane) *
                                 Resource.Desc.MipLevels +
                             Mip];
  auto Layout = feme::image::computeSubresourceLayout(
      Is3D, Is3D ? Resource.Desc.DepthOrArraySize : 1, MipLayout, Mip, Layer);
  UINT Depth =
      Is3D ? std::max(1u, UINT(Resource.Desc.DepthOrArraySize) >> Mip) : 1;
  // Adjacent planes share an array stride, not their payload.
  UINT64 Extent =
      planeStorageFormat(Resource.Desc.Format, Plane) != DXGI_FORMAT_UNKNOWN
          ? MipLayout.RowPitch * (Resource.Desc.Height >> Plane)
          : MipLayout.SlicePitch * Depth;
  return Offset < Layout.Offset + Extent && Layout.Offset < Offset + Size;
#else
  (void)I;
  (void)Offset;
  (void)Size;
  return true;
#endif
}

// Interleaved depth-stencil formats keep every plane in the same texels, so
// a byte range overlaps each plane of a mip and layer; an access to one plane
// needs only that plane in the right state (the other stays as it was).
bool interleavedPlanes(const ResourceState &Resource) {
  return Resource.Desc.ResourceType != D3D12DDI_RT_BUFFER &&
         planeCount(Resource.Desc.Format) > 1 &&
         planeStorageFormat(Resource.Desc.Format, 0) == DXGI_FORMAT_UNKNOWN;
}

// Whether a sibling plane of subresource \p I (sharing its bytes) satisfies
// \p Accepts.
template <typename Predicate>
bool siblingPlaneAccepts(const ResourceState &Resource, UINT I,
                         Predicate Accepts) {
  if (!interleavedPlanes(Resource))
    return false;
  UINT PlaneStride = Resource.Desc.MipLevels * layerCount(Resource.Desc);
  UINT Base = I % PlaneStride;
  for (UINT Plane = 0, Planes = planeCount(Resource.Desc.Format);
       Plane < Planes; ++Plane)
    if (UINT Sibling = Base + Plane * PlaneStride;
        Sibling != I && Accepts(Sibling))
      return true;
  return false;
}

// Whether a validateDataAccess call would succeed without changing the
// resource's state, i.e. a repeat access in the same batch. Called with
// TransitionLock held shared.
bool dataAccessUnchanged(const ResourceState &Resource, UINT64 Offset,
                         UINT64 Size, UINT64 Batch,
                         D3D12DDI_RESOURCE_STATES Usage) {
  constexpr auto AccelerationStructureState =
      D3D12DDI_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
  UINT Count = subresourceCount(Resource.Desc);
  if (Resource.HasSplitHistory)
    for (UINT I = 0; I < Count; ++I)
      if (Resource.History.Pending[I].Active &&
          overlapsSubresource(Resource, I, Offset, Size))
        return false;
  if (!Batch)
    return true;
  if (!Usage || !Resource.HasExecutionHistory ||
      (Usage == AccelerationStructureState &&
       !Resource.AccelerationStructure) ||
      FAILED(validateResourceState(Resource.Desc, Usage)))
    return false;
  auto Unchanged = [&](UINT I) {
    const auto &State = Resource.History.Execution[I];
    if (State.LastBatch != Batch)
      return false;
    if (Usage == AccelerationStructureState)
      return State.State == Usage && !State.PromotedRead;
    return State.State == UnknownResourceState ||
           (State.State & Usage) == Usage;
  };
  for (UINT I = 0; I < Count; ++I) {
    if (!overlapsSubresource(Resource, I, Offset, Size))
      continue;
    if (!Unchanged(I) && !siblingPlaneAccepts(Resource, I, Unchanged))
      return false;
  }
  return true;
}

HRESULT validateDataAccess(
    ResourceState &Resource, UINT64 Offset, UINT64 Size, UINT64 Batch = 0,
    D3D12DDI_RESOURCE_STATES Usage = D3D12DDI_RESOURCE_STATE_COMMON) {
  if (!Size)
    return S_OK;
  // Shader accesses repeat per lane; let concurrent workers share the lock
  // when the access was already recorded.
  AcquireSRWLockShared(&Resource.TransitionLock);
  bool Unchanged = dataAccessUnchanged(Resource, Offset, Size, Batch, Usage);
  ReleaseSRWLockShared(&Resource.TransitionLock);
  if (Unchanged)
    return S_OK;
  HRESULT Result = S_OK;
  AcquireSRWLockExclusive(&Resource.TransitionLock);
  UINT Count = subresourceCount(Resource.Desc);
  // Unless strict, an access during a pending split or in a state the
  // history does not accept is not an execution error: it proceeds without
  // changing that subresource's history.
  const bool Strict = strictResourceStates();
  if (Strict && Resource.HasSplitHistory)
    for (UINT I = 0; I < Count; ++I) {
      if (Resource.History.Pending[I].Active &&
          overlapsSubresource(Resource, I, Offset, Size)) {
        Result = E_INVALIDARG;
        break;
      }
    }
  if (SUCCEEDED(Result) && Batch) {
    Result = Usage ? validateResourceState(Resource.Desc, Usage) : E_INVALIDARG;
    auto Accepts = [&](UINT I) {
      const auto &State = Resource.History.Execution[I];
      return State.State == UnknownResourceState ||
             (State.State & Usage) == Usage ||
             (State.State == D3D12DDI_RESOURCE_STATE_COMMON &&
              promotableState(Resource, Usage)) ||
             (State.PromotedRead && readOnlyState(Usage) &&
              promotableState(Resource, Usage));
    };
    for (UINT I = 0; I < Count && Strict && SUCCEEDED(Result); ++I) {
      if (!overlapsSubresource(Resource, I, Offset, Size) || Accepts(I) ||
          siblingPlaneAccepts(Resource, I, Accepts))
        continue;
      Result = E_INVALIDARG;
    }
    if (SUCCEEDED(Result)) {
      Resource.HasExecutionHistory = true;
      if (Usage == D3D12DDI_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE)
        Resource.AccelerationStructure = true;
      for (UINT I = 0; I < Count; ++I) {
        if (!overlapsSubresource(Resource, I, Offset, Size) ||
            Resource.History.Pending[I].Active || !Accepts(I))
          continue;
        auto &State = Resource.History.Execution[I];
        // A buffer used as an acceleration structure is in that state for
        // its whole life (it never transitions, promotes or decays).
        if (Usage ==
            D3D12DDI_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE) {
          State.State = Usage;
          State.PromotedRead = false;
        } else if (State.State == D3D12DDI_RESOURCE_STATE_COMMON) {
          State.State = Usage;
          State.PromotedRead = readOnlyState(Usage);
        } else if (State.PromotedRead && readOnlyState(Usage))
          State.State =
              static_cast<D3D12DDI_RESOURCE_STATES>(State.State | Usage);
        State.LastBatch = Batch;
      }
    }
  }
  ReleaseSRWLockExclusive(&Resource.TransitionLock);
  return Result;
}

HRESULT validateResource(const D3D12DDIARG_CREATERESOURCE_0003 *Args,
                         UINT64 &Size, ResourceGeometry *Geometry = nullptr,
                         [[maybe_unused]] bool Reserved = false) {
  if (!Args)
    return E_INVALIDARG;
  if (!Args->ReuseBufferGPUVA.BaseAddress.UMD.hResource.pDrvPrivate &&
      Args->ReuseBufferGPUVA.BaseAddress.UMD.Offset)
    return E_INVALIDARG;
  // Cross-adapter resources need no special storage: FeMe memory is already
  // shareable as is.
  constexpr UINT AllowedFlags =
      D3D12DDI_RESOURCE_FLAG_0003_SHADER_RESOURCE |
      D3D12DDI_RESOURCE_FLAG_0003_SIMULTANEOUS_ACCESS |
      D3D12DDI_RESOURCE_FLAG_0003_CROSS_ADAPTER |
      D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
      | D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET |
      D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL |
      D3D12DDI_RESOURCE_FLAG_0088_RAYTRACING_ACCELERATION_STRUCTURE
#endif
      ;
  if (static_cast<UINT>(Args->Flags) & ~AllowedFlags)
    return E_NOTIMPL;
  if ((Args->Flags &
       D3D12DDI_RESOURCE_FLAG_0088_RAYTRACING_ACCELERATION_STRUCTURE) &&
      Args->ResourceType != D3D12DDI_RT_BUFFER)
    return E_INVALIDARG;
  HRESULT StateResult =
      Args->InitialResourceState == UnknownResourceState
          ? S_OK
          : validateResourceState(*Args, Args->InitialResourceState);
  if (FAILED(StateResult))
    return StateResult;
  UINT Samples = Args->SampleDesc.Count;
  if (!Args->Width || !Samples ||
      (Samples == 1 && Args->SampleDesc.Quality &&
       !isWarpFeedbackFormat(Args->Format)))
    return E_INVALIDARG;
  if (Samples > 1) {
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
    // Like stock, one quality level plus the standard and center patterns.
    // The runtime requires the render-target or depth-stencil bit, which
    // allocation-info queries strip before describing storage. Like stock
    // (WriteableMSAATexturesSupported), multisampled resources may also be
    // unordered-access.
    UINT Quality = Args->SampleDesc.Quality;
    if (!warpMultisampleQualityLevels(Args->Format, Samples) ||
        (Quality && Quality != WarpStandardSamplePattern &&
         Quality != WarpCenterSamplePattern) ||
        Args->ResourceType != D3D12DDI_RT_TEXTURE2D || Args->MipLevels != 1 ||
        Args->pRowMajorLayout)
      return E_INVALIDARG;
#else
    return E_INVALIDARG;
#endif
  }
  ResourceGeometry Result;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  if (isWarpFeedbackFormat(Args->Format)) {
    // Stock stores one 32-bit mask per mip region of the top level, tightly
    // packed, and every mip subresource names that one grid. Like stock,
    // allocation info sizes row-major descriptions, which the runtime refuses
    // to create.
    UINT RegionW = 0, RegionH = 0;
    if (!warpFeedbackRegion(*Args, RegionW, RegionH) || Reserved ||
        Args->ResourceType != D3D12DDI_RT_TEXTURE2D ||
        (Args->Layout != D3D12DDI_TL_UNDEFINED &&
         Args->Layout != D3D12DDI_TL_ROW_MAJOR) ||
        Samples != 1 || !Args->Height || !Args->DepthOrArraySize ||
        !Args->MipLevels || Args->Width > 16384 || Args->Height > 16384 ||
        Args->DepthOrArraySize > 2048 || Args->MipLevels > Result.Mips.size() ||
        (Args->Flags & (D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET |
                        D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL)))
      return E_INVALIDARG;
    UINT64 Row = ((Args->Width + RegionW - 1) / RegionW) * 4;
    UINT64 Slice = Row * ((Args->Height + RegionH - 1) / RegionH);
    Result.MipCount = Args->MipLevels;
    for (UINT Mip = 0; Mip < Args->MipLevels; ++Mip)
      Result.Mips[Mip] = {0, Row, Slice, 4};
    Result.ByteSize = Slice * Args->DepthOrArraySize;
    Size =
        (Result.ByteSize + BufferAlignment - 1) & ~UINT64(BufferAlignment - 1);
    if (Geometry)
      *Geometry = std::move(Result);
    return S_OK;
  }
#endif
  if (Args->ResourceType == D3D12DDI_RT_BUFFER) {
    if (Args->Layout != D3D12DDI_TL_ROW_MAJOR || Args->pRowMajorLayout)
      return E_NOTIMPL;
    if (Args->Height != 1 || Args->DepthOrArraySize != 1 ||
        Args->MipLevels != 1 || Args->Format != DXGI_FORMAT_UNKNOWN ||
        Args->Width > std::numeric_limits<SIZE_T>::max() - BufferAlignment + 1)
      return E_INVALIDARG;
    Result.ByteSize = Args->Width;
  } else {
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
    bool Is3D = Args->ResourceType == D3D12DDI_RT_TEXTURE3D;
    if (Args->ResourceType != D3D12DDI_RT_TEXTURE1D &&
        Args->ResourceType != D3D12DDI_RT_TEXTURE2D && !Is3D)
      return E_NOTIMPL;
    if (isTiledLayout(Args->Layout)) {
      HRESULT Tiled = validateTiledDesc(*Args, Reserved);
      if (FAILED(Tiled))
        return Tiled;
    } else if (Reserved)
      return E_INVALIDARG;
    else if (Args->Layout != D3D12DDI_TL_UNDEFINED &&
             Args->Layout != D3D12DDI_TL_ROW_MAJOR)
      return E_NOTIMPL;
    auto LumaFormat = planeStorageFormat(Args->Format, 0);
    bool Planar = LumaFormat != DXGI_FORMAT_UNKNOWN;
    UINT ElementSize =
        warpTextureElementSize(Planar ? LumaFormat : Args->Format);
    UINT Block = warpTextureBlockExtent(Args->Format);
    UINT BlockWidth = warpTextureBlockWidth(Args->Format);
    if (!ElementSize)
      return E_NOTIMPL;
    // A block-compressed resource castable to an uncompressed format may be
    // written through that format, one block per texel.
    bool BlockWrites = castsToUncompressed(Args->Format);
    // Block-compressed textures are 2D or 3D, each depth slice in 4x4 blocks.
    if (Block > 1 &&
        (Args->ResourceType == D3D12DDI_RT_TEXTURE1D || Args->Width % Block ||
         Args->Height % Block ||
         (!BlockWrites &&
          (Args->Flags & D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS))))
      return E_INVALIDARG;
    // Packed 4:2:2 pixel pairs keep their stock row geometry in 2D and 3D.
    if (BlockWidth != Block &&
        (Args->ResourceType == D3D12DDI_RT_TEXTURE1D || Args->Width % 2))
      return E_INVALIDARG;
    if (rejectsUAVPermission(Args->Format) &&
        (Args->Flags & D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS))
      return E_INVALIDARG;
    if (isInterleavedDepthStencil(Args->Format) &&
        (Is3D || (Args->Flags & D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS)))
      return E_INVALIDARG;
    // Conventional draws write only linear color storage, including the
    // planes of planar video formats.
    if ((Args->Flags & D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET) &&
        ((Block > 1 && !BlockWrites) || BlockWidth > 1 ||
         isInterleavedDepthStencil(Args->Format)))
      return E_NOTIMPL;
    // Depth-stencil targets are 2D depth-family textures in implicit storage;
    // the runtime describes them as ROW_MAJOR without a required pitch.
    if (Args->Flags & D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL) {
      if (Args->Flags & (D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET |
                         D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS))
        return E_INVALIDARG;
      auto Family = warpTextureFormatFamily(Args->Format);
      if (Family != DXGI_FORMAT_R16_TYPELESS &&
          Family != DXGI_FORMAT_R24G8_TYPELESS &&
          Family != DXGI_FORMAT_R32_TYPELESS &&
          Family != DXGI_FORMAT_R32G8X24_TYPELESS)
        return E_INVALIDARG;
      // Relaxed format casting admits any format of a depth family; its
      // storage matches the depth format's.
      if (Args->ResourceType != D3D12DDI_RT_TEXTURE2D || Args->pRowMajorLayout)
        return E_NOTIMPL;
    }
    UINT DimensionLimit = Is3D ? 2048 : 16384;
    if (!Args->Height || !Args->DepthOrArraySize || !Args->MipLevels ||
        Args->Width > DimensionLimit || Args->Height > DimensionLimit ||
        Args->DepthOrArraySize > 2048 ||
        (Args->ResourceType == D3D12DDI_RT_TEXTURE1D && Args->Height != 1))
      return E_INVALIDARG;
    UINT MaxExtent = std::max(static_cast<UINT>(Args->Width), Args->Height);
    if (Is3D)
      MaxExtent = std::max(MaxExtent, UINT(Args->DepthOrArraySize));
    UINT MaxMips = 0;
    for (; MaxExtent; MaxExtent >>= 1)
      ++MaxMips;
    if (Args->MipLevels > MaxMips || Args->MipLevels > Result.Mips.size())
      return E_INVALIDARG;
    if (Planar &&
        (Args->ResourceType != D3D12DDI_RT_TEXTURE2D || Args->Width % 2 ||
         Args->Height % 2 || Args->MipLevels != 1 || Args->pRowMajorLayout))
      return E_INVALIDARG;
    // ROW_MAJOR without a required pitch still uses implicit stock storage.
    if (Planar) {
      UINT64 Row = (Args->Width * ElementSize + 3) & ~UINT64(3);
      UINT64 Slice =
          (Row * (Args->Height + Args->Height / 2) + 15) & ~UINT64(15);
      Result.MipCount = 2;
      Result.Mips[0] = {0, Row, Slice, ElementSize};
      Result.Mips[1] = {Row * Args->Height, Row, Slice, 2 * ElementSize};
      Result.ByteSize = Slice * Args->DepthOrArraySize;
    } else {
      bool Compact = !Args->pRowMajorLayout;
      UINT RowAlignment = Args->pRowMajorLayout ? 256 : Block == 1 ? 4 : 1;
      Result.MipCount = Args->MipLevels;
      Result.ByteSize = feme::image::computeSubresourceLayouts(
          Result.Mips.data(), Is3D, static_cast<UINT>(Args->Width),
          Args->Height, Is3D ? Args->DepthOrArraySize : 1, Args->MipLevels,
          Is3D ? 1 : Args->DepthOrArraySize, Samples, BlockWidth, Block,
          ElementSize, RowAlignment, Compact ? (Is3D ? 1 : 16) : 512,
          Compact ? 16 : 1);
    }
    if (Args->pRowMajorLayout) {
      if (Args->Layout != D3D12DDI_TL_ROW_MAJOR || Args->MipLevels != 1 ||
          (!Is3D && Args->DepthOrArraySize != 1))
        return E_INVALIDARG;
      auto &Mip = Result.Mips[0];
      const auto &Required = *Args->pRowMajorLayout;
      if (Required.RowPitch)
        Mip.RowPitch = Required.RowPitch;
      UINT64 Rows = (Args->Height + Block - 1) / Block;
      UINT64 RowBytes =
          ((Args->Width + BlockWidth - 1) / BlockWidth) * ElementSize;
      // The runtime describes cross-adapter row-major storage with 128-byte
      // aligned rows.
      if (Mip.RowPitch % 128 || Mip.RowPitch < RowBytes)
        return E_INVALIDARG;
      Mip.SlicePitch = Mip.RowPitch * Rows;
      if (Required.SlicePitch)
        Mip.SlicePitch = Required.SlicePitch;
      if (Mip.SlicePitch % 256 || Mip.SlicePitch < Mip.RowPitch * Rows)
        return E_INVALIDARG;
      Result.ByteSize = Mip.SlicePitch * (Is3D ? Args->DepthOrArraySize : 1);
    }
#else
    return E_NOTIMPL;
#endif
  }
  if (Result.ByteSize >
      std::numeric_limits<UINT32>::max() - BufferAlignment + 1)
    return E_NOTIMPL;
  Size = (Result.ByteSize + BufferAlignment - 1) & ~UINT64(BufferAlignment - 1);
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  // Tiled storage is whole 64KB tiles, which every mip owns separately.
  if (Args->ResourceType != D3D12DDI_RT_BUFFER && isTiledLayout(Args->Layout)) {
    TiledState Shape(nullptr);
    describeTileShape(*Args, Shape);
    UINT64 Tiles = countTiles(*Args, Shape, nullptr);
    if (Tiles > (std::numeric_limits<UINT32>::max() + UINT64(1)) / TileBytes)
      return E_NOTIMPL;
    Size = Tiles * TileBytes;
  } else if (Samples > 1) {
    // Placed multisample storage holds stock's quads.
    UINT64 Quads = multisampleQuadBytes(*Args);
    Size = std::max(Size, (Quads + BufferAlignment - 1) &
                              ~UINT64(BufferAlignment - 1));
  }
#endif
  if (Geometry)
    *Geometry = std::move(Result);
  return S_OK;
}

constexpr UINT SmallTextureAlignment = 4096;

HRESULT validateHeap(const D3D12DDIARG_CREATEHEAP_0001 *Args) {
  if (!Args)
    return E_NOTIMPL;
  // Tier 2 heaps arrive with every attribution flag; resource validation
  // still rejects unsupported render-target and depth-stencil resources.
  // From DDI 0115 the runtime also marks the heaps of committed resources
  // implicit; the mark changes nothing for FeMe. Cross-adapter heaps arrive
  // system-wide coherent, which all FeMe storage already is.
  constexpr UINT AllowedFlags = D3D12DDI_HEAP_FLAG_BUFFERS |
                                D3D12DDI_HEAP_FLAG_COHERENT_SYSTEMWIDE |
                                D3D12DDI_HEAP_FLAG_0115_IMPLICIT
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
                                | D3D12DDI_HEAP_FLAG_NON_RT_DS_TEXTURES |
                                D3D12DDI_HEAP_FLAG_RT_DS_TEXTURES
#endif
      ;
  if (Args->MemoryPool != D3D12DDI_MEMORY_POOL_L0 ||
      (static_cast<UINT>(Args->Flags) & ~AllowedFlags))
    return E_NOTIMPL;
  // A committed small texture gets an implicit heap of its 4KB-aligned size,
  // as reported by checkAllocationInfo.
  const bool SmallHeap = Args->Alignment == SmallTextureAlignment;
  if (!Args->ByteSize || Args->ByteSize > std::numeric_limits<SIZE_T>::max() ||
      Args->ByteSize % (SmallHeap ? SmallTextureAlignment : BufferAlignment) ||
      (Args->Alignment && !SmallHeap && Args->Alignment != BufferAlignment &&
       Args->Alignment != D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT) ||
      Args->CreationNodeMask != 1 || Args->VisibleNodeMask != 1 ||
      (Args->CPUPageProperty != D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE &&
       Args->CPUPageProperty != D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE &&
       Args->CPUPageProperty != D3D12DDI_CPU_PAGE_PROPERTY_WRITE_BACK))
    return E_INVALIDARG;
  if (Args->ByteSize > std::numeric_limits<UINT32>::max())
    return E_NOTIMPL;
  return S_OK;
}

UINT64 smallTextureSize(const D3D12DDIARG_CREATERESOURCE_0003 &Desc,
                        const ResourceGeometry &Geometry) {
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  if (Desc.ResourceType == D3D12DDI_RT_TEXTURE2D && !Desc.pRowMajorLayout &&
      !isTiledLayout(Desc.Layout) && !isWarpFeedbackFormat(Desc.Format) &&
      planeStorageFormat(Desc.Format, 0) == DXGI_FORMAT_UNKNOWN &&
      Geometry.Mips.front().SlicePitch <= BufferAlignment)
    return (Geometry.ByteSize + SmallTextureAlignment - 1) &
           ~UINT64(SmallTextureAlignment - 1);
#else
  (void)Desc;
  (void)Geometry;
#endif
  return 0;
}

HRESULT validateCreation(const D3D12DDIARG_CREATEHEAP_0001 *Heap,
                         const D3D12DDIARG_CREATERESOURCE_0003 *Resource,
                         D3D12DDI_HPROTECTEDRESOURCESESSION_0030 Protected) {
  if (Protected.pDrvPrivate)
    return E_NOTIMPL;
  if (!Heap) {
    if (!Resource)
      return E_NOTIMPL;
    UINT64 Size = 0;
    // Without a heap or placement, the runtime creates a reserved resource.
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
    if (!Resource->ReuseBufferGPUVA.BaseAddress.UMD.hResource.pDrvPrivate)
      return validateResource(Resource, Size, nullptr, true);
#else
    if (!Resource->ReuseBufferGPUVA.BaseAddress.UMD.hResource.pDrvPrivate)
      return E_NOTIMPL;
#endif
    return validateResource(Resource, Size);
  }
  if (Resource &&
      Resource->ReuseBufferGPUVA.BaseAddress.UMD.hResource.pDrvPrivate)
    return E_INVALIDARG;
  HRESULT Result = validateHeap(Heap);
  if (FAILED(Result))
    return Result;
  const bool SmallHeap = Heap->Alignment == SmallTextureAlignment;
  if (Resource) {
    UINT64 Size = 0;
    ResourceGeometry Geometry;
    Result = validateResource(Resource, Size, SmallHeap ? &Geometry : nullptr);
    if (FAILED(Result))
      return Result;
    if (SmallHeap) {
      Size = Resource->Layout == D3D12DDI_TL_UNDEFINED ||
                     Resource->Layout == D3D12DDI_TL_ROW_MAJOR
                 ? smallTextureSize(*Resource, Geometry)
                 : 0;
      if (!Size)
        return E_INVALIDARG;
    }

    if (Size > Heap->ByteSize)
      return E_INVALIDARG;
  } else if (SmallHeap) {
    return E_INVALIDARG;
  }
  return S_OK;
}

// The caller holds the resource registry lock throughout lookup and use.
ResourceState *findResource(WarpDeviceState &Owner, const void *Handle) {
  for (auto *Resource = static_cast<ResourceState *>(Owner.ResourceList);
       Resource; Resource = Resource->Next)
    if (Resource == Handle)
      return Resource;
  return nullptr;
}

HRESULT validatePlacement(WarpDeviceState *Owner,
                          const D3D12DDIARG_CREATERESOURCE_0003 *Args,
                          ResourceState *&Backing, UINT64 &Offset) {
  Backing = nullptr;
  if (!Owner || !Args)
    return E_INVALIDARG;
  const auto &Placement = Args->ReuseBufferGPUVA.BaseAddress.UMD;
  Backing = findResource(*Owner, Placement.hResource.pDrvPrivate);
  ResourceGeometry Geometry;
  UINT64 Size = 0;
  HRESULT Result = validateResource(Args, Size, &Geometry);
  if (FAILED(Result))
    return Result;
  // The runtime has already checked the application's requested alignment.
  UINT Alignment = BufferAlignment;
  if (UINT64 SmallSize = smallTextureSize(*Args, Geometry)) {
    Alignment = SmallTextureAlignment;
    Size = SmallSize;
  }
  if (!Backing || Backing->Desc.ResourceType != D3D12DDI_RT_BUFFER ||
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
      Backing->Tiled ||
#endif
      !Backing->Heap->Locked || !Backing->Heap->Memory)
    return E_INVALIDARG;
  // Cross-adapter heaps describe their backing buffer with the application's
  // unrounded size; placements may use the whole 64KB-rounded heap.
  UINT64 Extent = Backing->Desc.Width;
  if (Backing->Heap->ByteSize > Backing->Offset)
    Extent =
        std::max<UINT64>(Extent, Backing->Heap->ByteSize - Backing->Offset);
  if (Placement.Offset > Extent || Size > Extent - Placement.Offset ||
      (Backing->Offset + Placement.Offset) % Alignment)
    return E_INVALIDARG;
  Offset = Backing->Offset + Placement.Offset;
  return S_OK;
}

D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY calcPrivateSizes(
    D3D12DDI_HDEVICE Device, const D3D12DDIARG_CREATEHEAP_0001 *Heap,
    const D3D12DDIARG_CREATERESOURCE_0003 *Resource,
    D3D12DDI_HPROTECTEDRESOURCESESSION_0030 Protected) {
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  D3D12DDIARG_CREATERESOURCE_0003 Normalized;
  Resource = normalizeTiledLayout(
      Resource,
      !Heap && Resource &&
          !Resource->ReuseBufferGPUVA.BaseAddress.UMD.hResource.pDrvPrivate,
      Normalized);
#endif
  HRESULT Result = validateCreation(Heap, Resource, Protected);
  if (SUCCEEDED(Result) && !Heap &&
      Resource->ReuseBufferGPUVA.BaseAddress.UMD.hResource.pDrvPrivate) {
    auto *Owner = deviceState(Device);
    if (!Owner)
      Result = E_INVALIDARG;
    else {
      AcquireSRWLockShared(&Owner->ResourceLock);
      ResourceState *Backing = nullptr;
      UINT64 Offset = 0;
      Result = validatePlacement(Owner, Resource, Backing, Offset);
      ReleaseSRWLockShared(&Owner->ResourceLock);
    }
  }
  if (FAILED(Result)) {
    if (Heap)
      std::fprintf(stderr,
                   "FeMe WARP heap size: bytes=%llu align=%llu flags=0x%x "
                   "pool=%u cpu=%u nodes=%u/%u\n",
                   Heap->ByteSize, Heap->Alignment, Heap->Flags,
                   Heap->MemoryPool, Heap->CPUPageProperty,
                   Heap->CreationNodeMask, Heap->VisibleNodeMask);
    reportError(deviceState(Device), Result);
    return {};
  }
  return {Heap ? sizeof(HeapState) : 0, Resource ? sizeof(ResourceState) : 0};
}

HRESULT unlockAllocation(HeapState *State) {
  if (!State->Locked)
    return S_OK;
  auto *Owner = State->Owner;
  D3DDDICB_UNLOCK Unlock{};
  Unlock.NumAllocations = 1;
  Unlock.phAllocations = &State->Allocation;
  HRESULT Result = retainCallbackResult(
      Owner, Owner->KTCallbacks->pfnUnlockCb(Owner->RTDevice, &Unlock));
  if (Result == S_OK) {
    State->Locked = false;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
    ++Owner->TiledEpoch;
#endif
    return S_OK;
  }
  return FAILED(Result) ? Result : E_UNEXPECTED;
}

HRESULT releaseAllocation(HeapState *State) {
  auto *Owner = State->Owner;
  HRESULT Result = unlockAllocation(State);
  if (State->Allocation) {
    D3D12DDICB_DEALLOCATE_0022 Deallocate{};
    if (State->RTResource)
      Deallocate.hResource = State->RTResource;
    else {
      Deallocate.NumAllocations = 1;
      Deallocate.HandleList = &State->Allocation;
    }
    Deallocate.Flags = D3D12DDI_DEALLOCATE_FLAGS_0022_SYNCHRONOUS_DESTROY;
    D3D12DDI_HRTDEVICE Device{};
    Device.handle = Owner->RTDevice;
    HRESULT Released = retainCallbackResult(
        Owner, Owner->UMCallbacks->pfnDeallocateCb(Device, &Deallocate));
    if (Released == S_OK) {
      State->Allocation = 0;
      State->Memory = nullptr;
      State->Locked = false;
    }
    if (Result == S_OK && Released != S_OK)
      Result = FAILED(Released) ? Released : E_UNEXPECTED;
  }
  return Result;
}

HRESULT lockAllocation(HeapState *State) {
  if (!State->Allocation)
    return E_UNEXPECTED;
  auto *Owner = State->Owner;
  D3DDDICB_LOCK Lock{};
  Lock.hAllocation = State->Allocation;
  Lock.Flags.IgnoreSync = 1;
  Lock.Flags.DonotWait = 1;
  HRESULT Result = retainCallbackResult(
      Owner, Owner->KTCallbacks->pfnLockCb(Owner->RTDevice, &Lock));
  if (Result != S_OK)
    return FAILED(Result) ? Result : E_UNEXPECTED;
  State->Locked = true;
  State->Memory = Lock.pData;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  ++Owner->TiledEpoch;
#endif
  return State->Memory ? S_OK : E_UNEXPECTED;
}

bool needsSharedTextureLayout(const D3D12DDIARG_CREATERESOURCE_0003 &Desc) {
  return Desc.ResourceType == D3D12DDI_RT_TEXTURE3D || Desc.MipLevels > 1 ||
         Desc.DepthOrArraySize > 1 ||
         planeStorageFormat(Desc.Format, 0) != DXGI_FORMAT_UNKNOWN;
}

HRESULT validateHeapMapping(const HeapState &State) {
  MEMORY_BASIC_INFORMATION Mapping{};
  if (!VirtualQuery(State.Memory, &Mapping, sizeof(Mapping))) {
    DWORD Error = GetLastError();
    return Error ? HRESULT_FROM_WIN32(Error) : E_UNEXPECTED;
  }
  SIZE_T Offset = reinterpret_cast<UINT_PTR>(State.Memory) -
                  reinterpret_cast<UINT_PTR>(Mapping.BaseAddress);
  if (Mapping.State != MEM_COMMIT ||
      (Mapping.Protect & (0xff | PAGE_GUARD)) != PAGE_READWRITE ||
      Offset > Mapping.RegionSize ||
      State.AllocationByteSize > Mapping.RegionSize - Offset)
    return E_INVALIDARG;
  return S_OK;
}

HRESULT allocateHeap(HeapState *State,
                     const D3D12DDIARG_CREATERESOURCE_0003 *Resource,
                     const ResourceGeometry &Geometry,
                     ResourceHistory &History) {
  WarpKmdAllocationInfo PrivateInfo{};
  PrivateInfo.ResourceDimension = D3D10DDIRESOURCE_BUFFER;
  PrivateInfo.Width = Resource ? static_cast<UINT32>(Resource->Width)
                               : static_cast<UINT32>(State->ByteSize);
  PrivateInfo.Height = 1;
  PrivateInfo.Depth = 1;
  PrivateInfo.Pitch = Resource ? PrivateInfo.Width : 0;
  PrivateInfo.TotalSize = static_cast<UINT32>(State->ByteSize);
  PrivateInfo.ArraySize = 1;
  PrivateInfo.MipLevels = 1;
  PrivateInfo.SampleDesc.Count = 1;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  // Feedback maps are opaque, unshareable storage, which the KMD sees as a
  // buffer.
  if (Resource && Resource->ResourceType != D3D12DDI_RT_BUFFER &&
      !isWarpFeedbackFormat(Resource->Format)) {
    PrivateInfo.ResourceDimension =
        static_cast<D3D10DDIRESOURCE_TYPE>(Resource->ResourceType);
    PrivateInfo.Format = Resource->Format;
    PrivateInfo.Height = Resource->Height;
    PrivateInfo.Depth = Resource->ResourceType == D3D12DDI_RT_TEXTURE3D
                            ? Resource->DepthOrArraySize
                            : 1;
    PrivateInfo.ArraySize = Resource->ResourceType == D3D12DDI_RT_TEXTURE3D
                                ? 1
                                : Resource->DepthOrArraySize;
    PrivateInfo.MipLevels = Resource->MipLevels;
    PrivateInfo.Pitch = static_cast<UINT32>(Geometry.Mips[0].RowPitch);
    // Like stock, multisample exports record the quad layout and the pitch
    // of a row of quads, and 64KB-tiled exports record their layout and the
    // row pitch inside a tile.
    if (Resource->SampleDesc.Count > 1) {
      PrivateInfo.Pitch = static_cast<UINT32>(
          (Resource->Width + 1) / 2 * 4 * Resource->SampleDesc.Count *
          warpTextureElementSize(Resource->Format));
      PrivateInfo.Flags = WarpAllocationLayoutMultisampleQuads
                          << WarpAllocationLayoutShift;
    } else if (isTiledTexture(*Resource)) {
      TiledState Shape(nullptr);
      describeTileShape(*Resource, Shape);
      PrivateInfo.Pitch =
          Shape.TileWidth * warpTextureElementSize(Resource->Format);
      PrivateInfo.Flags =
          (Resource->Layout == D3D12DDI_TL_64KB_TILE_STANDARD_SWIZZLE
               ? WarpAllocationLayout64KBStandardSwizzle
               : WarpAllocationLayout64KBTiles)
          << WarpAllocationLayoutShift;
    }
    // Importers of FeMe exports recover the sample count from here.
    PrivateInfo.SampleDesc = Resource->SampleDesc;
  }
#else
  (void)Geometry;
#endif
  if (Resource)
    PrivateInfo.BindFlags =
        ((Resource->Flags & D3D12DDI_RESOURCE_FLAG_0003_SHADER_RESOURCE)
             ? D3D10_DDI_BIND_SHADER_RESOURCE
             : 0) |
        ((Resource->Flags & D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS)
             ? D3D11_DDI_BIND_UNORDERED_ACCESS
             : 0);
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  // Stock multisample exports permit sampling, UAV and output binding.
  if (Resource && Resource->ResourceType != D3D12DDI_RT_BUFFER &&
      Resource->SampleDesc.Count > 1)
    PrivateInfo.BindFlags =
        D3D10_DDI_BIND_SHADER_RESOURCE | D3D11_DDI_BIND_UNORDERED_ACCESS |
        ((Resource->Flags & D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET)
             ? D3D10_DDI_BIND_RENDER_TARGET
             : 0) |
        ((Resource->Flags & D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL)
             ? D3D10_DDI_BIND_DEPTH_STENCIL
             : 0);
#endif
  // Tiled storage is fully described by the resource and its layout bits.
  const bool LayoutStorage = Resource && needsSharedTextureLayout(*Resource)
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
                             && !isTiledTexture(*Resource) &&
                             Resource->SampleDesc.Count == 1 &&
                             !isWarpFeedbackFormat(Resource->Format)
#endif
      ;
  if (LayoutStorage) {
    if (PrivateInfo.TotalSize > UINT32_MAX - BufferAlignment)
      return E_OUTOFMEMORY;
    PrivateInfo.TotalSize += BufferAlignment;
  }
  HRESULT Result =
      State->Charge.reserve(UINT64(PrivateInfo.TotalSize) + sizeof(HeapState) +
                            (Resource ? resourceMetadataBytes(*Resource) : 0));
  if (FAILED(Result))
    return Result;
  if (Resource) {
    Result = History.allocate(*Resource);
    if (FAILED(Result))
      return Result;
  }
  // This DDI does not expose the application's sharing choice.
  PrivateInfo.Flags |= WarpAllocationFlagInAperture | WarpAllocationFlagShared;
  if (!Resource)
    PrivateInfo.Flags |= WarpAllocationFlagTilePool;
  if (State->CPUPageProperty != D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE)
    PrivateInfo.Flags |= WarpAllocationFlagCpuVisible;
  if (State->CPUPageProperty == D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE)
    PrivateInfo.Flags |= WarpAllocationFlagWriteCombine;
  D3D12DDI_ALLOCATION_INFO_0022 Info{};
  Info.pPrivateDriverData = &PrivateInfo;
  Info.PrivateDriverDataSize = sizeof(PrivateInfo);
  D3D12DDICB_ALLOCATE_0022 Allocate{};
  Allocate.hResource = State->RTResource;
  Allocate.NumAllocations = 1;
  Allocate.pAllocationInfo = &Info;
  D3D12DDI_HRTDEVICE Device{};
  Device.handle = State->Owner->RTDevice;
  Result = retainCallbackResult(
      State->Owner,
      State->Owner->UMCallbacks->pfnAllocateCb(Device, &Allocate));
  if (Result != S_OK)
    return FAILED(Result) ? Result : E_UNEXPECTED;
  State->Allocation = Info.hAllocation;
  State->AllocationByteSize = PrivateInfo.TotalSize;
  Result = lockAllocation(State);
  if (SUCCEEDED(Result)) {
    if (LayoutStorage) {
      Result = validateHeapMapping(*State);
      if (FAILED(Result))
        return Result;
    }
    std::memset(State->Memory, 0, State->ByteSize);
    if (LayoutStorage) {
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
      if (Geometry.MipCount > WarpSharedTextureLayout::MaxMips)
        return E_NOTIMPL;
      WarpSharedTextureLayout Layout{};
      Layout.Magic = WarpSharedTextureLayout::Signature;
      Layout.Version = WarpSharedTextureLayout::CurrentVersion;
      Layout.Size = sizeof(Layout);
      Layout.PayloadSize = State->ByteSize;
      Layout.DataSize = Geometry.ByteSize;
      Layout.ResourceType = Resource->ResourceType;
      Layout.Width = static_cast<UINT32>(Resource->Width);
      Layout.Height = Resource->Height;
      Layout.DepthOrArraySize = Resource->DepthOrArraySize;
      Layout.MipLevels = Resource->MipLevels;
      Layout.Format = Resource->Format;
      Layout.Flags = Resource->Flags;
      Layout.Layout = Resource->Layout;
      Layout.LayoutCount = Geometry.MipCount;
      for (UINT I = 0; I < Layout.LayoutCount; ++I) {
        const auto &Mip = Geometry.Mips[I];
        Layout.Mips[I] = {Mip.Offset, Mip.RowPitch, Mip.SlicePitch,
                          Mip.SampleStride};
      }
      auto *Storage =
          static_cast<unsigned char *>(State->Memory) + State->ByteSize;
      std::memset(Storage, 0, BufferAlignment);
      std::memcpy(Storage, &Layout, sizeof(Layout));
#else
      return E_NOTIMPL;
#endif
    }
  }
  return Result;
}

void publishHeap(HeapState &State, D3D12DDI_HHEAP Heap,
                 const D3D12DDIARG_CREATERESOURCE_0003 *ResourceArgs,
                 ResourceGeometry Geometry, ResourceHistory History,
                 D3D12DDI_HRESOURCE Resource,
                 [[maybe_unused]] std::unique_ptr<TiledState> Tiled) {
  auto *Owner = State.Owner;
  ++Owner->LiveHeaps;
  if (State.RTResource)
    ++AppCreated;
  if (ResourceArgs) {
    auto *Buffer =
        ::new (Resource.pDrvPrivate) ResourceState{Owner,
                                                   &State,
                                                   *ResourceArgs,
                                                   {},
                                                   std::move(Geometry),
                                                   std::move(History)};
    Buffer->Desc.pRowMajorLayout = nullptr;
    Buffer->Castable = pendingCastable();
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
    if (Tiled) {
      Buffer->Heap = &Tiled->Shadow;
      Buffer->Tiled = std::move(Tiled);
      ++Owner->LiveTiled;
    }
    Buffer->Indirect = true;
    ++State.IndirectCount;
#endif
    AcquireSRWLockExclusive(&Owner->ResourceLock);
    Buffer->Next = static_cast<ResourceState *>(Owner->ResourceList);
    Owner->ResourceList = Buffer;
    ReleaseSRWLockExclusive(&Owner->ResourceLock);
    ++State.ResourceCount;
    ++Owner->LiveResources;
  }
  AcquireSRWLockExclusive(&Owner->CpuPageableLock);
  State.Registration = {Owner->CpuPageableList, Heap.pDrvPrivate,
                        D3D12DDI_HT_HEAP};
  Owner->CpuPageableList = &State.Registration;
  ReleaseSRWLockExclusive(&Owner->CpuPageableLock);
}

bool availableHeapStorage(WarpDeviceState &Owner, const void *Heap,
                          const void *Resource) {
  if (Heap == Resource)
    return false;
  PageableAccess Access(&Owner);
  if (Access.contains(Heap, D3D12DDI_HT_HEAP) ||
      Access.contains(Resource, D3D12DDI_HT_HEAP))
    return false;
  AcquireSRWLockShared(&Owner.ResourceLock);
  bool Available = !findResource(Owner, Heap) && !findResource(Owner, Resource);
  ReleaseSRWLockShared(&Owner.ResourceLock);
  return Available;
}

HRESULT APIENTRY createHeapAndResource(
    D3D12DDI_HDEVICE Device, const D3D12DDIARG_CREATEHEAP_0001 *HeapArgs,
    D3D12DDI_HHEAP Heap, D3D12DDI_HRTRESOURCE RTResource,
    const D3D12DDIARG_CREATERESOURCE_0003 *ResourceArgs,
    const D3D12DDI_CLEAR_VALUES *ClearValues,
    D3D12DDI_HPROTECTEDRESOURCESESSION_0030 Protected,
    D3D12DDI_HRESOURCE Resource) {
  auto *Owner = deviceState(Device);
  if (!Owner || (HeapArgs && !Heap.pDrvPrivate) ||
      (ResourceArgs && !Resource.pDrvPrivate) ||
      (!ResourceArgs && Resource.pDrvPrivate))
    return E_INVALIDARG;
  // Optimized clear values are only a hint; every clear takes the same path.
  (void)ClearValues;
  HRESULT Result = Owner->QueueRemovalResult.load();
  if (FAILED(Result))
    return Result;
  const bool Reserved =
      !HeapArgs && ResourceArgs &&
      !ResourceArgs->ReuseBufferGPUVA.BaseAddress.UMD.hResource.pDrvPrivate;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  D3D12DDIARG_CREATERESOURCE_0003 Normalized;
  ResourceArgs = normalizeTiledLayout(ResourceArgs, Reserved, Normalized);
#endif
  Result = validateCreation(HeapArgs, ResourceArgs, Protected);
  if (FAILED(Result))
    return Result;
  ResourceGeometry Geometry;
  if (ResourceArgs) {
    UINT64 Size = 0;
    Result = validateResource(ResourceArgs, Size, &Geometry, Reserved);
    if (FAILED(Result))
      return Result;
  }
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  if (Reserved) {
    PageableAccess Access(Owner);
    if (Access.contains(Resource.pDrvPrivate, D3D12DDI_HT_HEAP))
      return E_INVALIDARG;
    std::unique_ptr<TiledState> Tiled;
    WarpMemoryReservation Charge;
    ResourceHistory History;
    Result =
        makeTiledState(Owner, *ResourceArgs, Geometry, true, nullptr, 0, Tiled);
    if (SUCCEEDED(Result))
      Result = Charge.reserve(resourceMetadataBytes(*ResourceArgs));
    if (SUCCEEDED(Result))
      Result = History.allocate(*ResourceArgs);
    if (FAILED(Result))
      return Result;
    AcquireSRWLockExclusive(&Owner->ResourceLock);
    if (findResource(*Owner, Resource.pDrvPrivate))
      Result = E_INVALIDARG;
    else {
      auto *Buffer =
          ::new (Resource.pDrvPrivate) ResourceState{Owner,
                                                     &Tiled->Shadow,
                                                     *ResourceArgs,
                                                     std::move(Charge),
                                                     std::move(Geometry),
                                                     std::move(History)};
      Buffer->Desc.pRowMajorLayout = nullptr;
      Buffer->Castable = pendingCastable();
      Buffer->Tiled = std::move(Tiled);
      Buffer->Next = static_cast<ResourceState *>(Owner->ResourceList);
      Owner->ResourceList = Buffer;
      ++Owner->LiveResources;
      ++Owner->LiveTiled;
    }
    ReleaseSRWLockExclusive(&Owner->ResourceLock);
    return Result;
  }
#endif
  if (!HeapArgs) {
    PageableAccess Access(Owner);
    if (Access.contains(Resource.pDrvPrivate, D3D12DDI_HT_HEAP))
      return E_INVALIDARG;
    AcquireSRWLockExclusive(&Owner->ResourceLock);
    ResourceState *Backing = nullptr;
    UINT64 Offset = 0;
    Result = validatePlacement(Owner, ResourceArgs, Backing, Offset);
    if (SUCCEEDED(Result) &&
        (Resource.pDrvPrivate == ResourceArgs->ReuseBufferGPUVA.BaseAddress.UMD
                                     .hResource.pDrvPrivate ||
         (Heap.pDrvPrivate && Heap.pDrvPrivate != Backing->Heap)))
      Result = E_INVALIDARG;
    if (SUCCEEDED(Result) && findResource(*Owner, Resource.pDrvPrivate))
      Result = E_INVALIDARG;
    WarpMemoryReservation Charge;
    ResourceHistory History;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
    std::unique_ptr<TiledState> Tiled;
    // Placed multisample textures alias other resources in stock's layout.
    if (SUCCEEDED(Result) &&
        (isTiledTexture(*ResourceArgs) || ResourceArgs->SampleDesc.Count > 1))
      Result = makeTiledState(Owner, *ResourceArgs, Geometry, false,
                              Backing->Heap, Offset, Tiled);
#endif
    if (SUCCEEDED(Result))
      Result = Charge.reserve(resourceMetadataBytes(*ResourceArgs));
    if (SUCCEEDED(Result))
      Result = History.allocate(*ResourceArgs);
    if (SUCCEEDED(Result)) {
      auto *Buffer =
          ::new (Resource.pDrvPrivate) ResourceState{Owner,
                                                     Backing->Heap,
                                                     *ResourceArgs,
                                                     std::move(Charge),
                                                     std::move(Geometry),
                                                     std::move(History)};
      Buffer->Desc.pRowMajorLayout = nullptr;
      Buffer->Castable = pendingCastable();
      Buffer->Offset = Offset;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
      if (Tiled) {
        Buffer->Heap = &Tiled->Shadow;
        Buffer->Offset = 0;
        Buffer->Tiled = std::move(Tiled);
        ++Owner->LiveTiled;
        Buffer->Indirect = true;
        ++Backing->Heap->IndirectCount;
      }
#endif
      Buffer->Next = static_cast<ResourceState *>(Owner->ResourceList);
      Owner->ResourceList = Buffer;
      Backing->PlacementBacking = true;
      ++Backing->Heap->ResourceCount;
      ++Owner->LiveResources;
    }
    ReleaseSRWLockExclusive(&Owner->ResourceLock);
    return Result;
  }
  if (!availableHeapStorage(*Owner, Heap.pDrvPrivate, Resource.pDrvPrivate))
    return E_INVALIDARG;
  if (!Owner->RTDevice || !Owner->KTCallbacks ||
      !Owner->KTCallbacks->pfnLockCb || !Owner->KTCallbacks->pfnUnlockCb ||
      !Owner->UMCallbacks || !Owner->UMCallbacks->pfnAllocateCb ||
      !Owner->UMCallbacks->pfnDeallocateCb)
    return E_NOINTERFACE;
  auto *State = ::new (Heap.pDrvPrivate) HeapState{
      Owner, RTResource.handle, static_cast<SIZE_T>(HeapArgs->ByteSize),
      HeapArgs->CPUPageProperty};
  ResourceHistory History;
  Result = allocateHeap(State, ResourceArgs, Geometry, History);
  std::unique_ptr<TiledState> Tiled;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  // Committed multisample textures keep stock's quad layout in their
  // allocation, which other processes and drivers may open.
  if (SUCCEEDED(Result) && ResourceArgs &&
      (isTiledTexture(*ResourceArgs) || ResourceArgs->SampleDesc.Count > 1))
    Result =
        makeTiledState(Owner, *ResourceArgs, Geometry, false, State, 0, Tiled);
#endif
  if (FAILED(Result)) {
    HRESULT Cleanup = releaseAllocation(State);
    Owner->HeapCleanupResult = Cleanup;
    if (FAILED(Cleanup))
      reportError(Owner, Cleanup);
    if (State->Allocation)
      State->Charge.retainLeakedBacking();
    History = {};
    State->~HeapState();
    return Result;
  }
  publishHeap(*State, Heap, ResourceArgs, std::move(Geometry),
              std::move(History), Resource, std::move(Tiled));
  return S_OK;
}

// Stock render-target/depth-stencil storage rounds every mip's texel width and
// height up to even values before applying its usual linear pitch and 16-byte
// subresource alignment. Block and planar formats keep their normal geometry.
void padOutputGeometry(const D3D12DDIARG_CREATERESOURCE_0003 &Desc,
                       ResourceGeometry &Geometry) {
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  if (Desc.ResourceType == D3D12DDI_RT_BUFFER ||
      warpTextureBlockWidth(Desc.Format) > 1 ||
      planeStorageFormat(Desc.Format, 0) != DXGI_FORMAT_UNKNOWN)
    return;
  bool Is3D = Desc.ResourceType == D3D12DDI_RT_TEXTURE3D;
  UINT64 Element = warpTextureElementSize(Desc.Format);
  UINT64 Offset = 0;
  for (UINT Level = 0; Level < Geometry.MipCount; ++Level) {
    UINT64 Width = std::max<UINT64>(1, Desc.Width >> Level);
    UINT64 Height = std::max(1u, Desc.Height >> Level);
    UINT64 Slices = Is3D ? std::max(1u, UINT(Desc.DepthOrArraySize) >> Level)
                         : Desc.DepthOrArraySize;
    auto &Mip = Geometry.Mips[Level];
    Offset = (Offset + 15) & ~UINT64(15);
    Mip.Offset = Offset;
    Mip.RowPitch = (((Width + 1) & ~UINT64(1)) * Element + 3) & ~UINT64(3);
    Mip.SlicePitch = Mip.RowPitch * ((Height + 1) & ~UINT64(1));
    if (!Is3D && Desc.DepthOrArraySize > 1)
      Mip.SlicePitch = (Mip.SlicePitch + 15) & ~UINT64(15);
    Offset += Mip.SlicePitch * Slices;
  }
  Geometry.ByteSize = Offset;
#else
  (void)Desc;
  (void)Geometry;
#endif
}

bool isCanonicalSharedTexture(const D3D12DDIARG_CREATERESOURCE_0003 &Desc,
                              const WarpKmdAllocationInfo &Info,
                              const ResourceGeometry &Geometry) {
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  // FeMe complex textures always carry an extra allocation-granularity trailer.
  // Only independently verified stock formats may omit that trailer.
  switch (Desc.Format) {
  case DXGI_FORMAT_NV12:
  case DXGI_FORMAT_P010:
  case DXGI_FORMAT_P016:
    if (Info.Height != Desc.Height + Desc.Height / 2)
      return false;
    break;
  case DXGI_FORMAT_BC1_TYPELESS:
  case DXGI_FORMAT_BC1_UNORM:
  case DXGI_FORMAT_BC1_UNORM_SRGB:
  case DXGI_FORMAT_BC2_TYPELESS:
  case DXGI_FORMAT_BC2_UNORM:
  case DXGI_FORMAT_BC2_UNORM_SRGB:
  case DXGI_FORMAT_BC3_TYPELESS:
  case DXGI_FORMAT_BC3_UNORM:
  case DXGI_FORMAT_BC3_UNORM_SRGB:
  case DXGI_FORMAT_BC4_TYPELESS:
  case DXGI_FORMAT_BC4_UNORM:
  case DXGI_FORMAT_BC4_SNORM:
  case DXGI_FORMAT_BC5_TYPELESS:
  case DXGI_FORMAT_BC5_UNORM:
  case DXGI_FORMAT_BC5_SNORM:
  case DXGI_FORMAT_BC6H_TYPELESS:
  case DXGI_FORMAT_BC6H_UF16:
  case DXGI_FORMAT_BC6H_SF16:
  case DXGI_FORMAT_BC7_TYPELESS:
  case DXGI_FORMAT_BC7_UNORM:
  case DXGI_FORMAT_BC7_UNORM_SRGB:
  case DXGI_FORMAT_R8_TYPELESS:
  case DXGI_FORMAT_R8_UINT:
  case DXGI_FORMAT_R8_SINT:
  case DXGI_FORMAT_R8_UNORM:
  case DXGI_FORMAT_R8G8_TYPELESS:
  case DXGI_FORMAT_R8G8_UNORM:
  case DXGI_FORMAT_R8G8_UINT:
  case DXGI_FORMAT_R8G8_SINT:
  case DXGI_FORMAT_R8G8B8A8_TYPELESS:
  case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
  case DXGI_FORMAT_R8G8B8A8_UINT:
  case DXGI_FORMAT_R8G8B8A8_SINT:
  case DXGI_FORMAT_R8G8B8A8_UNORM:
  case DXGI_FORMAT_R16_TYPELESS:
  case DXGI_FORMAT_R16_UNORM:
  case DXGI_FORMAT_R16_UINT:
  case DXGI_FORMAT_R16_SINT:
  case DXGI_FORMAT_R16_FLOAT:
  case DXGI_FORMAT_D16_UNORM:
  case DXGI_FORMAT_R16G16_TYPELESS:
  case DXGI_FORMAT_R16G16_UNORM:
  case DXGI_FORMAT_R16G16_UINT:
  case DXGI_FORMAT_R16G16_SINT:
  case DXGI_FORMAT_R16G16_FLOAT:
  case DXGI_FORMAT_R16G16B16A16_TYPELESS:
  case DXGI_FORMAT_R16G16B16A16_UINT:
  case DXGI_FORMAT_R16G16B16A16_SINT:
  case DXGI_FORMAT_R16G16B16A16_FLOAT:
  case DXGI_FORMAT_R32_TYPELESS:
  case DXGI_FORMAT_R32_FLOAT:
  case DXGI_FORMAT_R32_UINT:
  case DXGI_FORMAT_R32_SINT:
  case DXGI_FORMAT_D32_FLOAT:
  case DXGI_FORMAT_R24G8_TYPELESS:
  case DXGI_FORMAT_D24_UNORM_S8_UINT:
  case DXGI_FORMAT_R32G8X24_TYPELESS:
  case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
  case DXGI_FORMAT_R32G32_TYPELESS:
  case DXGI_FORMAT_R32G32_FLOAT:
  case DXGI_FORMAT_R32G32_UINT:
  case DXGI_FORMAT_R32G32_SINT:
  case DXGI_FORMAT_R32G32B32A32_TYPELESS:
  case DXGI_FORMAT_R32G32B32A32_FLOAT:
  case DXGI_FORMAT_R32G32B32A32_UINT:
  case DXGI_FORMAT_R32G32B32A32_SINT:
    break;
  default:
    return false;
  }
  return Geometry.MipCount && Info.Pitch == Geometry.Mips[0].RowPitch &&
         Info.TotalSize == ((Geometry.ByteSize + BufferAlignment - 1) &
                            ~UINT64(BufferAlignment - 1));
#else
  (void)Desc;
  (void)Info;
  (void)Geometry;
  return false;
#endif
}

HRESULT
describeOpenedResource(const D3D12DDIARG_OPENHEAP_0003 *Args,
                       D3D12DDI_HPROTECTEDRESOURCESESSION_0030 Protected,
                       D3D12DDIARG_CREATERESOURCE_0003 &Desc,
                       WarpKmdAllocationInfo &Info,
                       ResourceGeometry &Geometry) {
  if (!Args || Protected.pDrvPrivate || Args->NumAllocations != 1 ||
      !Args->pOpenAllocationInfo || Args->PrivateDriverDataSize)
    return E_INVALIDARG;
  const auto &Allocation = Args->pOpenAllocationInfo[0];
  if (!Allocation.hAllocation || !Allocation.pPrivateDriverData ||
      Allocation.PrivateDriverDataSize != sizeof(Info))
    return E_INVALIDARG;
  std::memcpy(&Info, Allocation.pPrivateDriverData, sizeof(Info));
  constexpr UINT32 RequiredFlags =
      WarpAllocationFlagInAperture | WarpAllocationFlagShared;
  // Stock cross-adapter row-major textures are linear, write-combined and
  // CPU-visible, with the allocation pitch. Stock does not set the
  // cross-adapter allocation bit on these exports.
  constexpr UINT32 CrossAdapterFlags = RequiredFlags |
                                       WarpAllocationFlagWriteCombine |
                                       WarpAllocationFlagCpuVisible;
  const bool CrossAdapter = Info.Flags == CrossAdapterFlags;
  // Stock and FeMe 64KB-tiled exports carry the layout in the flags.
  const UINT32 StorageLayout =
      (Info.Flags & WarpAllocationLayoutMask) >> WarpAllocationLayoutShift;
  // The KMD describes existing-memory heaps as cross-adapter buffers. Stock
  // reads only their size and CPU visibility.
  constexpr UINT32 StandardFlags =
      WarpAllocationFlagStandardSurface | WarpAllocationFlagExistingSysMem |
      WarpAllocationFlagInAperture | WarpAllocationFlagCrossAdapter |
      WarpAllocationFlagWriteCombine | WarpAllocationFlagShared |
      WarpAllocationFlagCpuVisible;
  const bool Standard = Info.ResourceDimension == D3D10DDIRESOURCE_BUFFER &&
                        (Info.Flags & WarpAllocationFlagCrossAdapter) &&
                        !(Info.Flags & ~StandardFlags);
  const bool Tiled =
      (Info.Flags & ~WarpAllocationLayoutMask) == RequiredFlags &&
      (StorageLayout == WarpAllocationLayout64KBTiles ||
       StorageLayout == WarpAllocationLayout64KBStandardSwizzle);
  // Both drivers export committed multisample textures, with either layout,
  // in the quad layout.
  const bool Quads =
      (Info.Flags & ~WarpAllocationLayoutMask) == RequiredFlags &&
      StorageLayout == WarpAllocationLayoutMultisampleQuads;
  // Stock D3D12 exports record only render-target/depth-stencil permission.
  // FeMe has no output-merger views, so those bits grant nothing here.
  constexpr UINT32 AllowedBindings =
      D3D10_DDI_BIND_SHADER_RESOURCE | D3D11_DDI_BIND_UNORDERED_ACCESS |
      D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_DEPTH_STENCIL;
  if ((Info.Flags != RequiredFlags && !CrossAdapter && !Tiled && !Quads &&
       !Standard) ||
      !Info.TotalSize || Info.TotalSize % BufferAlignment || Info.Usage ||
      Info.Depth > 2048 || Info.ArraySize > 2048 ||
      Info.MipLevels > WarpSharedTextureLayout::MaxMips ||
      !Info.SampleDesc.Count ||
      (Info.SampleDesc.Count == 1 && Info.SampleDesc.Quality) ||
      (Info.BindFlags & ~AllowedBindings))
    return E_INVALIDARG;
  // Multisample exports record the pitch of a row of quads.
  if ((Info.SampleDesc.Count > 1) != Quads ||
      (Quads &&
       (Info.ResourceDimension != D3D10DDIRESOURCE_TEXTURE2D ||
        Info.MipLevels != 1 ||
        Info.Pitch != (UINT64(Info.Width) + 1) / 2 * 4 * Info.SampleDesc.Count *
                          warpTextureElementSize(Info.Format))))
    return E_INVALIDARG;
  Desc.ResourceType =
      static_cast<D3D12DDI_RESOURCE_TYPE>(Info.ResourceDimension);
  Desc.Width = Info.Width;
  Desc.Height = Info.Height;
  Desc.DepthOrArraySize = static_cast<UINT16>(
      Desc.ResourceType == D3D12DDI_RT_TEXTURE3D ? Info.Depth : Info.ArraySize);
  Desc.MipLevels = static_cast<UINT16>(Info.MipLevels);
  Desc.Format = Info.Format;
  Desc.SampleDesc = Info.SampleDesc;
  Desc.Layout = D3D12DDI_TL_ROW_MAJOR;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  // FeMe's multisample 64KB storage differs from stock's, so tiled imports
  // are single-sample.
  if (Tiled &&
      (Info.SampleDesc.Count != 1 || Desc.ResourceType == D3D12DDI_RT_BUFFER))
    return E_INVALIDARG;
  if (Tiled)
    Desc.Layout = StorageLayout == WarpAllocationLayout64KBStandardSwizzle
                      ? D3D12DDI_TL_64KB_TILE_STANDARD_SWIZZLE
                      : D3D12DDI_TL_64KB_TILE_UNDEFINED_SWIZZLE;
  if (Quads)
    Desc.Layout = D3D12DDI_TL_UNDEFINED;
#else
  if (Tiled || Quads)
    return E_NOTIMPL;
#endif
  Desc.InitialResourceState = Args->InitialResourceState;
  Desc.Flags = static_cast<D3D12DDI_RESOURCE_FLAGS_0003>(
      ((Info.BindFlags & D3D10_DDI_BIND_SHADER_RESOURCE)
           ? D3D12DDI_RESOURCE_FLAG_0003_SHADER_RESOURCE
           : 0) |
      ((Info.BindFlags & D3D11_DDI_BIND_UNORDERED_ACCESS)
           ? D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS
           : 0));
  // Stock allocations can permit UAV binding even for formats whose cast
  // family has no typed UAVs. Keep the imported resource's format
  // restrictions, not that extra permission.
  if (warpTextureBlockExtent(Desc.Format) > 1 ||
      planeStorageFormat(Desc.Format, 0) != DXGI_FORMAT_UNKNOWN ||
      isInterleavedDepthStencil(Desc.Format) ||
      rejectsUAVPermission(Desc.Format) || Quads)
    Desc.Flags = static_cast<D3D12DDI_RESOURCE_FLAGS_0003>(
        Desc.Flags & ~D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS);
  if ((Desc.ResourceType == D3D12DDI_RT_TEXTURE3D && Info.ArraySize != 1) ||
      (Desc.ResourceType != D3D12DDI_RT_TEXTURE3D && Info.Depth != 1) ||
      (CrossAdapter && Desc.ResourceType != D3D12DDI_RT_BUFFER &&
       (Desc.ResourceType != D3D12DDI_RT_TEXTURE2D || Info.MipLevels != 1 ||
        Info.ArraySize != 1 || warpTextureBlockWidth(Desc.Format) > 1 ||
        planeStorageFormat(Desc.Format, 0) != DXGI_FORMAT_UNKNOWN ||
        isInterleavedDepthStencil(Desc.Format))))
    return E_INVALIDARG;
  if (Desc.ResourceType == D3D12DDI_RT_BUFFER) {
    if (Info.Width > Info.Pitch || Info.Pitch > Info.TotalSize)
      return E_INVALIDARG;
  } else {
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
    if (Desc.ResourceType != D3D12DDI_RT_TEXTURE1D &&
        Desc.ResourceType != D3D12DDI_RT_TEXTURE2D &&
        Desc.ResourceType != D3D12DDI_RT_TEXTURE3D)
      return E_INVALIDARG;
#else
    return E_NOTIMPL;
#endif
  }
  if (planeStorageFormat(Desc.Format, 0) != DXGI_FORMAT_UNKNOWN &&
      Info.Height % 3 == 0) {
    // Stock exports include both planes in the private allocation height.
    // FeMe version1 exports retain their logical height and explicit metadata.
    auto CanonicalDesc = Desc;
    CanonicalDesc.Height = Info.Height / 3 * 2;
    ResourceGeometry CanonicalGeometry;
    UINT64 CanonicalSize = 0;
    if (SUCCEEDED(validateResource(&CanonicalDesc, CanonicalSize,
                                   &CanonicalGeometry)) &&
        isCanonicalSharedTexture(CanonicalDesc, Info, CanonicalGeometry))
      Desc = CanonicalDesc;
  }
  UINT64 Size = 0;
  HRESULT Result = validateResource(&Desc, Size, &Geometry);
  if (FAILED(Result))
    return Result;
  // The tiles start at the allocation and follow the resource's tile order.
  if (Tiled)
    return Size <= Info.TotalSize ? S_OK : E_INVALIDARG;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  if (Quads)
    return multisampleQuadBytes(Desc) <= Info.TotalSize ? S_OK : E_INVALIDARG;
#endif
  if (Info.BindFlags &
      (D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_DEPTH_STENCIL))
    padOutputGeometry(Desc, Geometry);
  if (needsSharedTextureLayout(Desc))
    return isCanonicalSharedTexture(Desc, Info, Geometry) ||
                   (Info.TotalSize >= BufferAlignment &&
                    Geometry.ByteSize <= Info.TotalSize - BufferAlignment)
               ? S_OK
               : E_INVALIDARG;
  if (Desc.ResourceType != D3D12DDI_RT_BUFFER) {
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
    if (Geometry.MipCount != 1)
      return E_INVALIDARG;
    UINT Element = warpTextureElementSize(Desc.Format);
    UINT Block = warpTextureBlockExtent(Desc.Format);
    UINT BlockWidth = warpTextureBlockWidth(Desc.Format);
    UINT64 RowBytes = ((Desc.Width + BlockWidth - 1) / BlockWidth) * Element;
    if (Info.Pitch < RowBytes || Info.Pitch % Element)
      return E_INVALIDARG;
    auto &Mip = Geometry.Mips.front();
    Mip.RowPitch = Info.Pitch;
    Mip.SlicePitch = UINT64(Info.Pitch) * ((Desc.Height + Block - 1) / Block);
    Geometry.ByteSize = Mip.SlicePitch;
#endif
  }
  return Geometry.ByteSize <= Info.TotalSize ? S_OK : E_INVALIDARG;
}

HRESULT readSharedTextureLayout(HeapState &State,
                                const WarpKmdAllocationInfo &Info,
                                D3D12DDIARG_CREATERESOURCE_0003 &Desc,
                                ResourceGeometry &Geometry) {
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  if (isCanonicalSharedTexture(Desc, Info, Geometry))
    return S_OK;
  WarpSharedTextureLayout Layout{};
  std::memcpy(&Layout,
              static_cast<unsigned char *>(State.Memory) +
                  State.AllocationByteSize - BufferAlignment,
              sizeof(Layout));
  if (Layout.Magic != WarpSharedTextureLayout::Signature ||
      Layout.Version != WarpSharedTextureLayout::CurrentVersion ||
      Layout.Size != sizeof(Layout) || Layout.Reserved ||
      Layout.PayloadSize != State.AllocationByteSize - BufferAlignment ||
      Layout.PayloadSize % BufferAlignment ||
      Layout.DataSize > Layout.PayloadSize ||
      Layout.ResourceType != static_cast<UINT>(Desc.ResourceType) ||
      Layout.Width != Desc.Width || Layout.Height != Desc.Height ||
      Layout.DepthOrArraySize != Desc.DepthOrArraySize ||
      Layout.MipLevels != Desc.MipLevels ||
      Layout.Format != static_cast<UINT>(Desc.Format) ||
      Layout.Mips[0].RowPitch != Info.Pitch ||
      (Layout.Flags & ~D3D12DDI_RESOURCE_FLAG_0003_SIMULTANEOUS_ACCESS) !=
          static_cast<UINT>(Desc.Flags) ||
      Layout.LayoutCount > WarpSharedTextureLayout::MaxMips)
    return E_INVALIDARG;
  Desc.Flags = static_cast<D3D12DDI_RESOURCE_FLAGS_0003>(Layout.Flags);
  Desc.Layout = static_cast<D3D12DDI_TEXTURE_LAYOUT>(Layout.Layout);
  if (isTiledLayout(Desc.Layout))
    return E_NOTIMPL;
  UINT64 Required = 0;
  HRESULT Result = validateResource(&Desc, Required, &Geometry);
  if (FAILED(Result))
    return Result;
  if (Required > Layout.PayloadSize || Layout.LayoutCount != Geometry.MipCount)
    return E_INVALIDARG;
  bool Is3D = Desc.ResourceType == D3D12DDI_RT_TEXTURE3D;
  bool Planar = planeStorageFormat(Desc.Format, 0) != DXGI_FORMAT_UNKNOWN;
  if (Planar && Layout.DataSize == Geometry.ByteSize) {
    bool Canonical = true;
    for (UINT I = 0; I < Layout.LayoutCount; ++I) {
      const auto &Mip = Layout.Mips[I];
      const auto &Target = Geometry.Mips[I];
      Canonical &= Mip.Offset == Target.Offset &&
                   Mip.RowPitch == Target.RowPitch &&
                   Mip.SlicePitch == Target.SlicePitch &&
                   Mip.SampleStride == Target.SampleStride;
    }
    if (Canonical) {
      State.ByteSize = Layout.PayloadSize;
      return S_OK;
    }
  }
  UINT64 End = 0;
  for (UINT I = 0; I < Layout.LayoutCount; ++I) {
    const auto &Mip = Layout.Mips[I];
    auto &Target = Geometry.Mips[I];
    UINT Block = warpTextureBlockExtent(Desc.Format);
    UINT BlockWidth = warpTextureBlockWidth(Desc.Format);
    UINT Height = Planar ? Desc.Height >> I : std::max(1u, Desc.Height >> I);
    UINT Rows = (Height + Block - 1) / Block;
    UINT Slices = Is3D ? std::max(1u, UINT(Desc.DepthOrArraySize) >> I)
                       : Desc.DepthOrArraySize;
    UINT Element = warpTextureElementSize(
        Planar ? planeStorageFormat(Desc.Format, I) : Desc.Format);
    // Version1 metadata retains older byte-packed rows as explicit pitches.
    UINT64 MinimumRowPitch =
        Planar || BlockWidth != 1
            ? Target.RowPitch
            : std::max(UINT64(1), Desc.Width >> I) * Target.SampleStride;
    if (!Rows || !Element || Mip.Offset % Element ||
        Mip.RowPitch < MinimumRowPitch || Mip.RowPitch % Element ||
        Mip.SampleStride != Target.SampleStride ||
        Mip.RowPitch > Layout.DataSize / Rows ||
        Mip.SlicePitch < Mip.RowPitch * Rows || Mip.SlicePitch % Element ||
        Mip.Offset < End || Mip.Offset > Layout.DataSize ||
        Slices > (Layout.DataSize - Mip.Offset) / Mip.SlicePitch)
      return E_INVALIDARG;
    End = Mip.Offset + Mip.SlicePitch * Slices;
    Target = {Mip.Offset, Mip.RowPitch, Mip.SlicePitch, Mip.SampleStride};
  }
  if (End != Layout.DataSize)
    return E_INVALIDARG;
  Geometry.ByteSize = Layout.DataSize;
  State.ByteSize = Layout.PayloadSize;
  return S_OK;
#else
  (void)State;
  (void)Info;
  (void)Desc;
  (void)Geometry;
  return E_NOTIMPL;
#endif
}

D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY
calcPrivateOpenedSizes(D3D12DDI_HDEVICE, const D3D12DDIARG_OPENHEAP_0003 *Args,
                       D3D12DDI_HPROTECTEDRESOURCESESSION_0030 Protected) {
  D3D12DDIARG_CREATERESOURCE_0003 Desc{};
  WarpKmdAllocationInfo Info{};
  ResourceGeometry Geometry;
  if (FAILED(describeOpenedResource(Args, Protected, Desc, Info, Geometry)))
    return {};
  return {sizeof(HeapState), sizeof(ResourceState)};
}

HRESULT APIENTRY openHeapAndResource(
    D3D12DDI_HDEVICE Device, const D3D12DDIARG_OPENHEAP_0003 *Args,
    D3D12DDI_HHEAP Heap, D3D12DDI_HRTRESOURCE RTResource,
    D3D12DDI_HPROTECTEDRESOURCESESSION_0030 Protected,
    D3D12DDI_HRESOURCE Resource) {
  auto *Owner = deviceState(Device);
  if (!Owner || !Heap.pDrvPrivate || !Resource.pDrvPrivate ||
      !RTResource.handle)
    return E_INVALIDARG;
  HRESULT Result = Owner->QueueRemovalResult.load();
  if (FAILED(Result))
    return Result;
  D3D12DDIARG_CREATERESOURCE_0003 Desc{};
  WarpKmdAllocationInfo Info{};
  ResourceGeometry Geometry;
  Result = describeOpenedResource(Args, Protected, Desc, Info, Geometry);
  if (FAILED(Result))
    return Result;
  if (!availableHeapStorage(*Owner, Heap.pDrvPrivate, Resource.pDrvPrivate))
    return E_INVALIDARG;
  if (!Owner->RTDevice || !Owner->KTCallbacks ||
      !Owner->KTCallbacks->pfnLockCb || !Owner->KTCallbacks->pfnUnlockCb ||
      !Owner->UMCallbacks || !Owner->UMCallbacks->pfnDeallocateCb)
    return E_NOINTERFACE;
  // The runtime reports opened shares as custom write-back L0 heaps and
  // stock WARP maps them, so imported storage is CPU-visible.
  auto *State = ::new (Heap.pDrvPrivate)
      HeapState{Owner, RTResource.handle, Info.TotalSize,
                D3D12DDI_CPU_PAGE_PROPERTY_WRITE_BACK};
  Result = State->Charge.reserve(UINT64(Info.TotalSize) + sizeof(HeapState) +
                                 resourceMetadataBytes(Desc));
  ResourceHistory History;
  if (SUCCEEDED(Result))
    Result = History.allocate(Desc);
  if (FAILED(Result)) {
    State->~HeapState();
    return Result;
  }
  State->Allocation = Args->pOpenAllocationInfo[0].hAllocation;
  State->AllocationByteSize = Info.TotalSize;
  Result = lockAllocation(State);
  if (SUCCEEDED(Result))
    Result = validateHeapMapping(*State);
  std::unique_ptr<TiledState> Tiled;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  if (SUCCEEDED(Result) && (isTiledTexture(Desc) || Desc.SampleDesc.Count > 1))
    Result = makeTiledState(Owner, Desc, Geometry, false, State, 0, Tiled);
  else
#endif
      if (SUCCEEDED(Result) && needsSharedTextureLayout(Desc))
    Result = readSharedTextureLayout(*State, Info, Desc, Geometry);
  if (FAILED(Result)) {
    // The runtime still owns the open allocation until this DDI succeeds.
    HRESULT Cleanup = unlockAllocation(State);
    Owner->HeapCleanupResult = Cleanup;
    if (FAILED(Cleanup))
      reportError(Owner, Cleanup);
    History = {};
    State->~HeapState();
    return Result;
  }
  publishHeap(*State, Heap, &Desc, std::move(Geometry), std::move(History),
              Resource, std::move(Tiled));
  return S_OK;
}

void APIENTRY destroyHeapAndResource(D3D12DDI_HDEVICE Device,
                                     D3D12DDI_HHEAP Heap,
                                     D3D12DDI_HRESOURCE Resource) {
  auto *Owner = deviceState(Device);
  if (!Owner || (!Heap.pDrvPrivate && !Resource.pDrvPrivate)) {
    reportError(Owner, E_INVALIDARG);
    return;
  }
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  // Batches gather and scatter tiled storage under this lock, so neither a
  // tiled resource nor a heap backing tiles can retire beneath them.
  struct TiledScope {
    SRWLOCK *Lock;
    ~TiledScope() {
      if (Lock)
        ReleaseSRWLockExclusive(Lock);
    }
  } Tiled{Owner->LiveTiled.load() ? &Owner->TiledLock : nullptr};
  if (Tiled.Lock)
    AcquireSRWLockExclusive(Tiled.Lock);
#endif

  HeapState *State = nullptr;
  WarpCpuPageableRegistration **HeapEntry = nullptr;
  if (Heap.pDrvPrivate) {
    AcquireSRWLockExclusive(&Owner->CpuPageableLock);
    HeapEntry = &Owner->CpuPageableList;
    while (*HeapEntry && ((*HeapEntry)->Handle != Heap.pDrvPrivate ||
                          (*HeapEntry)->Type != D3D12DDI_HT_HEAP))
      HeapEntry = &(*HeapEntry)->Next;
    if (!*HeapEntry) {
      ReleaseSRWLockExclusive(&Owner->CpuPageableLock);
      reportError(Owner, E_INVALIDARG);
      return;
    }
    State = static_cast<HeapState *>(Heap.pDrvPrivate);
  }

  AcquireSRWLockExclusive(&Owner->ResourceLock);
  auto *First = static_cast<ResourceState *>(Owner->ResourceList);
  auto **ResourceEntry = &First;
  if (Resource.pDrvPrivate)
    while (*ResourceEntry && *ResourceEntry != Resource.pDrvPrivate)
      ResourceEntry = &(*ResourceEntry)->Next;
  auto *Buffer = Resource.pDrvPrivate ? *ResourceEntry : nullptr;
  if ((Resource.pDrvPrivate && !Buffer) ||
      (State && ((Buffer && ownerHeap(*Buffer) != State) ||
                 State->ResourceCount != (Buffer ? 1u : 0u)))) {
    ReleaseSRWLockExclusive(&Owner->ResourceLock);
    if (State)
      ReleaseSRWLockExclusive(&Owner->CpuPageableLock);
    reportError(Owner, E_INVALIDARG);
    return;
  }
  if (Buffer) {
    *ResourceEntry = Buffer->Next;
    Owner->ResourceList = First;
    if (auto *Storage = ownerHeap(*Buffer)) {
      --Storage->ResourceCount;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
      if (Buffer->Indirect)
        --Storage->IndirectCount;
#endif
    }
    --Owner->LiveResources;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
    if (Buffer->Tiled)
      --Owner->LiveTiled;
#endif
    Buffer->~ResourceState();
  }
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  // Tiles mapped to a destroyed heap become null tiles.
  if (State && Tiled.Lock)
    ++Owner->TiledEpoch;
  if (State && Tiled.Lock)
    for (auto *Entry = First; Entry; Entry = Entry->Next)
      if (Entry->Tiled)
        for (UINT64 I = 0; I < Entry->Tiled->TileCount; ++I)
          if (Entry->Tiled->Tiles[I].Heap == State)
            Entry->Tiled->Tiles[I] = {};
#endif
  ReleaseSRWLockExclusive(&Owner->ResourceLock);

  if (State) {
    HRESULT Result = releaseAllocation(State);
    bool Released = !State->Allocation;
    if (Released)
      *HeapEntry = State->Registration.Next;
    ReleaseSRWLockExclusive(&Owner->CpuPageableLock);
    Owner->HeapCleanupResult = Result;
    if (FAILED(Result))
      reportError(Owner, Result);
    if (!Released)
      return;
    --Owner->LiveHeaps;
    if (State->RTResource)
      ++AppDestroyed;
    State->~HeapState();
  }
}

HRESULT APIENTRY mapHeap(D3D12DDI_HDEVICE Device, D3D12DDI_HHEAP Heap,
                         void **Data) {
  auto *Owner = deviceState(Device);
  if (!Owner || !Data)
    return E_INVALIDARG;
  PageableAccess Access(Owner);
  if (!Access.contains(Heap.pDrvPrivate, D3D12DDI_HT_HEAP))
    return E_INVALIDARG;
  auto *State = static_cast<HeapState *>(Heap.pDrvPrivate);
  if (!State->Locked || !State->Memory ||
      State->CPUPageProperty == D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE)
    return E_INVALIDARG;
  AcquireSRWLockExclusive(&State->MapLock);
  if (State->MapCount == std::numeric_limits<SIZE_T>::max()) {
    ReleaseSRWLockExclusive(&State->MapLock);
    return E_UNEXPECTED;
  }
  ++State->MapCount;
  if (State->RTResource)
    ++AppMaps;
  *Data = State->Memory;
  ReleaseSRWLockExclusive(&State->MapLock);
  return S_OK;
}

void APIENTRY unmapHeap(D3D12DDI_HDEVICE Device, D3D12DDI_HHEAP Heap) {
  auto *Owner = deviceState(Device);
  if (Owner) {
    PageableAccess Access(Owner);
    if (Access.contains(Heap.pDrvPrivate, D3D12DDI_HT_HEAP)) {
      auto *State = static_cast<HeapState *>(Heap.pDrvPrivate);
      AcquireSRWLockExclusive(&State->MapLock);
      if (State->MapCount) {
        --State->MapCount;
        if (State->RTResource)
          ++AppUnmaps;
        ReleaseSRWLockExclusive(&State->MapLock);
        return;
      }
      ReleaseSRWLockExclusive(&State->MapLock);
    }
  }
  reportError(Owner, E_INVALIDARG);
}

void APIENTRY checkAllocationInfo(
    D3D12DDI_HDEVICE Device, const D3D12DDIARG_CREATERESOURCE_0003 *Args,
    D3D12DDI_RESOURCE_OPTIMIZATION_FLAGS Flags, UINT32 Alignment,
    UINT VisibleNodeMask, D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *Info) {
  UINT64 Size = 0;
  ResourceGeometry Geometry;
  // Opening a stock render-target/depth-stencil or cross-adapter share queries
  // its runtime description first. Storage depends on neither those bits nor
  // the initial state; owned creation validates them separately.
  D3D12DDIARG_CREATERESOURCE_0003 Storage{};
  if (Args) {
    Storage = *Args;
    Storage.InitialResourceState = D3D12DDI_RESOURCE_STATE_COMMON;
    Storage.Flags = static_cast<D3D12DDI_RESOURCE_FLAGS_0003>(
        Storage.Flags & ~(D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET |
                          D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL |
                          D3D12DDI_RESOURCE_FLAG_0003_CROSS_ADAPTER));
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
    D3D12DDIARG_CREATERESOURCE_0003 Normalized;
    Storage = *normalizeTiledLayout(&Storage, false, Normalized);
#endif
  }
  HRESULT Result = validateResource(
      Args ? &Storage : nullptr, Size,
      Alignment == SmallTextureAlignment ? &Geometry : nullptr);
  if (SUCCEEDED(Result) && Alignment == SmallTextureAlignment) {
    Size = Args->Layout == D3D12DDI_TL_UNDEFINED
               ? smallTextureSize(*Args, Geometry)
               : 0;
    if (!Size)
      Result = E_INVALIDARG;
  }
  // Multisample textures also place at the default 4MB MSAA alignment, and a
  // heap created with that alignment queries its backing buffer with it.
  bool MultisampleAlignment =
      Alignment == D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT && Args &&
      Args->SampleDesc.Count > 1;
  bool HeapAlignment =
      Alignment == D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT && Args &&
      Args->ResourceType == D3D12DDI_RT_BUFFER;
  if (SUCCEEDED(Result) && (!Info || VisibleNodeMask != 1 ||
                            (Alignment && Alignment != BufferAlignment &&
                             Alignment != SmallTextureAlignment &&
                             !MultisampleAlignment && !HeapAlignment)))
    Result = E_INVALIDARG;
  constexpr UINT AllowedFlags =
      D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_SHADER_RESOURCE |
      D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_UNORDERED_ACCESS |
      D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_DETERMINISTIC;
  if (SUCCEEDED(Result) && (static_cast<UINT>(Flags) & ~AllowedFlags))
    Result = E_NOTIMPL;
  if (FAILED(Result)) {
    if (Args)
      std::fprintf(
          stderr,
          "FeMe WARP allocation info: type=%u width=%llu height=%u "
          "format=%u layout=%u "
          "flags=0x%x optimizations=0x%x align=%u nodes=%u "
          "rowMajor=%u reuse=%u\n",
          Args->ResourceType, Args->Width, Args->Height, Args->Format,
          Args->Layout, Args->Flags, Flags, Alignment, VisibleNodeMask,
          Args->pRowMajorLayout != nullptr,
          Args->ReuseBufferGPUVA.BaseAddress.UMD.hResource.pDrvPrivate !=
              nullptr);
    reportError(deviceState(Device), Result);
    return;
  }
  *Info = {};
  Info->ResourceDataSize = Size;
  // Stock sizes multisample textures placed at the default 4MB alignment in
  // whole 4MB units.
  if (MultisampleAlignment)
    Info->ResourceDataSize = (Size + Alignment - 1) & ~UINT64(Alignment - 1);
  Info->ResourceDataAlignment = Alignment ? Alignment : BufferAlignment;
  Info->AdditionalDataHeaderAlignment = 1;
  Info->AdditionalDataAlignment = 1;
  Info->Layout = D3D12DDI_TL_ROW_MAJOR;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  Info->Layout = reportedLayout(*Args);
#endif
}

template <typename Callback>
bool queryResource(WarpDeviceState *Owner, const void *Handle, Callback Use) {
  if (!Owner || !Handle)
    return false;
  AcquireSRWLockShared(&Owner->ResourceLock);
  const auto *Resource = findResource(*Owner, Handle);
  bool Found = Resource != nullptr;
  if (Found)
    Use(*Resource);
  ReleaseSRWLockShared(&Owner->ResourceLock);
  return Found;
}

void APIENTRY checkExistingAllocationInfo(
    D3D12DDI_HDEVICE Device, D3D12DDI_HRESOURCE Resource,
    D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *Info) {
  auto *Owner = deviceState(Device);
  auto Fill = [&](const ResourceState &State) {
    *Info = {};
    Info->ResourceDataSize = (State.Geometry.ByteSize + BufferAlignment - 1) &
                             ~UINT64(BufferAlignment - 1);
    Info->ResourceDataAlignment = BufferAlignment;
    Info->AdditionalDataHeaderAlignment = 1;
    Info->AdditionalDataAlignment = 1;
    Info->Layout = D3D12DDI_TL_ROW_MAJOR;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
    if (State.Tiled && isTiledTexture(State.Desc))
      Info->ResourceDataSize = State.Tiled->TileCount * TileBytes;
    Info->Layout = reportedLayout(State.Desc);
#endif
  };
  if (!Info || !queryResource(Owner, Resource.pDrvPrivate, Fill))
    reportError(Owner, E_INVALIDARG);
}

D3D12DDI_GPU_VIRTUAL_ADDRESS APIENTRY
checkVirtualAddress(D3D12DDI_HDEVICE Device, D3D12DDI_HRESOURCE Resource) {
  auto *Owner = deviceState(Device);
  D3D12DDI_GPU_VIRTUAL_ADDRESS Address = 0;
  if (!queryResource(
          Owner, Resource.pDrvPrivate, [&](const ResourceState &State) {
            if (State.Desc.ResourceType == D3D12DDI_RT_BUFFER)
              Address = reinterpret_cast<ULONG_PTR>(State.Heap->Memory) +
                        State.Offset;
          }))
    reportError(Owner, E_INVALIDARG);
  return Address;
}

D3DKMT_HANDLE APIENTRY checkAllocationHandle(D3D12DDI_HDEVICE Device,
                                             D3D10DDI_HRESOURCE Resource) {
  auto *Owner = deviceState(Device);
  D3DKMT_HANDLE Handle = 0;
  if (!queryResource(Owner, Resource.pDrvPrivate,
                     [&](const ResourceState &State) {
                       if (auto *Heap = ownerHeap(State))
                         Handle = Heap->Allocation;
                     }))
    reportError(Owner, E_INVALIDARG);
  return Handle;
}

void APIENTRY checkSubresourceInfo(D3D12DDI_HDEVICE Device,
                                   D3D12DDI_HRESOURCE Resource,
                                   UINT Subresource,
                                   D3D12DDI_SUBRESOURCE_INFO *Info) {
  if (!Info) {
    reportError(deviceState(Device), E_INVALIDARG);
    return;
  }
  WarpBufferAccess Access(deviceState(Device));
  HRESULT Result = Access.subresource(Resource, Subresource, *Info);
  if (FAILED(Result))
    reportError(deviceState(Device), Result);
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  // CPU access to a 64KB texture addresses its tiles: each subresource
  // starts on a tile, and the strides step over rows and slices of tiles.
  else if (auto *Owner = deviceState(Device)) {
    const auto *Entry = findResource(*Owner, Resource.pDrvPrivate);
    if (Entry && Entry->Tiled && isTiledTexture(Entry->Desc)) {
      const auto &S = Entry->Tiled->Subresources[Subresource];
      Info->Offset = S.FirstTile * TileBytes;
      Info->RowStride = UINT64(S.TilesX) * TileBytes;
      Info->DepthStride = UINT64(S.TilesY) * Info->RowStride;
    }
  }
#endif
}

void APIENTRY getDebugAllocationInfo(
    D3D12DDI_HDEVICE Device, D3D12DDI_HANDLE_AND_TYPE Object, UINT *NumVAInfos,
    D3D12DDI_DEBUG_VIRTUAL_ADDRESS_ALLOCATION_INFO_0012 *, UINT *NumKMTInfos,
    D3D12DDI_DEBUG_KMT_ALLOCATION_INFO_0014 *KMTInfos) {
  auto *Owner = deviceState(Device);
  if (!NumVAInfos || !NumKMTInfos) {
    reportError(Owner, E_INVALIDARG);
    return;
  }
  const bool CanWriteKMTInfo = KMTInfos && *NumKMTInfos;
  *NumVAInfos = 0;
  *NumKMTInfos = 0;
  // Heaps own KMD allocations, as do query heaps and shader-visible
  // descriptor heaps. Other objects use CPU storage or borrow a heap's
  // allocation, and our software addresses are not KMD VA ranges.
  if (!Owner)
    return;
  PageableAccess Access(Owner);
  if (Object.Type == D3D12DDI_HT_DESCRIPTOR_HEAP ||
      Object.Type == D3D12DDI_HT_QUERY_HEAP) {
    for (auto *Entry = Owner->CpuPageableList; Entry; Entry = Entry->Next)
      if (Entry->Handle == Object.Handle && Entry->Type == Object.Type &&
          Entry->Allocation) {
        *NumKMTInfos = 1;
        if (CanWriteKMTInfo)
          KMTInfos[0] = {0, Entry->Allocation, 0, Entry->AllocationSize};
        break;
      }
    return;
  }
  if (Object.Type != D3D12DDI_HT_HEAP ||
      !Access.contains(Object.Handle, Object.Type))
    return;
  auto &Heap = *static_cast<const HeapState *>(Object.Handle);
  if (!Heap.Allocation)
    return;
  *NumKMTInfos = 1;
  if (CanWriteKMTInfo)
    KMTInfos[0] = {0, Heap.Allocation, 0, Heap.AllocationByteSize};
}

HRESULT validateObjects(const PageableAccess &Access, UINT Count,
                        const D3D12DDI_HANDLE_AND_TYPE *Objects) {
  if (Count && !Objects)
    return E_INVALIDARG;
  for (UINT I = 0; I < Count; ++I) {
    if (Objects[I].Type != D3D12DDI_HT_HEAP &&
        Objects[I].Type != D3D12DDI_HT_DESCRIPTOR_HEAP &&
        Objects[I].Type != D3D12DDI_HT_QUERY_HEAP) {
      std::fprintf(stderr, "FeMe residency unsupported object type=%u\n",
                   Objects[I].Type);
      return E_NOTIMPL;
    }
    if (!Access.contains(Objects[I].Handle, Objects[I].Type))
      return E_INVALIDARG;
  }
  return S_OK;
}

class ResidencyHandles {
  WarpMemoryReservation Charge;
  // Stock-runtime batches need no allocation; larger native lists still work.
  std::array<D3DKMT_HANDLE, 32> Inline;
  std::unique_ptr<D3DKMT_HANDLE[]> Dynamic;

public:
  HRESULT allocate(UINT Count) {
    if (Count <= Inline.size())
      return S_OK;
    HRESULT Result = Charge.reserve(UINT64(Count) * sizeof(D3DKMT_HANDLE));
    if (FAILED(Result))
      return Result;
    Dynamic.reset(new (std::nothrow) D3DKMT_HANDLE[Count]);
    return Dynamic ? S_OK : E_OUTOFMEMORY;
  }

  D3DKMT_HANDLE *data() { return Dynamic ? Dynamic.get() : Inline.data(); }
};

HRESULT APIENTRY makeResident(D3D12DDI_HDEVICE Device,
                              D3D12DDIARG_MAKERESIDENT_0001 *Args) {
  if (!Args || Args->NumAdapters != 1 || !Args->pRTPagingQueue ||
      !Args->pPagingFenceValue)
    return E_INVALIDARG;
  auto *Owner = deviceState(Device);
  if (!Owner)
    return E_INVALIDARG;
  HRESULT Result = Owner->QueueRemovalResult.load();
  if (FAILED(Result))
    return Result;
  PageableAccess Access(Owner);
  Result = validateObjects(Access, Args->NumObjects, Args->pObjects);
  if (FAILED(Result))
    return Result;
  UINT HeapCount = 0;
  for (UINT I = 0; I < Args->NumObjects; ++I)
    HeapCount += Args->pObjects[I].Type == D3D12DDI_HT_HEAP;
  // CPU metadata has no KMD allocation to page.
  if (!HeapCount) {
    Args->WaitMask = 0;
    Args->pPagingFenceValue[0] = 0;
    return S_OK;
  }
  if (!Args->pRTPagingQueue[0].handle)
    return E_INVALIDARG;
  if (!Owner->UMCallbacks || !Owner->UMCallbacks->pfnMakeResidentCb)
    return E_NOINTERFACE;
  ResidencyHandles Handles;
  Result = Handles.allocate(HeapCount);
  if (FAILED(Result))
    return Result;
  UINT Index = 0;
  for (UINT I = 0; I < Args->NumObjects; ++I)
    if (Args->pObjects[I].Type == D3D12DDI_HT_HEAP)
      Handles.data()[Index++] =
          static_cast<HeapState *>(Args->pObjects[I].Handle)->Allocation;
  D3DDDI_MAKERESIDENT Resident{};
  Resident.NumAllocations = HeapCount;
  Resident.AllocationList = Handles.data();
  Resident.Flags = Args->Flags;
  D3D12DDI_HRTDEVICE RTDevice{};
  RTDevice.handle = Owner->RTDevice;
  Result = retainCallbackResult(
      Owner, Owner->UMCallbacks->pfnMakeResidentCb(
                 RTDevice, Args->pRTPagingQueue[0], &Resident));
  if (Result == E_PENDING && !Resident.PagingFenceValue)
    return E_UNEXPECTED;
  if (Result == S_OK || Result == E_PENDING) {
    for (UINT I = 0; I < Args->NumObjects; ++I)
      if (Args->pObjects[I].Type == D3D12DDI_HT_HEAP &&
          static_cast<HeapState *>(Args->pObjects[I].Handle)->RTResource) {
        ++AppMakeResident;
        HasRTPagingQueue = true;
      }
    Args->WaitMask = Result == E_PENDING ? 1 : 0;
    Args->pPagingFenceValue[0] = Resident.PagingFenceValue;
    return Result;
  }
  return FAILED(Result) ? Result : E_UNEXPECTED;
}

HRESULT APIENTRY evict(D3D12DDI_HDEVICE Device, const D3D12DDIARG_EVICT *Args) {
  if (!Args)
    return E_INVALIDARG;
  auto *Owner = deviceState(Device);
  if (!Owner)
    return E_INVALIDARG;
  HRESULT Result = Owner->QueueRemovalResult.load();
  if (FAILED(Result))
    return Result;
  PageableAccess Access(Owner);
  Result = validateObjects(Access, Args->NumObjects, Args->pObjects);
  if (FAILED(Result))
    return Result;
  UINT HeapCount = 0;
  for (UINT I = 0; I < Args->NumObjects; ++I)
    HeapCount += Args->pObjects[I].Type == D3D12DDI_HT_HEAP;
  if (!HeapCount)
    return S_OK;
  if (!Owner->UMCallbacks || !Owner->UMCallbacks->pfnEvictCb)
    return E_NOINTERFACE;
  ResidencyHandles Handles;
  Result = Handles.allocate(HeapCount);
  if (FAILED(Result))
    return Result;
  UINT Index = 0;
  for (UINT I = 0; I < Args->NumObjects; ++I)
    if (Args->pObjects[I].Type == D3D12DDI_HT_HEAP)
      Handles.data()[Index++] =
          static_cast<HeapState *>(Args->pObjects[I].Handle)->Allocation;
  D3DDDICB_EVICT Evict{};
  Evict.NumAllocations = HeapCount;
  Evict.AllocationList = Handles.data();
  Evict.Flags = Args->Flags;
  D3D12DDI_HRTDEVICE RTDevice{};
  RTDevice.handle = Owner->RTDevice;
  Result = retainCallbackResult(
      Owner, Owner->UMCallbacks->pfnEvictCb(RTDevice, &Evict));
  if (Result == S_OK)
    for (UINT I = 0; I < Args->NumObjects; ++I)
      if (Args->pObjects[I].Type == D3D12DDI_HT_HEAP &&
          static_cast<HeapState *>(Args->pObjects[I].Handle)->RTResource)
        ++AppEvict;
  return Result == S_OK || FAILED(Result) ? Result : E_UNEXPECTED;
}
} // namespace

HRESULT allocateWarpRawMemory(WarpDeviceState *Owner, UINT64 Size,
                              WarpCpuPageableRegistration &Registration) {
  if (!Owner || !Owner->UMCallbacks || !Owner->UMCallbacks->pfnAllocateCb ||
      !Owner->UMCallbacks->pfnDeallocateCb || !Owner->KTCallbacks ||
      !Owner->KTCallbacks->pfnLockCb || !Owner->KTCallbacks->pfnUnlockCb)
    return E_NOINTERFACE;
  // Stock rounds these allocations up to whole pages.
  Size = (Size + 4095) & ~UINT64{4095};
  if (!Size || Size > UINT32_MAX)
    return E_OUTOFMEMORY;
  WarpKmdAllocationInfo PrivateInfo{};
  PrivateInfo.ResourceDimension = D3D10DDIRESOURCE_BUFFER;
  PrivateInfo.Width = static_cast<UINT32>(Size);
  PrivateInfo.Height = 1;
  PrivateInfo.Depth = 1;
  PrivateInfo.Format = DXGI_FORMAT_UNKNOWN;
  PrivateInfo.Pitch = static_cast<UINT32>(Size);
  PrivateInfo.TotalSize = static_cast<UINT32>(Size);
  PrivateInfo.ArraySize = 1;
  PrivateInfo.MipLevels = 1;
  PrivateInfo.Flags = WarpAllocationFlagInAperture;
  D3D12DDI_ALLOCATION_INFO_0022 Info{};
  Info.pPrivateDriverData = &PrivateInfo;
  Info.PrivateDriverDataSize = sizeof(PrivateInfo);
  D3D12DDICB_ALLOCATE_0022 Allocate{};
  Allocate.NumAllocations = 1;
  Allocate.pAllocationInfo = &Info;
  D3D12DDI_HRTDEVICE Device{};
  Device.handle = Owner->RTDevice;
  HRESULT Result = retainCallbackResult(
      Owner, Owner->UMCallbacks->pfnAllocateCb(Device, &Allocate));
  if (Result != S_OK)
    return FAILED(Result) ? Result : E_UNEXPECTED;
  if (!Info.hAllocation)
    return E_UNEXPECTED;
  Registration.Allocation = Info.hAllocation;
  Registration.AllocationSize = static_cast<UINT>(Size);
  D3DDDICB_LOCK Lock{};
  Lock.hAllocation = Info.hAllocation;
  Lock.Flags.IgnoreSync = 1;
  Lock.Flags.DonotWait = 1;
  Result = retainCallbackResult(
      Owner, Owner->KTCallbacks->pfnLockCb(Owner->RTDevice, &Lock));
  if (Result == S_OK && Lock.pData) {
    Registration.Memory = Lock.pData;
    return S_OK;
  }
  releaseWarpRawMemory(Owner, Registration);
  return FAILED(Result) ? Result : E_UNEXPECTED;
}

void releaseWarpRawMemory(WarpDeviceState *Owner,
                          WarpCpuPageableRegistration &Registration) {
  if (!Registration.Allocation)
    return;
  if (Registration.Memory) {
    D3DDDICB_UNLOCK Unlock{};
    Unlock.NumAllocations = 1;
    Unlock.phAllocations = &Registration.Allocation;
    retainCallbackResult(
        Owner, Owner->KTCallbacks->pfnUnlockCb(Owner->RTDevice, &Unlock));
  }
  D3D12DDICB_DEALLOCATE_0022 Deallocate{};
  Deallocate.NumAllocations = 1;
  Deallocate.HandleList = &Registration.Allocation;
  Deallocate.Flags = D3D12DDI_DEALLOCATE_FLAGS_0022_SYNCHRONOUS_DESTROY;
  D3D12DDI_HRTDEVICE Device{};
  Device.handle = Owner->RTDevice;
  retainCallbackResult(
      Owner, Owner->UMCallbacks->pfnDeallocateCb(Device, &Deallocate));
  Registration.Allocation = 0;
  Registration.AllocationSize = 0;
  Registration.Memory = nullptr;
}

void setWarpResourceStateValidationForTest(bool Strict) {
  StrictResourceStates = Strict;
}

#ifdef FEME_WARP_HEAP_TEST_LIBRARY
void failWarpHistoryAllocationForTest(bool Fail) {
  FailHistoryAllocation = Fail;
}
#endif

WarpExecutionBatch::WarpExecutionBatch(WarpDeviceState *Owner, bool CopyQueue)
    : Owner(Owner), CopyQueue(CopyQueue) {
  if (!Owner) {
    Result = E_INVALIDARG;
    return;
  }
  UINT64 Previous = Owner->ResourceExecutionSerial.load();
  for (;;) {
    if (Previous == std::numeric_limits<UINT64>::max()) {
      Result = E_UNEXPECTED;
      return;
    }
    if (Owner->ResourceExecutionSerial.compare_exchange_weak(Previous,
                                                             Previous + 1)) {
      Serial = Previous + 1;
      break;
    }
  }
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  // Batches gather tiled storage on entry and scatter it on exit, serialized
  // across queues while any tiled resource lives.
  if (Owner->LiveTiled.load()) {
    AcquireSRWLockExclusive(&Owner->TiledLock);
    TiledHeld = true;
    AcquireSRWLockShared(&Owner->ResourceLock);
    synchronizeAllTiled(*Owner, false, true);
    ReleaseSRWLockShared(&Owner->ResourceLock);
  }
#endif
}

WarpExecutionBatch::~WarpExecutionBatch() {
  if (!Serial)
    return;
  AcquireSRWLockShared(&Owner->ResourceLock);
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  if (TiledHeld)
    synchronizeAllTiled(*Owner, true, false);
#endif
  for (auto *Resource = static_cast<ResourceState *>(Owner->ResourceList);
       Resource; Resource = Resource->Next) {
    AcquireSRWLockExclusive(&Resource->TransitionLock);
    if (!Resource->HasExecutionHistory) {
      ReleaseSRWLockExclusive(&Resource->TransitionLock);
      continue;
    }
    for (UINT I = 0, Count = subresourceCount(Resource->Desc); I < Count; ++I) {
      auto &State = Resource->History.Execution[I];
      if (State.LastBatch != Serial || Resource->History.Pending[I].Active)
        continue;
      // Acceleration structures never decay: they stay in their state.
      if (Resource->AccelerationStructure ||
          State.State ==
              D3D12DDI_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE)
        continue;
      if (CopyQueue || Resource->Desc.ResourceType == D3D12DDI_RT_BUFFER ||
          (Resource->Desc.Flags &
           D3D12DDI_RESOURCE_FLAG_0003_SIMULTANEOUS_ACCESS) ||
          State.PromotedRead) {
        State.State = D3D12DDI_RESOURCE_STATE_COMMON;
        State.PromotedRead = false;
      }
    }
    ReleaseSRWLockExclusive(&Resource->TransitionLock);
  }
  ReleaseSRWLockShared(&Owner->ResourceLock);
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  if (TiledHeld)
    ReleaseSRWLockExclusive(&Owner->TiledLock);
#endif
}

WarpBufferAccess::WarpBufferAccess(WarpDeviceState *Owner,
                                   WarpExecutionBatch *Batch)
    : Owner(Owner), Batch(Batch) {
  if (Owner)
    AcquireSRWLockShared(&Owner->ResourceLock);
}

WarpBufferAccess::~WarpBufferAccess() {
  if (Owner)
    ReleaseSRWLockShared(&Owner->ResourceLock);
}

HRESULT WarpBufferAccess::range(D3D12DDI_HRESOURCE Resource, UINT64 Offset,
                                UINT64 Size, void *&Data, bool UnorderedAccess,
                                bool DataAccess,
                                D3D12DDI_RESOURCE_STATES Usage) {
  return storageRange(Resource, Offset, Size, Data, UnorderedAccess, true,
                      DataAccess, Usage);
}

HRESULT WarpBufferAccess::resourceRange(D3D12DDI_HRESOURCE Resource,
                                        UINT64 Offset, UINT64 Size, void *&Data,
                                        bool DataAccess,
                                        D3D12DDI_RESOURCE_STATES Usage) {
  return storageRange(Resource, Offset, Size, Data, false, false, DataAccess,
                      Usage);
}

HRESULT WarpBufferAccess::wholeCopyGeometry(D3D12DDI_HRESOURCE Destination,
                                            D3D12DDI_HRESOURCE Source,
                                            UINT64 &BufferBytes,
                                            UINT &Subresources) {
  if (!Owner || !Source.pDrvPrivate || !Destination.pDrvPrivate ||
      Source.pDrvPrivate == Destination.pDrvPrivate)
    return E_INVALIDARG;
  const auto *Src = findResource(*Owner, Source.pDrvPrivate);
  const auto *Dst = findResource(*Owner, Destination.pDrvPrivate);
  if (!Src || !Dst)
    return E_INVALIDARG;
  const auto &S = Src->Desc;
  const auto &D = Dst->Desc;
  if (S.ResourceType != D.ResourceType || S.Width != D.Width ||
      S.Height != D.Height || S.DepthOrArraySize != D.DepthOrArraySize ||
      S.MipLevels != D.MipLevels || S.SampleDesc.Count != D.SampleDesc.Count)
    return E_INVALIDARG;
  BufferBytes = 0;
  Subresources = 0;
  if (S.ResourceType == D3D12DDI_RT_BUFFER) {
    BufferBytes = Src->Geometry.ByteSize;
    return S_OK;
  }
  const bool SamePlanarFormat =
      S.Format == D.Format &&
      planeStorageFormat(S.Format, 0) != DXGI_FORMAT_UNKNOWN;
  if (!SamePlanarFormat &&
      !warpTextureCopyFormatsCompatible(S.Format, D.Format))
    return E_NOTIMPL;
  if (Src->Heap == Dst->Heap) {
    const auto *First = Src->Offset <= Dst->Offset ? Src : Dst;
    const auto *Second = First == Src ? Dst : Src;
    if (Second->Offset - First->Offset < First->Geometry.ByteSize)
      return E_INVALIDARG;
  }
  Subresources = subresourceCount(Src->Desc);
  return S_OK;
}

HRESULT WarpBufferAccess::storageRange(D3D12DDI_HRESOURCE Resource,
                                       UINT64 Offset, UINT64 Size, void *&Data,
                                       bool UnorderedAccess, bool BufferOnly,
                                       bool DataAccess,
                                       D3D12DDI_RESOURCE_STATES Usage) {
  Data = nullptr;
  if (!Owner || !Resource.pDrvPrivate)
    return E_INVALIDARG;
  if (Batch && (Batch->Owner != Owner || FAILED(Batch->status())))
    return Batch->Owner != Owner ? E_INVALIDARG : Batch->status();
  for (auto *Buffer = static_cast<ResourceState *>(Owner->ResourceList); Buffer;
       Buffer = Buffer->Next) {
    if (Buffer != Resource.pDrvPrivate)
      continue;
    if (!Buffer->Heap->Locked || !Buffer->Heap->Memory ||
        (BufferOnly && Buffer->Desc.ResourceType != D3D12DDI_RT_BUFFER) ||
        Offset > Buffer->Geometry.ByteSize ||
        Size > Buffer->Geometry.ByteSize - Offset ||
        (UnorderedAccess &&
         !(Buffer->Desc.Flags & D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS)))
      return E_INVALIDARG;
    if (DataAccess) {
      HRESULT Result = validateDataAccess(*Buffer, Offset, Size,
                                          Batch ? Batch->Serial : 0, Usage);
      if (FAILED(Result))
        return Result;
    }
    Data = static_cast<unsigned char *>(Buffer->Heap->Memory) + Buffer->Offset +
           Offset;
    return S_OK;
  }
  return E_INVALIDARG;
}

HRESULT WarpBufferAccess::validateTransition(
    const D3D12DDI_RESOURCE_TRANSITION_BARRIER_0003 &Transition) {
  if (!Owner || !Transition.hResource.pDrvPrivate)
    return E_INVALIDARG;
  for (auto *Entry = static_cast<ResourceState *>(Owner->ResourceList); Entry;
       Entry = Entry->Next) {
    if (Entry != Transition.hResource.pDrvPrivate)
      continue;
    for (auto State : {Transition.StateBefore, Transition.StateAfter}) {
      HRESULT Result = validateResourceState(Entry->Desc, State);
      if (FAILED(Result))
        return Result;
    }
    D3D12DDI_SUBRESOURCE_INFO Info{};
    return subresource(Transition.hResource,
                       Transition.Subresource ==
                               std::numeric_limits<UINT>::max()
                           ? 0
                           : Transition.Subresource,
                       Info);
  }
  return E_INVALIDARG;
}

HRESULT WarpBufferAccess::executeTransition(
    const D3D12DDI_RESOURCE_TRANSITION_BARRIER_0003 &Transition, UINT Flags) {
  HRESULT Result = validateTransition(Transition);
  if (FAILED(Result))
    return Result;
  if (Batch && (Batch->Owner != Owner || FAILED(Batch->status())))
    return Batch->Owner != Owner ? E_INVALIDARG : Batch->status();
  for (auto *Entry = static_cast<ResourceState *>(Owner->ResourceList); Entry;
       Entry = Entry->Next) {
    if (Entry != Transition.hResource.pDrvPrivate)
      continue;
    AcquireSRWLockExclusive(&Entry->TransitionLock);
    Result =
        applyTransition(*Entry, Transition, Flags, Batch ? Batch->Serial : 0);
    ReleaseSRWLockExclusive(&Entry->TransitionLock);
    return Result;
  }
  return E_INVALIDARG;
}

HRESULT WarpBufferAccess::validateBarrierRange(D3D12DDI_HRESOURCE Resource,
                                               UINT Subresource,
                                               const D3D12DDI_RANGE &Range) {
  if (!Owner || !Resource.pDrvPrivate || Range.Begin >= Range.End)
    return E_INVALIDARG;
  for (auto *Entry = static_cast<ResourceState *>(Owner->ResourceList); Entry;
       Entry = Entry->Next) {
    if (Entry != Resource.pDrvPrivate)
      continue;
    // Like stock WARP, a ranged barrier fences its whole subresource, so the
    // byte range is not checked against the subresource extent (the runtime
    // forwards AtomicCopyBuffer dependency ranges such as [1, UINT64_MAX)).
    if (Entry->Desc.ResourceType != D3D12DDI_RT_BUFFER) {
      if (Subresource == std::numeric_limits<UINT>::max())
        return S_OK;
      D3D12DDI_SUBRESOURCE_INFO Info{};
      return subresource(Resource, Subresource, Info, nullptr);
    }
    if (Subresource && Subresource != std::numeric_limits<UINT>::max())
      return E_INVALIDARG;
    return S_OK;
  }
  return E_INVALIDARG;
}

HRESULT WarpBufferAccess::executeEnhancedBarrier(
    D3D12DDI_HRESOURCE Resource,
    const D3D12DDI_BARRIER_SUBRESOURCE_RANGE_0088 *Range,
    D3D12DDI_BARRIER_LAYOUT Before, D3D12DDI_BARRIER_LAYOUT After) {
  if (!Owner || !Resource.pDrvPrivate)
    return E_INVALIDARG;
  if (Batch && (Batch->Owner != Owner || FAILED(Batch->status())))
    return Batch->Owner != Owner ? E_INVALIDARG : Batch->status();
  for (auto *Entry = static_cast<ResourceState *>(Owner->ResourceList); Entry;
       Entry = Entry->Next) {
    if (Entry != Resource.pDrvPrivate)
      continue;
    if ((Entry->Desc.ResourceType == D3D12DDI_RT_BUFFER) != !Range)
      return E_INVALIDARG;
    UINT Count = subresourceCount(Entry->Desc);
    UINT Mips = Entry->Desc.MipLevels, Layers = layerCount(Entry->Desc);
    UINT Planes = planeCount(Entry->Desc.Format);
    UINT FirstMip = 0, MipCount = Mips, FirstLayer = 0, LayerCount = Layers;
    UINT FirstPlane = 0, PlaneCount = Planes;
    D3D12DDI_RESOURCE_STATES State = UnknownResourceState;
    if (Range) {
      for (auto Layout : {Before, After}) {
        HRESULT Result = layoutState(Layout, State);
        if (FAILED(Result))
          return Result;
        if (State != UnknownResourceState &&
            FAILED(validateResourceState(Entry->Desc, State)))
          return E_INVALIDARG;
      }
      // NumMipLevels zero selects one subresource index, or all of them.
      if (!Range->NumMipLevels) {
        if (Range->IndexOrFirstMipLevel != std::numeric_limits<UINT>::max()) {
          if (Range->IndexOrFirstMipLevel >= Count)
            return E_INVALIDARG;
          FirstMip = Range->IndexOrFirstMipLevel % Mips;
          FirstLayer = Range->IndexOrFirstMipLevel / Mips % Layers;
          FirstPlane = Range->IndexOrFirstMipLevel / (Mips * Layers);
          MipCount = LayerCount = PlaneCount = 1;
        }
      } else {
        FirstMip = Range->IndexOrFirstMipLevel;
        MipCount = Range->NumMipLevels;
        FirstLayer = Range->FirstArraySlice;
        LayerCount = Range->NumArraySlices;
        FirstPlane = Range->FirstPlane;
        PlaneCount = Range->NumPlanes;
        if (FirstMip >= Mips || MipCount > Mips - FirstMip ||
            FirstLayer >= Layers || LayerCount > Layers - FirstLayer ||
            FirstPlane >= Planes || PlaneCount > Planes - FirstPlane)
          return E_INVALIDARG;
      }
    }
    if (!Batch)
      return S_OK;
    AcquireSRWLockExclusive(&Entry->TransitionLock);
    Entry->HasExecutionHistory = true;
    for (UINT Plane = FirstPlane; Plane < FirstPlane + PlaneCount; ++Plane)
      for (UINT Layer = FirstLayer; Layer < FirstLayer + LayerCount; ++Layer)
        for (UINT Mip = FirstMip; Mip < FirstMip + MipCount; ++Mip) {
          auto &Execution =
              Entry->History.Execution[(Plane * Layers + Layer) * Mips + Mip];
          Execution.State = State;
          Execution.PromotedRead = false;
          Execution.LastBatch = Batch->Serial;
        }
    ReleaseSRWLockExclusive(&Entry->TransitionLock);
    return S_OK;
  }
  return E_INVALIDARG;
}

void WarpBufferAccess::executeGlobalBarrier() {
  if (!Owner || !Batch || Batch->Owner != Owner)
    return;
  for (auto *Entry = static_cast<ResourceState *>(Owner->ResourceList); Entry;
       Entry = Entry->Next) {
    if (Entry->Desc.ResourceType != D3D12DDI_RT_BUFFER)
      continue;
    AcquireSRWLockExclusive(&Entry->TransitionLock);
    Entry->HasExecutionHistory = true;
    auto &Execution = Entry->History.Execution[0];
    Execution.State = UnknownResourceState;
    Execution.PromotedRead = false;
    Execution.LastBatch = Batch->Serial;
    ReleaseSRWLockExclusive(&Entry->TransitionLock);
  }
}

HRESULT WarpBufferAccess::description(D3D12DDI_HRESOURCE Resource,
                                      D3D12DDIARG_CREATERESOURCE_0003 &Desc,
                                      WarpCastableFormats *Castable) {
  if (!Owner || !Resource.pDrvPrivate)
    return E_INVALIDARG;
  for (auto *Entry = static_cast<ResourceState *>(Owner->ResourceList); Entry;
       Entry = Entry->Next)
    if (Entry == Resource.pDrvPrivate) {
      Desc = Entry->Desc;
      if (Castable)
        *Castable = Entry->Castable;
      return S_OK;
    }
  return E_INVALIDARG;
}

HRESULT WarpBufferAccess::storageBytes(D3D12DDI_HRESOURCE Resource,
                                       UINT64 &Bytes) {
  if (!Owner || !Resource.pDrvPrivate)
    return E_INVALIDARG;
  for (auto *Entry = static_cast<ResourceState *>(Owner->ResourceList); Entry;
       Entry = Entry->Next)
    if (Entry == Resource.pDrvPrivate) {
      Bytes = Entry->Geometry.ByteSize;
      return S_OK;
    }
  return E_INVALIDARG;
}

HRESULT WarpBufferAccess::subresource(
    D3D12DDI_HRESOURCE Resource, UINT Index, D3D12DDI_SUBRESOURCE_INFO &Info,
    D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT *Pitched,
    [[maybe_unused]] WarpTexelAccess *Texel) {
  if (!Owner || !Resource.pDrvPrivate)
    return E_INVALIDARG;
  for (auto *Entry = static_cast<ResourceState *>(Owner->ResourceList); Entry;
       Entry = Entry->Next) {
    if (Entry != Resource.pDrvPrivate)
      continue;
    Info = {};
    if (Entry->Desc.ResourceType == D3D12DDI_RT_BUFFER) {
      if (Index)
        return E_INVALIDARG;
      if (Pitched)
        return E_NOTIMPL;
      Info.RowStride = Info.DepthStride = Entry->Geometry.ByteSize;
      return S_OK;
    }
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
    const auto &Desc = Entry->Desc;
    bool Is3D = Desc.ResourceType == D3D12DDI_RT_TEXTURE3D;
    if (Index >= subresourceCount(Entry->Desc))
      return E_INVALIDARG;
    UINT Mip = Index % Desc.MipLevels;
    UINT Layers = layerCount(Desc);
    UINT Layer = (Index / Desc.MipLevels) % Layers;
    UINT Plane = Index / (Layers * Desc.MipLevels);
    const auto &MipLayout =
        Entry->Geometry
            .Mips[geometryPlane(Desc.Format, Plane) * Desc.MipLevels + Mip];
    auto Layout = feme::image::computeSubresourceLayout(
        Is3D, Is3D ? Desc.DepthOrArraySize : 1, MipLayout, Mip, Layer);
    Info.Offset = Layout.Offset;
    Info.RowStride = MipLayout.RowPitch;
    Info.DepthStride = MipLayout.SlicePitch;
    bool Interleaved = isInterleavedDepthStencil(Desc.Format);
    if (Texel) {
      DXGI_FORMAT Storage = planeStorageFormat(Desc.Format, Plane);
      UINT Element = warpTextureElementSize(
          Storage == DXGI_FORMAT_UNKNOWN ? Desc.Format : Storage);
      *Texel = Interleaved ? depthStencilPlaneAccess(Desc.Format, Plane)
                           : WarpTexelAccess{Element, 0, Element};
    }
    if (Pitched) {
      DXGI_FORMAT Format = planeStorageFormat(Desc.Format, Plane);
      if (Interleaved)
        Format = Plane ? DXGI_FORMAT_R8_TYPELESS : DXGI_FORMAT_R32_TYPELESS;
      if (Format == DXGI_FORMAT_UNKNOWN)
        Format = Desc.Format;
      UINT Shift = Mip + geometryPlane(Desc.Format, Plane);
      UINT Block = warpTextureBlockExtent(Format);
      UINT BlockWidth = warpTextureBlockWidth(Format);
      UINT Width = std::max(1u, static_cast<UINT>(Desc.Width) >> Shift);
      UINT Height = std::max(1u, Desc.Height >> Shift);
      *Pitched = {Format,
                  (Width + BlockWidth - 1) / BlockWidth * BlockWidth,
                  (Height + Block - 1) / Block * Block,
                  Is3D ? std::max(1u, UINT(Desc.DepthOrArraySize) >> Mip) : 1,
                  static_cast<UINT>(MipLayout.RowPitch),
                  static_cast<UINT>(MipLayout.SlicePitch)};
    }
    return S_OK;
#else
    return E_NOTIMPL;
#endif
  }
  return E_INVALIDARG;
}

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
HRESULT WarpBufferAccess::imageView(
    const D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 &View,
    FeMeWarpImageBinding &Image,
    std::array<FeMeWarpImageMipLayout, FeMeWarpMaxImageMipLevels> &Layouts,
    bool UnorderedAccess) {
  Image = {};
  Image.Namespace = UnorderedAccess ? 2 : 1;
  if (!Owner || !warpTextureViewFormatCompatible(View.Format, View.Format) ||
      (UnorderedAccess && isSampledOnlyFormat(View.Format)) ||
      (warpTextureBlockExtent(View.Format) > 1 &&
       (UnorderedAccess ||
        (View.ResourceDimension != D3D12DDI_RD_TEXTURE2D &&
         View.ResourceDimension != D3D12DDI_RD_TEXTURECUBE))) ||
      !FeMeWarpValidComponentMapping(View.Shader4ComponentMapping))
    return E_INVALIDARG;
  UINT FirstMip = 0, MipCount = 0, FirstLayer = 0, LayerCount = 1;
  UINT Plane = 0;
  FLOAT Clamp = 0;
  D3D12DDI_RESOURCE_TYPE Type = D3D12DDI_RT_TEXTURE2D;
  switch (View.ResourceDimension) {
  case D3D12DDI_RD_TEXTURE1D:
    Type = D3D12DDI_RT_TEXTURE1D;
    FirstMip = View.Tex1D.MostDetailedMip;
    MipCount = View.Tex1D.MipLevels;
    FirstLayer = View.Tex1D.FirstArraySlice;
    LayerCount = View.Tex1D.ArraySize;
    Clamp = View.Tex1D.ResourceMinLODClamp;
    Image.Dimension = LayerCount > 1 ? FeMeWarpImageDimension::Texture1DArray
                                     : FeMeWarpImageDimension::Texture1D;
    break;
  case D3D12DDI_RD_TEXTURE2D:
    FirstMip = View.Tex2D.MostDetailedMip;
    MipCount = View.Tex2D.MipLevels;
    FirstLayer = View.Tex2D.FirstArraySlice;
    LayerCount = View.Tex2D.ArraySize;
    Clamp = View.Tex2D.ResourceMinLODClamp;
    Plane = View.Tex2D.PlaneSlice;
    if (Plane &&
        (Plane != 1 || (View.Format != DXGI_FORMAT_R8G8_UNORM &&
                        View.Format != DXGI_FORMAT_R8G8_UINT &&
                        View.Format != DXGI_FORMAT_R16G16_UNORM &&
                        View.Format != DXGI_FORMAT_R16G16_UINT &&
                        View.Format != DXGI_FORMAT_X24_TYPELESS_G8_UINT &&
                        View.Format != DXGI_FORMAT_X32_TYPELESS_G8X24_UINT)))
      return E_NOTIMPL;
    Image.Dimension = LayerCount > 1 ? FeMeWarpImageDimension::Texture2DArray
                                     : FeMeWarpImageDimension::Texture2D;
    break;
  case D3D12DDI_RD_TEXTURE3D:
    Type = D3D12DDI_RT_TEXTURE3D;
    FirstMip = View.Tex3D.MostDetailedMip;
    MipCount = View.Tex3D.MipLevels;
    Clamp = View.Tex3D.ResourceMinLODClamp;
    Image.Dimension = FeMeWarpImageDimension::Texture3D;
    break;
  case D3D12DDI_RD_TEXTURECUBE:
    FirstMip = View.TexCube.MostDetailedMip;
    MipCount = View.TexCube.MipLevels;
    FirstLayer = View.TexCube.First2DArrayFace;
    if (!View.TexCube.NumCubes || View.TexCube.NumCubes > 2048 / 6 ||
        FirstLayer % 6)
      return E_INVALIDARG;
    LayerCount = View.TexCube.NumCubes * 6;
    Clamp = View.TexCube.ResourceMinLODClamp;
    Image.Dimension = View.TexCube.NumCubes > 1
                          ? FeMeWarpImageDimension::TextureCubeArray
                          : FeMeWarpImageDimension::TextureCube;
    break;
  case D3D12DDI_RD_BUFFER:
  case D3D12DDI_RD_RAYTRACING_ACCELERATION_STRUCTURE_0042:
#ifdef FEME_WARP_PREVIEW_DDI
  case D3D12DDI_RD_BUFFER_BYTE_OFFSET_0121:
#endif
    return E_NOTIMPL;
  }
  if (View.ResourceDimension < D3D12DDI_RD_TEXTURE1D ||
      View.ResourceDimension > D3D12DDI_RD_TEXTURECUBE ||
      FirstMip >= FeMeWarpMaxImageMipLevels || !MipCount ||
      (MipCount != UINT_MAX &&
       MipCount > FeMeWarpMaxImageMipLevels - FirstMip) ||
      !LayerCount || FirstLayer > 2048 || LayerCount > 2048 - FirstLayer)
    return E_INVALIDARG;
  if (!std::isfinite(Clamp) || Clamp < 0)
    return E_INVALIDARG;
  // ResourceMinLODClamp counts resource mips; sampling counts view mips.
  Image.MinLODClamp = std::max(0.0f, Clamp - float(FirstMip));
  Image.Format = View.Format;
  Image.Shader4ComponentMapping = View.Shader4ComponentMapping;
  if (!View.hDrvResource.pDrvPrivate)
    return S_OK;
  for (auto *Entry = static_cast<ResourceState *>(Owner->ResourceList); Entry;
       Entry = Entry->Next) {
    if (Entry != View.hDrvResource.pDrvPrivate)
      continue;
    const auto &Desc = Entry->Desc;
    bool Volume = Type == D3D12DDI_RT_TEXTURE3D;
    UINT Layers = Volume ? 1 : Desc.DepthOrArraySize;
    // A feedback map binds, through its paired UAV, as one R32_UINT mip of
    // mip-region masks per array slice.
    if (isWarpFeedbackFormat(Desc.Format)) {
      UINT RW = 0, RH = 0;
      if (!UnorderedAccess || View.Format != DXGI_FORMAT_R32_UINT ||
          View.ResourceDimension != D3D12DDI_RD_TEXTURE2D || Plane ||
          !warpFeedbackRegion(Desc, RW, RH) || !Entry->Heap->Locked ||
          !Entry->Heap->Memory || FirstMip || MipCount != 1 ||
          FirstLayer >= Layers || LayerCount > Layers - FirstLayer)
        return E_INVALIDARG;
      Image.Data =
          static_cast<unsigned char *>(Entry->Heap->Memory) + Entry->Offset;
      Image.SizeInBytes = Entry->Geometry.ByteSize;
      Image.Width = UINT((Desc.Width + RW - 1) / RW);
      Image.Height = (Desc.Height + RH - 1) / RH;
      Image.Depth = 1;
      Image.ArrayLayers = LayerCount;
      Image.MipLevels = Image.MipLayoutCount = 1;
      const auto &Mip = Entry->Geometry.Mips[0];
      Layouts[0] = {Mip.Offset + UINT64(FirstLayer) * Mip.SlicePitch,
                    Mip.RowPitch, Mip.SlicePitch};
      Image.MipLayouts = Layouts.data();
      return S_OK;
    }
    auto PlaneFormat = planeStorageFormat(Desc.Format, Plane);
    bool Planar = PlaneFormat != DXGI_FORMAT_UNKNOWN;
    // Interleaved depth-stencil planes share one texel geometry; as stock,
    // the view format alone selects the depth or stencil bytes and the plane
    // slice is ignored (a multisampled view has none to give).
    bool Compatible =
        Planar
            ? View.ResourceDimension == D3D12DDI_RD_TEXTURE2D &&
                  warpTextureViewFormatCompatible(PlaneFormat, View.Format) &&
                  (View.Format == DXGI_FORMAT_R8_UNORM ||
                   View.Format == DXGI_FORMAT_R8_UINT ||
                   View.Format == DXGI_FORMAT_R8G8_UNORM ||
                   View.Format == DXGI_FORMAT_R8G8_UINT ||
                   View.Format == DXGI_FORMAT_R16_UNORM ||
                   View.Format == DXGI_FORMAT_R16_UINT ||
                   View.Format == DXGI_FORMAT_R16G16_UNORM ||
                   View.Format == DXGI_FORMAT_R16G16_UINT)
        : isInterleavedDepthStencil(Desc.Format)
            ? warpTextureViewFormatCompatible(Desc.Format, View.Format)
            : !Plane &&
                  (warpTextureViewFormatCompatible(Desc.Format, View.Format) ||
                   (warpCastableTo(Entry->Castable, View.Format) &&
                    warpTextureViewFormatCompatible(View.Format, View.Format)));
    // An uncompressed view of a block-compressed resource addresses one
    // texel per block.
    UINT ViewBlock = warpTextureBlockExtent(Desc.Format) /
                     warpTextureBlockExtent(View.Format);
    // Packed pixel-pair video views address one RGBA texel per pair.
    bool PairAlias = warpTextureBlockWidth(Desc.Format) == 2 &&
                     !isSampledOnlyFormat(Desc.Format);
    if (Desc.ResourceType != Type || !Compatible ||
        (warpTextureBlockWidth(Desc.Format) == 2 &&
         View.ResourceDimension != D3D12DDI_RD_TEXTURE2D) ||
        (PairAlias && Desc.MipLevels != 1) ||
        !(Desc.Flags &
          (UnorderedAccess ? D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS
                           : D3D12DDI_RESOURCE_FLAG_0003_SHADER_RESOURCE)) ||
        !Entry->Heap->Locked || !Entry->Heap->Memory ||
        FirstMip >= Desc.MipLevels || FirstLayer >= Layers ||
        LayerCount > Layers - FirstLayer ||
        Entry->Geometry.MipCount != Desc.MipLevels * (Planar ? 2u : 1u) ||
        (View.ResourceDimension == D3D12DDI_RD_TEXTURECUBE &&
         Desc.Width != Desc.Height))
      return E_INVALIDARG;
    if (MipCount == UINT_MAX)
      MipCount = Desc.MipLevels - FirstMip;
    if (MipCount > Desc.MipLevels - FirstMip)
      return E_INVALIDARG;
    if (Desc.SampleDesc.Count > 1) {
      // Multisampled UAVs (RWTexture2DMS) arrive as 2D views too.
      if (View.ResourceDimension != D3D12DDI_RD_TEXTURE2D ||
          !warpMultisampleLoadFormat(View.Format))
        return E_INVALIDARG;
      Image.Dimension = LayerCount > 1
                            ? FeMeWarpImageDimension::Texture2DMSArray
                            : FeMeWarpImageDimension::Texture2DMS;
      Image.SampleCount = Desc.SampleDesc.Count;
      Image.CenterSamples = Desc.SampleDesc.Quality == WarpCenterSamplePattern;
    }
    Image.Data =
        static_cast<unsigned char *>(Entry->Heap->Memory) + Entry->Offset;
    Image.SizeInBytes = Entry->Geometry.ByteSize;
    UINT Shift = FirstMip + geometryPlane(Desc.Format, Plane);
    Image.Width = std::max(1u, static_cast<UINT>(Desc.Width) >> Shift);
    if (PairAlias)
      Image.Width = (Image.Width + 1) / 2;
    Image.Height = std::max(1u, Desc.Height >> Shift);
    Image.Width = (Image.Width + ViewBlock - 1) / ViewBlock;
    Image.Height = (Image.Height + ViewBlock - 1) / ViewBlock;
    Image.Depth =
        Volume ? std::max(1u, UINT(Desc.DepthOrArraySize) >> FirstMip) : 1;
    Image.ArrayLayers = LayerCount;
    Image.MipLevels = Image.MipLayoutCount = MipCount;
    if (Entry->Tiled && Entry->Tiled->Reserved) {
      // Tile extents count resource elements; scale them to view texels.
      const TiledState &T = *Entry->Tiled;
      auto &R = Image.Residency;
      R.Tiles = T.Tiles.get();
      R.TileStride = sizeof(TileRef);
      R.TileCount = T.TileCount;
      R.Subresources = T.Subresources.get();
      R.SubresourceStride = sizeof(TiledSubresource);
      R.SubresourceCount = T.SubresourceCount;
      R.MipStride = Desc.MipLevels;
      R.FirstMip = FirstMip;
      R.FirstLayer = Volume ? 0 : FirstLayer;
      R.TileWidth = T.TileWidth * warpTextureBlockWidth(Desc.Format) /
                    (PairAlias ? 2 : 1) / ViewBlock;
      R.TileHeight =
          T.TileHeight * warpTextureBlockExtent(Desc.Format) / ViewBlock;
      R.TileDepth = T.TileDepth;
    }
    for (UINT I = 0; I < MipCount; ++I) {
      const auto &Mip =
          Entry->Geometry
              .Mips[geometryPlane(Desc.Format, Plane) * Desc.MipLevels +
                    FirstMip + I];
      Layouts[I] = {Mip.Offset + UINT64(FirstLayer) * Mip.SlicePitch,
                    Mip.RowPitch, Mip.SlicePitch};
    }
    Image.MipLayouts = Layouts.data();
    return S_OK;
  }
  return E_INVALIDARG;
}

void WarpBufferAccess::bufferResidency(D3D12DDI_HRESOURCE Resource,
                                       UINT64 Offset,
                                       FeMeWarpTileResidency &Residency) {
  Residency = {};
  const auto *Entry = Owner && Resource.pDrvPrivate
                          ? findResource(*Owner, Resource.pDrvPrivate)
                          : nullptr;
  if (!Entry || !Entry->Tiled || !Entry->Tiled->Reserved ||
      !Entry->Tiled->Buffer)
    return;
  const TiledState &T = *Entry->Tiled;
  Residency.Tiles = T.Tiles.get();
  Residency.TileStride = sizeof(TileRef);
  Residency.TileCount = T.TileCount;
  Residency.FirstByte = Offset;
}

HRESULT WarpBufferAccess::imageView(
    const D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 &View,
    FeMeWarpImageBinding &Image,
    std::array<FeMeWarpImageMipLayout, FeMeWarpMaxImageMipLevels> &Layouts) {
  D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 Selected{};
  Selected.hDrvResource = View.hDrvResource;
  Selected.Format = View.Format;
  Selected.ResourceDimension = View.ResourceDimension;
  Selected.Shader4ComponentMapping = FeMeWarpDefaultComponentMapping;
  switch (View.ResourceDimension) {
  case D3D12DDI_RD_TEXTURE1D:
    Selected.Tex1D.MostDetailedMip = View.Tex1D.MipSlice;
    Selected.Tex1D.MipLevels = 1;
    Selected.Tex1D.FirstArraySlice = View.Tex1D.FirstArraySlice;
    Selected.Tex1D.ArraySize = View.Tex1D.ArraySize;
    break;
  case D3D12DDI_RD_TEXTURE2D:
    Selected.Tex2D.MostDetailedMip = View.Tex2D.MipSlice;
    Selected.Tex2D.MipLevels = 1;
    Selected.Tex2D.FirstArraySlice = View.Tex2D.FirstArraySlice;
    Selected.Tex2D.ArraySize = View.Tex2D.ArraySize;
    Selected.Tex2D.PlaneSlice = View.Tex2D.PlaneSlice;
    break;
  case D3D12DDI_RD_TEXTURE3D:
    if (!View.Tex3D.WSize || View.Tex3D.FirstW >= 2048 ||
        (View.Tex3D.WSize != UINT_MAX &&
         View.Tex3D.WSize > 2048 - View.Tex3D.FirstW))
      return E_INVALIDARG;
    Selected.Tex3D.MostDetailedMip = View.Tex3D.MipSlice;
    Selected.Tex3D.MipLevels = 1;
    break;
  case D3D12DDI_RD_TEXTURECUBE:
  case D3D12DDI_RD_BUFFER:
  case D3D12DDI_RD_RAYTRACING_ACCELERATION_STRUCTURE_0042:
#ifdef FEME_WARP_PREVIEW_DDI
  case D3D12DDI_RD_BUFFER_BYTE_OFFSET_0121:
#endif
    return E_NOTIMPL;
  }
  HRESULT Result = imageView(Selected, Image, Layouts, true);
  if (FAILED(Result) || !Image.Data ||
      View.ResourceDimension != D3D12DDI_RD_TEXTURE3D)
    return Result;
  if (View.Tex3D.FirstW >= Image.Depth ||
      (View.Tex3D.WSize != UINT_MAX &&
       View.Tex3D.WSize > Image.Depth - View.Tex3D.FirstW))
    return E_INVALIDARG;
  // WARP compute addressing starts at FirstW, but reports the full mip depth.
  // WSize is validated here, not used as the shader's depth bound.
  Image.FirstDepthSlice = View.Tex3D.FirstW;
  return S_OK;
}
#endif

HRESULT WarpBufferAccess::address(UINT64 Address, void *&Data, UINT64 &Size,
                                  bool UnorderedAccess, UINT64 AccessSize,
                                  D3D12DDI_RESOURCE_STATES Usage) {
  Data = nullptr;
  Size = 0;
  if (!Owner || !Address)
    return E_INVALIDARG;
  if (Batch && (Batch->Owner != Owner || FAILED(Batch->status())))
    return Batch->Owner != Owner ? E_INVALIDARG : Batch->status();
  auto ExtentAtAddress = [&](const ResourceState &Buffer) -> UINT64 {
    UINT64 Base = reinterpret_cast<UINT64>(Buffer.Heap->Memory) + Buffer.Offset;
    if (Buffer.Desc.ResourceType != D3D12DDI_RT_BUFFER ||
        Buffer.PlacementBacking || !Buffer.Heap->Locked || !Base ||
        Address < Base || Address - Base >= Buffer.Desc.Width)
      return 0;
    if (UnorderedAccess &&
        !(Buffer.Desc.Flags & D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS))
      return 0;
    return Buffer.Desc.Width - (Address - Base);
  };
  for (auto *Buffer = static_cast<ResourceState *>(Owner->ResourceList); Buffer;
       Buffer = Buffer->Next) {
    // A root GPUVA has no resource identity. Bound overlapping aliases by the
    // largest live logical extent, never by the implicit backing allocation.
    Size = std::max(Size, ExtentAtAddress(*Buffer));
  }
  if (Size && AccessSize <= Size) {
    Data = reinterpret_cast<void *>(Address);
    if (!AccessSize)
      return S_OK;
    // Any eligible logical alias may supply the complete requested data span.
    for (auto *Buffer = static_cast<ResourceState *>(Owner->ResourceList);
         Buffer; Buffer = Buffer->Next) {
      UINT64 Extent = ExtentAtAddress(*Buffer);
      if (Extent >= AccessSize) {
        HRESULT Result =
            validateDataAccess(*Buffer, Buffer->Desc.Width - Extent, AccessSize,
                               Batch ? Batch->Serial : 0, Usage);
        if (SUCCEEDED(Result))
          return Result;
        if (Result != E_INVALIDARG) {
          Data = nullptr;
          Size = 0;
          return Result;
        }
      }
    }
  }
  Data = nullptr;
  Size = 0;
  return E_INVALIDARG;
}

HRESULT WarpBufferAccess::heapExtent(UINT64 Address, UINT64 &Bytes) {
  Bytes = 0;
  if (!Owner || !Address)
    return E_INVALIDARG;
  for (auto *Buffer = static_cast<ResourceState *>(Owner->ResourceList); Buffer;
       Buffer = Buffer->Next) {
    UINT64 Memory = reinterpret_cast<UINT64>(Buffer->Heap->Memory);
    UINT64 Base = Memory + Buffer->Offset;
    if (Buffer->Desc.ResourceType != D3D12DDI_RT_BUFFER ||
        Buffer->PlacementBacking || !Buffer->Heap->Locked || !Memory ||
        Address < Base || Address - Base >= Buffer->Desc.Width ||
        Address - Memory >= Buffer->Heap->ByteSize)
      continue;
    Bytes =
        std::max<UINT64>(Bytes, Buffer->Heap->ByteSize - (Address - Memory));
  }
  return Bytes ? S_OK : E_INVALIDARG;
}

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
void WarpBufferAccess::synchronizeTiled() {
  if (Owner && Batch && Batch->TiledHeld)
    synchronizeAllTiled(*Owner, true, true);
}

void WarpBufferAccess::acquireTiled(D3D12DDI_HRESOURCE Resource) {
  if (!Owner || !Batch || !Batch->TiledHeld)
    return;
  const auto *R = findResource(*Owner, Resource.pDrvPrivate);
  if (R && R->Tiled && volatileTiles(*R->Tiled, true))
    refreshTiled(*R);
}

HRESULT
WarpBufferAccess::copyTiles(D3D12DDI_HRESOURCE Resource,
                            const D3D12DDI_TILED_RESOURCE_COORDINATE &Start,
                            const D3D12DDI_TILE_REGION_SIZE &Size,
                            D3D12DDI_HRESOURCE Buffer, UINT64 Offset,
                            UINT Flags) {
  if (!Owner || !Batch || !Batch->TiledHeld)
    return E_INVALIDARG;
  const auto *Tiled = findResource(*Owner, Resource.pDrvPrivate);
  if (!Tiled || !Tiled->Tiled)
    return E_INVALIDARG;
  const bool ToTiles =
      Flags & D3D12DDI_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE;
  const bool ToBuffer =
      Flags & D3D12DDI_TILE_COPY_FLAG_SWIZZLED_TILED_RESOURCE_TO_LINEAR_BUFFER;
  if (ToTiles == ToBuffer)
    return E_INVALIDARG;
  UINT64 Count = 0;
  HRESULT Result =
      walkRegion(*Tiled->Tiled, Start, &Size, [&](UINT64) { ++Count; });
  if (FAILED(Result))
    return Result;
  if (Count > std::numeric_limits<UINT64>::max() / TileBytes)
    return E_INVALIDARG;
  void *Data = nullptr;
  Result = range(Buffer, Offset, Count * TileBytes, Data);
  if (FAILED(Result) || !Count)
    return Result;
  // Tile memory and the buffer exchange whole tiles in their stored layout.
  synchronizeTiled();
  auto *Linear = static_cast<unsigned char *>(Data);
  walkRegion(*Tiled->Tiled, Start, &Size, [&](UINT64 Index) {
    unsigned char *Tile = tileMemory(Tiled->Tiled->Tiles[Index]);
    if (ToBuffer) {
      if (Tile)
        std::memmove(Linear, Tile, TileBytes);
      else
        std::memset(Linear, 0, TileBytes);
    } else if (Tile)
      std::memmove(Tile, Linear, TileBytes);
    Linear += TileBytes;
  });
  // Reload every shadow; a tiled destination buffer's shadow flushes first.
  ++Owner->TiledEpoch;
  synchronizeTiled();
  return S_OK;
}

HRESULT validateWarpTileCopy(WarpDeviceState *Owner,
                             D3D12DDI_HRESOURCE Resource,
                             const D3D12DDI_TILED_RESOURCE_COORDINATE &Start,
                             const D3D12DDI_TILE_REGION_SIZE &Size,
                             D3D12DDI_HRESOURCE Buffer, UINT64 Offset,
                             UINT Flags) {
  if (!Owner)
    return E_INVALIDARG;
  const bool ToTiles =
      Flags & D3D12DDI_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE;
  const bool ToBuffer =
      Flags & D3D12DDI_TILE_COPY_FLAG_SWIZZLED_TILED_RESOURCE_TO_LINEAR_BUFFER;
  if (ToTiles == ToBuffer)
    return E_INVALIDARG;
  UINT64 Count = 0;
  HRESULT Result = E_INVALIDARG;
  AcquireSRWLockShared(&Owner->ResourceLock);
  if (const auto *Tiled = findResource(*Owner, Resource.pDrvPrivate);
      Tiled && Tiled->Tiled)
    Result = walkRegion(*Tiled->Tiled, Start, &Size, [&](UINT64) { ++Count; });
  ReleaseSRWLockShared(&Owner->ResourceLock);
  if (FAILED(Result) || !Count)
    return Result;
  if (Count > std::numeric_limits<UINT64>::max() / TileBytes)
    return E_INVALIDARG;
  void *Data = nullptr;
  return getWarpBufferRange(Owner, Buffer, Offset, Count * TileBytes, Data);
}
namespace {
/// The reserved resource a queue tile-mapping operation names.
TiledState *reservedTiles(WarpDeviceState &Owner, D3D12DDI_HRESOURCE Resource) {
  auto *State = findResource(Owner, Resource.pDrvPrivate);
  return State && State->Tiled && State->Tiled->Reserved ? State->Tiled.get()
                                                         : nullptr;
}

HeapState *tileHeap(const PageableAccess &Access, D3D12DDI_HHEAP Heap) {
  if (!Heap.pDrvPrivate || !Access.contains(Heap.pDrvPrivate, D3D12DDI_HT_HEAP))
    return nullptr;
  auto *State = static_cast<HeapState *>(Heap.pDrvPrivate);
  return State->Locked && State->Memory ? State : nullptr;
}
} // namespace

HRESULT createWarpTileMappingUpdate(
    WarpDeviceState *Owner, D3D12DDI_HRESOURCE Resource, UINT RegionCount,
    const D3D12DDI_TILED_RESOURCE_COORDINATE *Coordinates,
    const D3D12DDI_TILE_REGION_SIZE *Sizes, D3D12DDI_HHEAP Heap,
    UINT RangeCount, const D3D12DDI_TILE_RANGE_FLAGS *RangeFlags,
    const UINT *HeapOffsets, const UINT *RangeCounts,
    std::unique_ptr<WarpTileMappingOp> &Op) {
  if (!Owner || (RegionCount && !Coordinates))
    return E_INVALIDARG;
  PageableAccess Access(Owner);
  AcquireSRWLockShared(&Owner->ResourceLock);
  struct Unlock {
    SRWLOCK *Lock;
    ~Unlock() { ReleaseSRWLockShared(Lock); }
  } Guard{&Owner->ResourceLock};
  auto *Tiled = reservedTiles(*Owner, Resource);
  if (!Tiled)
    return E_INVALIDARG;
  UINT64 Tiles = 0;
  for (UINT I = 0; I < RegionCount; ++I) {
    HRESULT Result =
        walkRegion(*Tiled, Coordinates[I], Sizes ? &Sizes[I] : nullptr,
                   [&](UINT64) { ++Tiles; });
    if (FAILED(Result))
      return Result;
  }
  if (!RangeCounts && RangeCount > 1)
    return E_INVALIDARG;
  HeapState *Storage = tileHeap(Access, Heap);
  for (UINT I = 0; I < RangeCount; ++I) {
    UINT Flags = RangeFlags ? RangeFlags[I] : D3D12DDI_TILE_RANGE_FLAG_NONE;
    UINT64 Count = RangeCounts ? RangeCounts[I] : Tiles;
    UINT64 First = HeapOffsets ? HeapOffsets[I] : 0;
    if (Flags &
        ~UINT(D3D12DDI_TILE_RANGE_FLAG_NULL | D3D12DDI_TILE_RANGE_FLAG_SKIP |
              D3D12DDI_TILE_RANGE_FLAG_REUSE_SINGLE_TILE))
      return E_INVALIDARG;
    if (Flags & (D3D12DDI_TILE_RANGE_FLAG_NULL | D3D12DDI_TILE_RANGE_FLAG_SKIP))
      continue;
    UINT64 Span = (Flags & D3D12DDI_TILE_RANGE_FLAG_REUSE_SINGLE_TILE)
                      ? (Count ? 1 : 0)
                      : Count;
    if (Span && (!Storage || First + Span > Storage->ByteSize / TileBytes))
      return E_INVALIDARG;
  }
  UINT64 Bytes = sizeof(WarpTileMappingOp) +
                 UINT64(RegionCount) * (sizeof(*Coordinates) + sizeof(*Sizes)) +
                 UINT64(RangeCount) * 3 * sizeof(UINT);
  auto Next =
      std::unique_ptr<WarpTileMappingOp>(new (std::nothrow) WarpTileMappingOp);
  if (!Next)
    return E_OUTOFMEMORY;
  HRESULT Result = Next->Charge.reserve(Bytes);
  if (FAILED(Result))
    return Result;
  Next->Coordinates.reset(new (std::nothrow)
                              D3D12DDI_TILED_RESOURCE_COORDINATE[RegionCount]);
  if (Sizes)
    Next->Sizes.reset(new (std::nothrow)
                          D3D12DDI_TILE_REGION_SIZE[RegionCount]);
  Next->Ranges.reset(new (std::nothrow) UINT[UINT64(RangeCount) * 3]);
  if (!Next->Coordinates || (Sizes && !Next->Sizes) || !Next->Ranges)
    return E_OUTOFMEMORY;
  std::copy_n(Coordinates, RegionCount, Next->Coordinates.get());
  if (Sizes)
    std::copy_n(Sizes, RegionCount, Next->Sizes.get());
  for (UINT I = 0; I < RangeCount; ++I) {
    Next->Ranges[I * 3] = RangeFlags ? RangeFlags[I] : 0;
    Next->Ranges[I * 3 + 1] = HeapOffsets ? HeapOffsets[I] : 0;
    Next->Ranges[I * 3 + 2] =
        RangeCounts ? RangeCounts[I]
                    : static_cast<UINT>(std::min<UINT64>(
                          Tiles, std::numeric_limits<UINT>::max()));
  }
  Next->Resource = Resource;
  Next->Heap = Heap;
  Next->RegionCount = RegionCount;
  Next->RangeCount = RangeCount;
  Next->TileCount = Tiles;
  Next->HasSizes = Sizes != nullptr;
  Op = std::move(Next);
  return S_OK;
}

HRESULT createWarpTileMappingCopy(
    WarpDeviceState *Owner, D3D12DDI_HRESOURCE Destination,
    const D3D12DDI_TILED_RESOURCE_COORDINATE &DestinationStart,
    D3D12DDI_HRESOURCE Source,
    const D3D12DDI_TILED_RESOURCE_COORDINATE &SourceStart,
    const D3D12DDI_TILE_REGION_SIZE &Size,
    std::unique_ptr<WarpTileMappingOp> &Op) {
  if (!Owner)
    return E_INVALIDARG;
  AcquireSRWLockShared(&Owner->ResourceLock);
  struct Unlock {
    SRWLOCK *Lock;
    ~Unlock() { ReleaseSRWLockShared(Lock); }
  } Guard{&Owner->ResourceLock};
  auto *To = reservedTiles(*Owner, Destination);
  auto *From = reservedTiles(*Owner, Source);
  if (!To || !From)
    return E_INVALIDARG;
  UINT64 Tiles = 0, SourceTiles = 0;
  HRESULT Result =
      walkRegion(*To, DestinationStart, &Size, [&](UINT64) { ++Tiles; });
  if (SUCCEEDED(Result))
    Result =
        walkRegion(*From, SourceStart, &Size, [&](UINT64) { ++SourceTiles; });
  if (FAILED(Result))
    return Result;
  if (Tiles != SourceTiles)
    return E_INVALIDARG;
  auto Next =
      std::unique_ptr<WarpTileMappingOp>(new (std::nothrow) WarpTileMappingOp);
  if (!Next)
    return E_OUTOFMEMORY;
  Result = Next->Charge.reserve(sizeof(WarpTileMappingOp) +
                                2 * sizeof(DestinationStart) + sizeof(Size) +
                                Tiles * sizeof(std::pair<void *, UINT64>));
  if (FAILED(Result))
    return Result;
  Next->Coordinates.reset(new (std::nothrow)
                              D3D12DDI_TILED_RESOURCE_COORDINATE[2]);
  Next->Sizes.reset(new (std::nothrow) D3D12DDI_TILE_REGION_SIZE[1]);
  if (Tiles)
    Next->Scratch.reset(new (std::nothrow) std::pair<void *, UINT64>[Tiles]);
  if (!Next->Coordinates || !Next->Sizes || (Tiles && !Next->Scratch))
    return E_OUTOFMEMORY;
  Next->Coordinates[0] = DestinationStart;
  Next->Coordinates[1] = SourceStart;
  Next->Sizes[0] = Size;
  Next->Copy = true;
  Next->Resource = Destination;
  Next->Source = Source;
  Next->RegionCount = 1;
  Next->TileCount = Tiles;
  Next->HasSizes = true;
  Op = std::move(Next);
  return S_OK;
}

HRESULT applyWarpTileMapping(WarpDeviceState *Owner, WarpExecutionBatch &Batch,
                             WarpTileMappingOp &Op) {
  if (!Owner || Batch.Owner != Owner)
    return E_INVALIDARG;
  if (FAILED(Batch.status()))
    return Batch.status();
  PageableAccess Access(Owner);
  WarpBufferAccess Resources(Owner, &Batch);
  // Without the tiled lock no tiled resource remains to update.
  TiledState *To =
      Batch.TiledHeld ? reservedTiles(*Owner, Op.Resource) : nullptr;
  if (!To)
    return S_OK;
  ++Owner->TiledEpoch;
  if (Op.Copy) {
    TiledState *From = reservedTiles(*Owner, Op.Source);
    if (!From)
      return S_OK;
    UINT64 I = 0;
    walkRegion(*From, Op.Coordinates[1], &Op.Sizes[0], [&](UINT64 Index) {
      if (I < Op.TileCount)
        Op.Scratch[I++] = {From->Tiles[Index].Heap, From->Tiles[Index].Offset};
    });
    I = 0;
    walkRegion(*To, Op.Coordinates[0], &Op.Sizes[0], [&](UINT64 Index) {
      if (I < Op.TileCount) {
        To->Tiles[Index] = {static_cast<HeapState *>(Op.Scratch[I].first),
                            Op.Scratch[I].second};
        ++I;
      }
    });
    return S_OK;
  }
  HeapState *Storage = tileHeap(Access, Op.Heap);
  UINT Range = 0;
  UINT64 Within = 0;
  for (UINT Region = 0; Region < Op.RegionCount; ++Region)
    walkRegion(
        *To, Op.Coordinates[Region], Op.HasSizes ? &Op.Sizes[Region] : nullptr,
        [&](UINT64 Index) {
          while (Range < Op.RangeCount && Within >= Op.Ranges[Range * 3 + 2]) {
            ++Range;
            Within = 0;
          }
          if (Range >= Op.RangeCount)
            return;
          UINT Flags = Op.Ranges[Range * 3];
          UINT64 First = Op.Ranges[Range * 3 + 1];
          if (Flags & D3D12DDI_TILE_RANGE_FLAG_NULL)
            To->Tiles[Index] = {};
          else if (!(Flags & D3D12DDI_TILE_RANGE_FLAG_SKIP)) {
            UINT64 Tile = (Flags & D3D12DDI_TILE_RANGE_FLAG_REUSE_SINGLE_TILE)
                              ? First
                              : First + Within;
            To->Tiles[Index] =
                Storage ? TileRef{Storage, Tile * TileBytes} : TileRef{};
          }
          ++Within;
        });
  return S_OK;
}
#endif

HRESULT getWarpBufferRange(WarpDeviceState *Owner, D3D12DDI_HRESOURCE Resource,
                           UINT64 Offset, UINT64 Size, void *&Data,
                           bool UnorderedAccess) {
  WarpBufferAccess Access(Owner);
  return Access.range(Resource, Offset, Size, Data, UnorderedAccess);
}

HRESULT getWarpBufferAddress(WarpDeviceState *Owner, UINT64 Address,
                             void *&Data, UINT64 &Size, bool UnorderedAccess) {
  WarpBufferAccess Access(Owner);
  return Access.address(Address, Data, Size, UnorderedAccess);
}

HRESULT getWarpPresentAllocation(WarpDeviceState *Owner,
                                 D3D12DDI_HRESOURCE Resource, UINT Subresource,
                                 D3DKMT_HANDLE &Allocation) {
  Allocation = 0;
  bool Presentable = false;
  if (!queryResource(Owner, Resource.pDrvPrivate,
                     [&](const ResourceState &State) {
                       const auto &Desc = State.Desc;
                       auto *Heap = ownerHeap(State);
                       bool Tiled = false;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
                       Tiled = State.Tiled != nullptr;
#endif
                       Presentable =
                           Desc.ResourceType == D3D12DDI_RT_TEXTURE2D &&
                           !Tiled && Desc.SampleDesc.Count == 1 &&
                           Subresource < subresourceCount(Desc) && Heap &&
                           Heap->Allocation && !State.Offset;
                       if (Presentable)
                         Allocation = Heap->Allocation;
                     }) ||
      !Presentable)
    return E_INVALIDARG;
  return S_OK;
}

// Translate a 0109 resource description to the legacy one the resource code
// keeps, and its castable formats to a set. The runtime has validated the
// castable list against the relaxed casting rules. Creation at a chosen
// virtual address is not implemented, and no cap advertises it. Sampler
// feedback maps keep their mip region in the sample quality; the runtime has
// validated it.
HRESULT legacyResource(const D3D12DDIARG_CREATERESOURCE_0109 &Args,
                       D3D12DDIARG_CREATERESOURCE_0003 &Desc,
                       WarpCastableFormats &Castable) {
  if (Args.CreateAtVirtualAddress)
    return E_NOTIMPL;
  Castable = {};
  if (Args.NumCastableFormats && !Args.pCastableFormats)
    return E_INVALIDARG;
  for (UINT I = 0; I < Args.NumCastableFormats; ++I) {
    UINT Format = Args.pCastableFormats[I];
    if (Format == DXGI_FORMAT_UNKNOWN || Format >= 256)
      return E_INVALIDARG;
    Castable[Format / 64] |= UINT64(1) << (Format % 64);
  }
  const auto &Region = Args.SamplerFeedbackMipRegion;
  bool Feedback = isWarpFeedbackFormat(Args.Format);
  if (Feedback != (Region.Width || Region.Height || Region.Depth) ||
      (Feedback && (!Region.Width || !Region.Height || Region.Width > 0xffff ||
                    Region.Height > 0xffff)))
    return E_INVALIDARG;
  Desc = {Args.ReuseBufferGPUVA,
          Args.ResourceType,
          Args.Width,
          Args.Height,
          Args.DepthOrArraySize,
          Args.MipLevels,
          Args.Format,
          Args.SampleDesc,
          Args.Layout,
          Args.Flags,
          UnknownResourceState,
          Args.pRowMajorLayout};
  if (Feedback)
    Desc.SampleDesc.Quality = warpFeedbackQuality(Region.Width, Region.Height);
  return layoutState(Args.InitialBarrierLayout, Desc.InitialResourceState);
}

D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY calcPrivateSizes0109(
    D3D12DDI_HDEVICE Device, const D3D12DDIARG_CREATEHEAP_0001 *Heap,
    const D3D12DDIARG_CREATERESOURCE_0109 *Resource,
    D3D12DDI_HPROTECTEDRESOURCESESSION_0030 Protected) {
  D3D12DDIARG_CREATERESOURCE_0003 Desc{};
  WarpCastableFormats Castable{};
  if (Resource) {
    HRESULT Result = legacyResource(*Resource, Desc, Castable);
    if (FAILED(Result)) {
      reportError(deviceState(Device), Result);
      return {};
    }
  }
  PendingCastableScope Scope(Castable);
  return calcPrivateSizes(Device, Heap, Resource ? &Desc : nullptr, Protected);
}

HRESULT APIENTRY createHeapAndResource0109(
    D3D12DDI_HDEVICE Device, const D3D12DDIARG_CREATEHEAP_0001 *HeapArgs,
    D3D12DDI_HHEAP Heap, D3D12DDI_HRTRESOURCE RTResource,
    const D3D12DDIARG_CREATERESOURCE_0109 *ResourceArgs,
    const D3D12DDI_CLEAR_VALUES *ClearValues,
    D3D12DDI_HPROTECTEDRESOURCESESSION_0030 Protected,
    D3D12DDI_HRESOURCE Resource) {
  D3D12DDIARG_CREATERESOURCE_0003 Desc{};
  WarpCastableFormats Castable{};
  if (ResourceArgs)
    if (HRESULT Result = legacyResource(*ResourceArgs, Desc, Castable);
        FAILED(Result))
      return Result;
  PendingCastableScope Scope(Castable);
  return createHeapAndResource(Device, HeapArgs, Heap, RTResource,
                               ResourceArgs ? &Desc : nullptr, ClearValues,
                               Protected, Resource);
}

void APIENTRY checkAllocationInfo0109(
    D3D12DDI_HDEVICE Device, const D3D12DDIARG_CREATERESOURCE_0109 *Args,
    D3D12DDI_RESOURCE_OPTIMIZATION_FLAGS Flags, UINT32 Alignment,
    UINT VisibleNodeMask, D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *Info) {
  D3D12DDIARG_CREATERESOURCE_0003 Desc{};
  WarpCastableFormats Castable{};
  if (Args)
    if (HRESULT Result = legacyResource(*Args, Desc, Castable);
        FAILED(Result)) {
      reportError(deviceState(Device), Result);
      return;
    }
  PendingCastableScope Scope(Castable);
  checkAllocationInfo(Device, Args ? &Desc : nullptr, Flags, Alignment,
                      VisibleNodeMask, Info);
}

// The 0003 entries take caller states only; the internal unknown state is
// reachable solely through the 0109 layout adapters above.
bool callerUnknownState(const D3D12DDIARG_CREATERESOURCE_0003 *Args) {
  return Args && Args->InitialResourceState == UnknownResourceState;
}

D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY calcPrivateSizes0003(
    D3D12DDI_HDEVICE Device, const D3D12DDIARG_CREATEHEAP_0001 *Heap,
    const D3D12DDIARG_CREATERESOURCE_0003 *Resource,
    D3D12DDI_HPROTECTEDRESOURCESESSION_0030 Protected) {
  if (callerUnknownState(Resource)) {
    reportError(deviceState(Device), E_INVALIDARG);
    return {};
  }
  return calcPrivateSizes(Device, Heap, Resource, Protected);
}

HRESULT APIENTRY createHeapAndResource0003(
    D3D12DDI_HDEVICE Device, const D3D12DDIARG_CREATEHEAP_0001 *HeapArgs,
    D3D12DDI_HHEAP Heap, D3D12DDI_HRTRESOURCE RTResource,
    const D3D12DDIARG_CREATERESOURCE_0003 *ResourceArgs,
    const D3D12DDI_CLEAR_VALUES *ClearValues,
    D3D12DDI_HPROTECTEDRESOURCESESSION_0030 Protected,
    D3D12DDI_HRESOURCE Resource) {
  if (callerUnknownState(ResourceArgs))
    return E_INVALIDARG;
  return createHeapAndResource(Device, HeapArgs, Heap, RTResource, ResourceArgs,
                               ClearValues, Protected, Resource);
}

void APIENTRY checkAllocationInfo0003(
    D3D12DDI_HDEVICE Device, const D3D12DDIARG_CREATERESOURCE_0003 *Args,
    D3D12DDI_RESOURCE_OPTIMIZATION_FLAGS Flags, UINT32 Alignment,
    UINT VisibleNodeMask, D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *Info) {
  if (callerUnknownState(Args)) {
    reportError(deviceState(Device), E_INVALIDARG);
    return;
  }
  checkAllocationInfo(Device, Args, Flags, Alignment, VisibleNodeMask, Info);
}

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
// Like stock, every mip owns whole tiles, so no mips are packed.
static void APIENTRY getMipPacking(D3D12DDI_HDEVICE Device,
                                   D3D12DDI_HRESOURCE Resource,
                                   UINT *PackedMips, UINT *PackedTiles) {
  auto *Owner = deviceState(Device);
  if (!PackedMips || !PackedTiles ||
      !queryResource(Owner, Resource.pDrvPrivate,
                     [](const ResourceState &) {})) {
    reportError(Owner, E_INVALIDARG);
    return;
  }
  *PackedMips = 0;
  *PackedTiles = 0;
}
#endif

template <typename Funcs> void populateCommonHeapDDIs(Funcs &Table) {
  Table.pfnDestroyHeapAndResource = destroyHeapAndResource;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  Table.pfnGetMipPacking = getMipPacking;
#endif
  Table.pfnCalcPrivateOpenedHeapAndResourceSizes = calcPrivateOpenedSizes;
  Table.pfnOpenHeapAndResource = openHeapAndResource;
  Table.pfnMapHeap = mapHeap;
  Table.pfnUnmapHeap = unmapHeap;
  Table.pfnCheckExistingResourceAllocationInfo = checkExistingAllocationInfo;
  Table.pfnCheckResourceVirtualAddress = checkVirtualAddress;
  Table.pfnCheckResourceAllocationHandle = checkAllocationHandle;
  Table.pfnCheckSubresourceInfo = checkSubresourceInfo;
  Table.pfnGetDebugAllocationInfo = getDebugAllocationInfo;
  Table.pfnMakeResident = makeResident;
  Table.pfnEvict = evict;
}

void populateWarpHeapDDIs(D3D12DDI_DEVICE_FUNCS_CORE_0109 &Table) {
  populateCommonHeapDDIs(Table);
  Table.pfnCalcPrivateHeapAndResourceSizes = calcPrivateSizes0109;
  Table.pfnCreateHeapAndResource = createHeapAndResource0109;
  Table.pfnCheckResourceAllocationInfo = checkAllocationInfo0109;
}

void populateWarpHeapDDIs(D3D12DDI_DEVICE_FUNCS_CORE_0072 &Table) {
  populateCommonHeapDDIs(Table);
  Table.pfnCalcPrivateHeapAndResourceSizes = calcPrivateSizes0003;
  Table.pfnCreateHeapAndResource = createHeapAndResource0003;
  Table.pfnCheckResourceAllocationInfo = checkAllocationInfo0003;
}
} // namespace probe
} // namespace feme

extern "C" __declspec(dllexport) void APIENTRY
FeMeWarpGetApplicationHeapAudit(feme::probe::WarpApplicationHeapAudit *Audit) {
  if (!Audit) {
    OutputDebugStringA("FeMe WARP heap audit requires an output pointer.\n");
    return;
  }
  *Audit = {
      feme::probe::AppCreated.load(),      feme::probe::AppDestroyed.load(),
      feme::probe::AppMaps.load(),         feme::probe::AppUnmaps.load(),
      feme::probe::AppMakeResident.load(), feme::probe::AppEvict.load(),
      feme::probe::HasRTPagingQueue.load()};
}
