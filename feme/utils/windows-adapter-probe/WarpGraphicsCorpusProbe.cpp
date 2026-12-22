//===- WarpGraphicsCorpusProbe.cpp - Graphics caps and rendering corpus ---===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Cross-driver comparisons, shared by the owned and stock WARP probes:
//
//  - graphics-caps dumps every graphics CheckFeatureSupport answer (the
//    graphics fields of D3D12_OPTIONS through OPTIONS21, format support and
//    multisample quality levels for every format) and compares it with the
//    table captured from stock WARP. The owned driver's deferred answers
//    are listed with the value the owned driver must see instead and the
//    milestone that owns the deviation (W7).
//  - ddi-caps checks the public answers derived from the caps the runtime
//    asks a DDI 0110 driver for against a stock and an owned table, that the
//    reported sampler-heap limit and root signature 1.2 are honored, and for
//    the owned driver that it negotiated DDI 0110. Each owned deviation
//    names its owner, and an owner on an answer that matches stock fails.
//  - gap-report compares each driver's answers for the feature level 12_2
//    requirements with the checked-in W4 gap report (PREFIX is its path).
//    Setting FEME_GAP_REPORT_WRITE to a path writes the generated report.
//  - gap-report-w6 does the same for the W6 capabilities and rows with the
//    checked-in W6 gap report.
//  - corpus renders scenes that each combine several pipeline features and
//    compares a hash of every output with the hash captured from stock WARP.
//    A PREFIX ending in corpus-w4 selects the W4 scenes: mesh and
//    amplification, coarse shading, conservative rasterization, view
//    instancing, rasterizer-ordered views, depth bounds, null tiles, and
//    their combinations. A PREFIX ending in corpus-w6 selects the W6
//    scenes: display formats, enhanced barriers with layouts and relaxed
//    casting, and shader model 6.6 to 6.8 operations.
//    Setting FEME_GRAPHICS_CORPUS_DUMP to a directory also writes each
//    output there as raw bytes.
//
//===----------------------------------------------------------------------===//

#include <windows.h>
#include <winternl.h>

#include <d3d12.h>
#include <d3d12umddi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

using Microsoft::WRL::ComPtr;

bool isGraphicsCorpusMode(const wchar_t *Mode);
HRESULT exerciseGraphicsCorpus(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                               const wchar_t *Mode, const wchar_t *Prefix);

namespace {
HRESULT check(const char *What, HRESULT Result) {
  if (FAILED(Result))
    std::fprintf(stderr, "%s failed: 0x%08lx\n", What,
                 static_cast<unsigned long>(Result));
  return Result;
}

bool ownedDriver() {
  return GetModuleHandleW(L"feme_warp_runtime.dll") ||
         GetModuleHandleW(L"feme_warp_compiler.dll");
}

// A driver built with the preview DDI headers negotiates up to DDI 0122.
#ifdef FEME_WARP_PREVIEW_DDI_DRIVER
constexpr bool PreviewDDIDriver = true;
#else
constexpr bool PreviewDDIDriver = false;
#endif

//===----------------------------------------------------------------------===//
// graphics-caps
//===----------------------------------------------------------------------===//

struct CapValue {
  std::string Name;
  std::uint64_t Value;
};

template <typename T>
bool query(ID3D12Device *Device, D3D12_FEATURE Feature, T &Data) {
  Data = {};
  return SUCCEEDED(Device->CheckFeatureSupport(Feature, &Data, sizeof(T)));
}

// Unsupported queries read as this value.
constexpr std::uint64_t NoQuery = ~std::uint64_t(0);

std::vector<CapValue> optionCaps(ID3D12Device *Device) {
  std::vector<CapValue> Caps;
  auto Add = [&](bool Queried, const char *Name, std::uint64_t Value) {
    Caps.push_back({Name, Queried ? Value : NoQuery});
  };
#define CAP(Struct, Field) Add(Q, #Struct "." #Field, std::uint64_t(D.Field))
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS, D);
    CAP(OPTIONS, OutputMergerLogicOp);
    CAP(OPTIONS, DoublePrecisionFloatShaderOps);
    CAP(OPTIONS, MinPrecisionSupport);
    CAP(OPTIONS, PSSpecifiedStencilRefSupported);
    CAP(OPTIONS, ROVsSupported);
    CAP(OPTIONS, ConservativeRasterizationTier);
    CAP(OPTIONS, StandardSwizzle64KBSupported);
    CAP(OPTIONS, TiledResourcesTier);
    CAP(OPTIONS,
        VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS2 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS2, D);
    CAP(OPTIONS2, DepthBoundsTestSupported);
    CAP(OPTIONS2, ProgrammableSamplePositionsTier);
  }
  {
    // TotalLaneCount depends on the processor count; exerciseCaps checks it.
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS1, D);
    CAP(OPTIONS1, WaveOps);
    CAP(OPTIONS1, WaveLaneCountMin);
    CAP(OPTIONS1, WaveLaneCountMax);
    CAP(OPTIONS1, Int64ShaderOps);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS3 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS3, D);
    CAP(OPTIONS3, ViewInstancingTier);
    CAP(OPTIONS3, BarycentricsSupported);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS4 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS4, D);
    CAP(OPTIONS4, MSAA64KBAlignedTextureSupported);
    CAP(OPTIONS4, Native16BitShaderOpsSupported);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS5, D);
    CAP(OPTIONS5, RenderPassesTier);
    CAP(OPTIONS5, SRVOnlyTiledResourceTier3);
    CAP(OPTIONS5, RaytracingTier);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS6 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS6, D);
    CAP(OPTIONS6, AdditionalShadingRatesSupported);
    CAP(OPTIONS6, PerPrimitiveShadingRateSupportedWithViewportIndexing);
    CAP(OPTIONS6, VariableShadingRateTier);
    CAP(OPTIONS6, ShadingRateImageTileSize);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS7, D);
    CAP(OPTIONS7, MeshShaderTier);
    CAP(OPTIONS7, SamplerFeedbackTier);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS9 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS9, D);
    CAP(OPTIONS9, MeshShaderPipelineStatsSupported);
    CAP(OPTIONS9, MeshShaderSupportsFullRangeRenderTargetArrayIndex);
    CAP(OPTIONS9, DerivativesInMeshAndAmplificationShadersSupported);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS10 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS10, D);
    CAP(OPTIONS10, VariableRateShadingSumCombinerSupported);
    CAP(OPTIONS10, MeshShaderPerPrimitiveShadingRateSupported);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS12 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS12, D);
    CAP(OPTIONS12, MSPrimitivesPipelineStatisticIncludesCulledPrimitives);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS13 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS13, D);
    CAP(OPTIONS13, UnrestrictedVertexElementAlignmentSupported);
    CAP(OPTIONS13, InvertedViewportHeightFlipsYSupported);
    CAP(OPTIONS13, InvertedViewportDepthFlipsZSupported);
    CAP(OPTIONS13, AlphaBlendFactorSupported);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS14 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS14, D);
    CAP(OPTIONS14, WriteableMSAATexturesSupported);
    CAP(OPTIONS14, IndependentFrontAndBackStencilRefMaskSupported);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS15 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS15, D);
    CAP(OPTIONS15, TriangleFanSupported);
    CAP(OPTIONS15, DynamicIndexBufferStripCutSupported);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS16 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS16, D);
    CAP(OPTIONS16, DynamicDepthBiasSupported);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS18 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS18, D);
    CAP(OPTIONS18, RenderPassesValid);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS19 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS19, D);
    CAP(OPTIONS19, MismatchingOutputDimensionsSupported);
    CAP(OPTIONS19, SupportedSampleCountsWithNoOutputs);
    CAP(OPTIONS19, PointSamplingAddressesNeverRoundUp);
    CAP(OPTIONS19, RasterizerDesc2Supported);
    CAP(OPTIONS19, NarrowQuadrilateralLinesSupported);
    CAP(OPTIONS19, AnisoFilterWithPointMipSupported);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS21 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS21, D);
    CAP(OPTIONS21, ExecuteIndirectTier);
  }
#undef CAP
  return Caps;
}

constexpr UINT SampleCounts[] = {1, 2, 4, 8, 16};

struct FormatCaps {
  UINT Format;
  UINT Support1, Support2;
  UINT Levels[std::size(SampleCounts)];
};

bool operator==(const FormatCaps &A, const FormatCaps &B) {
  return A.Format == B.Format && A.Support1 == B.Support1 &&
         A.Support2 == B.Support2 &&
         std::equal(std::begin(A.Levels), std::end(A.Levels),
                    std::begin(B.Levels));
}

std::vector<FormatCaps> formatCaps(ID3D12Device *Device) {
  std::vector<FormatCaps> Formats;
  for (UINT Value = 1; Value <= DXGI_FORMAT_A4B4G4R4_UNORM; ++Value) {
    if (Value > DXGI_FORMAT_B4G4R4A4_UNORM &&
        Value < DXGI_FORMAT_SAMPLER_FEEDBACK_MIN_MIP_OPAQUE)
      continue;
    auto Format = static_cast<DXGI_FORMAT>(Value);
    FormatCaps Caps{Value};
    D3D12_FEATURE_DATA_FORMAT_SUPPORT Support{Format};
    if (SUCCEEDED(Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,
                                              &Support, sizeof(Support)))) {
      Caps.Support1 = Support.Support1;
      Caps.Support2 = Support.Support2;
    }
    for (size_t I = 0; I < std::size(SampleCounts); ++I) {
      D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS Levels{Format,
                                                           SampleCounts[I]};
      if (SUCCEEDED(Device->CheckFeatureSupport(
              D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &Levels,
              sizeof(Levels))))
        Caps.Levels[I] = Levels.NumQualityLevels;
    }
    Formats.push_back(Caps);
  }
  return Formats;
}

void printFormat(const char *Label, const FormatCaps &C) {
  std::printf("%s{%u, 0x%08x, 0x%08x, {%u, %u, %u, %u, %u}},\n", Label,
              C.Format, C.Support1, C.Support2, C.Levels[0], C.Levels[1],
              C.Levels[2], C.Levels[3], C.Levels[4]);
}

// Stock WARP's answers on the inbox runtime.
const CapValue StockOptions[] = {
#include "GraphicsCapsOptions.inc"
};
const FormatCaps StockFormats[] = {
#include "GraphicsCapsFormats.inc"
};

// The only milestone that may still own a deviation from stock after W5 and
// W6: W7 (feature level 12_x reporting, OPTIONS13 and the OPTIONS_0102 heap
// sizes).
const char *const DeviationOwners[] = {"W7"};

// Fails for a deviation without an allowed owner and for an owner left on an
// answer that matches stock.
HRESULT checkOwner(const std::string &Name, bool Deviates, const char *Owner) {
  bool Allowed = false;
  for (const char *O : DeviationOwners)
    Allowed |= Owner && std::strcmp(Owner, O) == 0;
  if (Deviates == Allowed)
    return S_OK;
  std::fprintf(stderr, "%s: %s\n", Name.c_str(),
               Deviates ? "deviation without an allowed owning milestone"
                        : "stale owner on an answer that matches stock");
  return E_FAIL;
}

// An answer the owned driver changes when it negotiates a preview DDI, as the
// preview stock does (W8). The installed stock twin is at DDI 0110, so the W4
// to W6 checks compare the DDI 0110 answer the preview answer extends.
struct PreviewCap {
  const char *Name;
  std::uint64_t Preview, DDI0110;
  const char *Row;
};
const PreviewCap PreviewCaps[] = {
    {"OPTIONS5.RaytracingTier", D3D12_RAYTRACING_TIER_1_2,
     D3D12_RAYTRACING_TIER_1_1, "W8 D3"},
    {"OPTIONS.TiledResourcesTier", D3D12_TILED_RESOURCES_TIER_4,
     D3D12_TILED_RESOURCES_TIER_3, "W8 A3"},
};

/// For the owned preview DDI driver, checks each preview answer in \p Caps and
/// replaces it with its DDI 0110 answer.
HRESULT readPreviewAs0110(std::vector<CapValue> &Caps) {
  HRESULT Result = S_OK;
  if constexpr (PreviewDDIDriver) {
    if (!ownedDriver())
      return S_OK;
    for (const PreviewCap &P : PreviewCaps)
      for (CapValue &C : Caps) {
        if (C.Name != P.Name)
          continue;
        if (C.Value != P.Preview) {
          std::fprintf(stderr,
                       "Preview answer %s: got 0x%llx, expected 0x%llx (%s)\n",
                       P.Name, static_cast<unsigned long long>(C.Value),
                       static_cast<unsigned long long>(P.Preview), P.Row);
          Result = E_FAIL;
        }
        C.Value = P.DDI0110;
      }
  } else {
    (void)Caps;
  }
  return Result;
}

// The owned driver's answers that differ from stock, each for a deferred
// reason, with the milestone that closes it.
struct OwnedOption {
  const char *Name;
  std::uint64_t Value;
  const char *Owner;
};
const OwnedOption OwnedOptions[] = {
    // DDI 0110 options FeMe answers as unsupported (OPTIONS_0091).
    {"OPTIONS13.UnrestrictedVertexElementAlignmentSupported", 0, "W7"},
    {"OPTIONS13.InvertedViewportHeightFlipsYSupported", 0, "W7"},
};
// Empty while every format answer matches stock.
const std::vector<FormatCaps> OwnedFormats = {
#include "GraphicsCapsOwnedFormats.inc"
};

HRESULT exerciseCaps(ID3D12Device *Device) {
  bool Owned = ownedDriver();
  HRESULT Result = S_OK;
  std::vector<CapValue> Options = optionCaps(Device);
  if (FAILED(readPreviewAs0110(Options)))
    Result = E_FAIL;
  UINT Deferred = 0;
  for (const CapValue &Got : Options) {
    const CapValue *Stock = nullptr;
    for (const CapValue &C : StockOptions)
      if (C.Name == Got.Name)
        Stock = &C;
    std::uint64_t Want = Stock ? Stock->Value : NoQuery - 1;
    for (const OwnedOption &O : OwnedOptions)
      if (Got.Name == O.Name) {
        if (FAILED(
                checkOwner(O.Name, !Stock || Stock->Value != O.Value, O.Owner)))
          Result = E_FAIL;
        if (Owned) {
          Want = O.Value;
          ++Deferred;
        }
      }
    if (!Stock || Got.Value != Want) {
      std::fprintf(stderr, "Option %s: got %lld, expected %lld\n",
                   Got.Name.c_str(), static_cast<long long>(Got.Value),
                   static_cast<long long>(Want));
      std::printf("    {\"%s\", %lluull},\n", Got.Name.c_str(),
                  static_cast<unsigned long long>(Got.Value));
      Result = E_FAIL;
    }
  }
  std::vector<FormatCaps> Formats = formatCaps(Device);
  for (const FormatCaps &Got : Formats) {
    const FormatCaps *Want = nullptr;
    for (const FormatCaps &C : StockFormats)
      if (C.Format == Got.Format)
        Want = &C;
    if (Owned)
      for (const FormatCaps &C : OwnedFormats)
        if (C.Format == Got.Format) {
          Want = &C;
          ++Deferred;
        }
    if (!Want || !(*Want == Got)) {
      if (Want)
        printFormat("Expected format ", *Want);
      printFormat("    ", Got);
      Result = E_FAIL;
    }
  }
  // Both drivers report four lanes per logical processor.
  D3D12_FEATURE_DATA_D3D12_OPTIONS1 Wave{};
  if (FAILED(Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &Wave,
                                         sizeof(Wave))) ||
      Wave.TotalLaneCount !=
          4 * GetActiveProcessorCount(ALL_PROCESSOR_GROUPS)) {
    std::fprintf(
        stderr, "Option OPTIONS1.TotalLaneCount: got %u, expected %u\n",
        Wave.TotalLaneCount, 4 * GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
    Result = E_FAIL;
  }
  if (FAILED(Result))
    return check("Graphics caps", Result);
  std::printf("Graphics caps: %zu options and %zu formats match stock WARP "
              "(%u deferred)\n",
              Options.size(), Formats.size(), Deferred);
  return S_OK;
}

//===----------------------------------------------------------------------===//
// ddi-caps
//===----------------------------------------------------------------------===//

// The public answers that come from the caps the runtime asks a DDI 0110
// driver for (OPTIONS_0090 through OPTIONS_0110, OPTIONS1_0103 and
// SHADER_MODEL_6_8_OPTIONS_0110), with stock WARP's answer and the owned
// driver's, which differs only for a feature it does not implement yet.
// Every deviation names the milestone that closes it (checkOwner).
struct DDICap {
  const char *Name;
  std::uint64_t Stock, Owned;
  const char *Owner = nullptr;
};
const DDICap DDICaps[] = {
    // FeMe stays at feature level 11_1, which rasterizer ordered views need,
    // until W7. It reports shader model 6.8 (W6 row E5) like stock, with the
    // DXR library targets (W5 row A2).
    {"FEATURE_LEVELS.MaxSupportedFeatureLevel", D3D_FEATURE_LEVEL_12_1,
     D3D_FEATURE_LEVEL_11_1, "W7"},
    {"SHADER_MODEL.HighestShaderModel", D3D_SHADER_MODEL_6_8,
     D3D_SHADER_MODEL_6_8},
    // OPTIONS_0054: DXR tier 1.1 (W5 row A1).
    {"OPTIONS5.RaytracingTier", D3D12_RAYTRACING_TIER_1_1,
     D3D12_RAYTRACING_TIER_1_1},
    // Shader model 6.6 64-bit atomics (W6 row C3) and mesh and amplification
    // derivatives (W6 row C7).
    {"OPTIONS9.AtomicInt64OnTypedResourceSupported", 1, 1},
    {"OPTIONS9.AtomicInt64OnGroupSharedSupported", 1, 1},
    {"OPTIONS9.DerivativesInMeshAndAmplificationShadersSupported", 1, 1},
    {"OPTIONS11.AtomicInt64OnDescriptorHeapResourceSupported", 1, 1},
    {"ROOT_SIGNATURE.HighestVersion", D3D_ROOT_SIGNATURE_VERSION_1_2,
     D3D_ROOT_SIGNATURE_VERSION_1_2},
    // Mesh and amplification shaders (W4 E rows), sampler feedback (W4 F
    // rows), enhanced barriers (W6 B rows) and work graphs tier 1.0 (W6 row E6)
    // match stock.
    {"OPTIONS7.MeshShaderTier", D3D12_MESH_SHADER_TIER_1,
     D3D12_MESH_SHADER_TIER_1},
    {"OPTIONS7.SamplerFeedbackTier", D3D12_SAMPLER_FEEDBACK_TIER_1_0,
     D3D12_SAMPLER_FEEDBACK_TIER_1_0},
    {"OPTIONS12.EnhancedBarriersSupported", 1, 1},
    {"OPTIONS21.WorkGraphsTier", D3D12_WORK_GRAPHS_TIER_1_0,
     D3D12_WORK_GRAPHS_TIER_1_0},
    // OPTIONS_0090: castable formats (W4 row G7). The runtime gates it on
    // enhanced barriers (W6 row B4).
    {"OPTIONS12.RelaxedFormatCastingSupported", 1, 1},
    // OPTIONS_0091 (W7).
    {"OPTIONS13.UnrestrictedBufferTextureCopyPitchSupported", 1, 0, "W7"},
    {"OPTIONS13.UnrestrictedVertexElementAlignmentSupported", 1, 0, "W7"},
    {"OPTIONS13.InvertedViewportHeightFlipsYSupported", 1, 0, "W7"},
    {"OPTIONS13.InvertedViewportDepthFlipsZSupported", 0, 0},
    {"OPTIONS13.AlphaBlendFactorSupported", 1, 1},
    // OPTIONS_0093: SM 6.7 advanced texture ops and writeable MSAA
    // textures (W6 rows D1 and D2).
    {"OPTIONS14.AdvancedTextureOpsSupported", 1, 1},
    {"OPTIONS14.WriteableMSAATexturesSupported", 1, 1},
    // Forced on by the runtime at DDI 0110; W4 rows A8 to A13 implement
    // them.
    {"OPTIONS14.IndependentFrontAndBackStencilRefMaskSupported", 1, 1},
    {"OPTIONS15.TriangleFanSupported", 1, 1},
    {"OPTIONS15.DynamicIndexBufferStripCutSupported", 1, 1},
    {"OPTIONS16.DynamicDepthBiasSupported", 1, 1},
    {"OPTIONS19.MismatchingOutputDimensionsSupported", 1, 1},
    {"OPTIONS19.PointSamplingAddressesNeverRoundUp", 1, 1},
    {"OPTIONS19.NarrowQuadrilateralLinesSupported", 1, 1},
    {"OPTIONS19.AnisoFilterWithPointMipSupported", 1, 1},
    {"OPTIONS17.NonNormalizedCoordinateSamplersSupported", 1, 1},
    // OPTIONS_0102: UAV-only rendering at every sample count. FeMe's
    // descriptor heaps stop at the runtime's minimums (W7, W2 row a7); stock
    // accepts 2^21 descriptors of each type.
    {"OPTIONS19.SupportedSampleCountsWithNoOutputs", 0x1f, 0x1f},
    {"OPTIONS19.MaxSamplerDescriptorHeapSize", 0x200000, 4000, "W7"},
    {"OPTIONS19.MaxSamplerDescriptorHeapSizeWithStaticSamplers", 0x200000, 4000,
     "W7"},
    {"OPTIONS19.MaxViewDescriptorHeapSize", 0x200000, 1000000, "W7"},
    // OPTIONS_0109: neither driver supports creation at a chosen address.
    {"OPTIONS20.RecreateAtTier", 0, 0},
    // OPTIONS_0110: DISPATCH_MESH and incrementing-constant indirect
    // arguments (W4 row E4).
    {"OPTIONS21.ExecuteIndirectTier", D3D12_EXECUTE_INDIRECT_TIER_1_1,
     D3D12_EXECUTE_INDIRECT_TIER_1_1},
    // SHADER_MODEL_6_8_OPTIONS_0110: SampleCmpGrad and SampleCmpBias (W6 row
    // E1) and SV_StartVertexLocation and SV_StartInstanceLocation (W6 row
    // E2).
    {"OPTIONS21.SampleCmpGradientAndBiasSupported", 1, 1},
    {"OPTIONS21.ExtendedCommandInfoSupported", 1, 1},
};

std::vector<CapValue> ddiCaps(ID3D12Device *Device) {
  std::vector<CapValue> Caps;
  auto Add = [&](bool Queried, const char *Name, std::uint64_t Value) {
    Caps.push_back({Name, Queried ? Value : NoQuery});
  };
#define CAP(Struct, Field) Add(Q, #Struct "." #Field, std::uint64_t(D.Field))
  {
    const D3D_FEATURE_LEVEL Levels[] = {
        D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_12_0,
        D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_2};
    D3D12_FEATURE_DATA_FEATURE_LEVELS D{UINT(std::size(Levels)), Levels};
    bool Q = SUCCEEDED(Device->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS,
                                                   &D, sizeof(D)));
    CAP(FEATURE_LEVELS, MaxSupportedFeatureLevel);
  }
  {
    D3D12_FEATURE_DATA_SHADER_MODEL D{D3D_HIGHEST_SHADER_MODEL};
    bool Q = SUCCEEDED(
        Device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &D, sizeof(D)));
    Add(Q, "SHADER_MODEL.HighestShaderModel", D.HighestShaderModel);
  }
  {
    D3D12_FEATURE_DATA_ROOT_SIGNATURE D{D3D_ROOT_SIGNATURE_VERSION_1_2};
    bool Q = SUCCEEDED(Device->CheckFeatureSupport(D3D12_FEATURE_ROOT_SIGNATURE,
                                                   &D, sizeof(D)));
    CAP(ROOT_SIGNATURE, HighestVersion);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS5, D);
    CAP(OPTIONS5, RaytracingTier);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS7, D);
    CAP(OPTIONS7, MeshShaderTier);
    CAP(OPTIONS7, SamplerFeedbackTier);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS9 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS9, D);
    CAP(OPTIONS9, AtomicInt64OnTypedResourceSupported);
    CAP(OPTIONS9, AtomicInt64OnGroupSharedSupported);
    CAP(OPTIONS9, DerivativesInMeshAndAmplificationShadersSupported);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS11 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS11, D);
    CAP(OPTIONS11, AtomicInt64OnDescriptorHeapResourceSupported);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS12 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS12, D);
    CAP(OPTIONS12, EnhancedBarriersSupported);
    CAP(OPTIONS12, RelaxedFormatCastingSupported);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS13 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS13, D);
    CAP(OPTIONS13, UnrestrictedBufferTextureCopyPitchSupported);
    CAP(OPTIONS13, UnrestrictedVertexElementAlignmentSupported);
    CAP(OPTIONS13, InvertedViewportHeightFlipsYSupported);
    CAP(OPTIONS13, InvertedViewportDepthFlipsZSupported);
    CAP(OPTIONS13, AlphaBlendFactorSupported);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS14 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS14, D);
    CAP(OPTIONS14, AdvancedTextureOpsSupported);
    CAP(OPTIONS14, WriteableMSAATexturesSupported);
    CAP(OPTIONS14, IndependentFrontAndBackStencilRefMaskSupported);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS15 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS15, D);
    CAP(OPTIONS15, TriangleFanSupported);
    CAP(OPTIONS15, DynamicIndexBufferStripCutSupported);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS16 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS16, D);
    CAP(OPTIONS16, DynamicDepthBiasSupported);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS17 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS17, D);
    CAP(OPTIONS17, NonNormalizedCoordinateSamplersSupported);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS19 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS19, D);
    CAP(OPTIONS19, MismatchingOutputDimensionsSupported);
    CAP(OPTIONS19, PointSamplingAddressesNeverRoundUp);
    CAP(OPTIONS19, NarrowQuadrilateralLinesSupported);
    CAP(OPTIONS19, AnisoFilterWithPointMipSupported);
    CAP(OPTIONS19, SupportedSampleCountsWithNoOutputs);
    CAP(OPTIONS19, MaxSamplerDescriptorHeapSize);
    CAP(OPTIONS19, MaxSamplerDescriptorHeapSizeWithStaticSamplers);
    CAP(OPTIONS19, MaxViewDescriptorHeapSize);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS20 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS20, D);
    CAP(OPTIONS20, RecreateAtTier);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS21 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS21, D);
    CAP(OPTIONS21, WorkGraphsTier);
    CAP(OPTIONS21, ExecuteIndirectTier);
    CAP(OPTIONS21, SampleCmpGradientAndBiasSupported);
    CAP(OPTIONS21, ExtendedCommandInfoSupported);
  }
#undef CAP
  return Caps;
}

// The owned driver's negotiated DDI version, from the bootstrap audit.
HRESULT checkNegotiatedVersion() {
  using CapacityFn = UINT32(APIENTRY *)();
  using AuditFn =
      void(APIENTRY *)(LONG *, LONG *, UINT32 *, LONG *, UINT *, UINT *, LONG *,
                       LONG *, LONG *, LONG *, LONG *);
  HMODULE Module = GetModuleHandleW(L"d3d10warp.dll");
  auto Capacity = Module ? reinterpret_cast<CapacityFn>(GetProcAddress(
                               Module, "FeMeBootstrapGetAuditCapacity"))
                         : nullptr;
  auto Audit = Module ? reinterpret_cast<AuditFn>(
                            GetProcAddress(Module, "FeMeBootstrapGetAudit"))
                      : nullptr;
  if (!Capacity || !Audit)
    return check("Find bootstrap audit", E_FAIL);
  UINT32 Size = Capacity();
  std::vector<LONG> Types(Size), Results(Size);
  std::vector<UINT32> Sizes(Size);
  LONG Count = 0, KT = 0, UM = 0, Allocate = 0, Deallocate = 0, SetError = 0;
  UINT Interface = 0, Version = 0;
  Audit(&Count, Types.data(), Sizes.data(), Results.data(), &Interface,
        &Version, &KT, &UM, &Allocate, &Deallocate, &SetError);
  std::uint64_t Negotiated =
      (std::uint64_t(Interface) << 32) | std::uint64_t(Version);
  std::printf("DDI caps: negotiated 0x%016llx\n",
              static_cast<unsigned long long>(Negotiated));
  HRESULT Result = S_OK;
  UINT Build = (Version >> 16) & 0xffff;
  bool Accepted =
      Negotiated == D3D12DDI_SUPPORTED_0110 ||
      (PreviewDDIDriver && Interface == UINT(D3D12DDI_SUPPORTED_0110 >> 32) &&
       Build > 110 && Build <= 122);
  if (!Accepted) {
    std::fprintf(stderr, "Negotiated DDI 0x%016llx, expected 0x%016llx\n",
                 static_cast<unsigned long long>(Negotiated),
                 static_cast<unsigned long long>(D3D12DDI_SUPPORTED_0110));
    Result = E_FAIL;
  }
  // Every cap the runtime asks a DDI 0110 driver for is answered. It asks for
  // SHADER_MODEL_6_8_OPTIONS_0110 only from a shader model 6.8 driver.
  constexpr D3D12DDICAPS_TYPE Required[] = {
      D3D12DDICAPS_TYPE_OPTIONS_0090,
      D3D12DDICAPS_TYPE_OPTIONS_0091,
      D3D12DDICAPS_TYPE_OPTIONS_0093,
      D3D12DDICAPS_TYPE_OPTIONS_0102,
      D3D12DDICAPS_TYPE_OPTIONS_0109,
      D3D12DDICAPS_TYPE_OPTIONS_0110,
      D3D12DDICAPS_TYPE_OPTIONS1_0103,
      D3D12DDICAPS_TYPE_SHADER_MODEL_6_8_OPTIONS_0110};
  UINT32 Logged = Count <= 0 ? 0 : std::min(UINT32(Count), Size);
  for (D3D12DDICAPS_TYPE Type : Required) {
    bool Answered = false;
    for (UINT32 I = 0; I < Logged; ++I)
      Answered |= Types[I] == LONG(Type) && SUCCEEDED(Results[I]);
    if (!Answered) {
      std::fprintf(stderr, "DDI cap type %d was not answered\n", int(Type));
      Result = E_FAIL;
    }
  }
  return Result;
}

// Sampler heaps are accepted up to the reported size and refused past it,
// and a version 1.2 root signature is accepted.
HRESULT checkDDILimits(ID3D12Device *Device, UINT MaxSamplers) {
  D3D12_DESCRIPTOR_HEAP_DESC Desc{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,
                                  MaxSamplers,
                                  D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  ComPtr<ID3D12DescriptorHeap> Heap;
  HRESULT Result =
      check("Create largest sampler heap",
            Device->CreateDescriptorHeap(&Desc, IID_PPV_ARGS(&Heap)));
  if (FAILED(Result))
    return Result;
  ++Desc.NumDescriptors;
  ComPtr<ID3D12DescriptorHeap> Oversized;
  if (SUCCEEDED(
          Device->CreateDescriptorHeap(&Desc, IID_PPV_ARGS(&Oversized)))) {
    std::fprintf(stderr, "A %u-descriptor sampler heap was accepted\n",
                 Desc.NumDescriptors);
    return E_FAIL;
  }

  D3D12_STATIC_SAMPLER_DESC1 Sampler{};
  Sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
  Sampler.AddressU = Sampler.AddressV = Sampler.AddressW =
      D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  Sampler.MaxLOD = D3D12_FLOAT32_MAX;
  Sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  D3D12_VERSIONED_ROOT_SIGNATURE_DESC Root{};
  Root.Version = D3D_ROOT_SIGNATURE_VERSION_1_2;
  Root.Desc_1_2.NumStaticSamplers = 1;
  Root.Desc_1_2.pStaticSamplers = &Sampler;
  ComPtr<ID3DBlob> Blob, Error;
  Result = check("Serialize 1.2 root",
                 D3D12SerializeVersionedRootSignature(&Root, &Blob, &Error));
  ComPtr<ID3D12RootSignature> Signature;
  if (SUCCEEDED(Result))
    Result = check("Create 1.2 root",
                   Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                               Blob->GetBufferSize(),
                                               IID_PPV_ARGS(&Signature)));
  if (SUCCEEDED(Result))
    Result = check("Device health", Device->GetDeviceRemovedReason());
  return Result;
}

HRESULT exerciseDDICaps(ID3D12Device *Device) {
  bool Owned = ownedDriver();
  HRESULT Result = S_OK;
  if (Owned)
    Result = checkNegotiatedVersion();
  UINT Deviations = 0;
  for (const DDICap &C : DDICaps) {
    if (FAILED(checkOwner(C.Name, C.Stock != C.Owned, C.Owner)))
      Result = E_FAIL;
    if (C.Stock != C.Owned) {
      std::printf("DDI caps: deviation %s stock 0x%llx owned 0x%llx (%s)\n",
                  C.Name, static_cast<unsigned long long>(C.Stock),
                  static_cast<unsigned long long>(C.Owned), C.Owner);
      ++Deviations;
    }
  }
  std::vector<CapValue> Caps = ddiCaps(Device);
  if (FAILED(readPreviewAs0110(Caps)))
    Result = E_FAIL;
  UINT MaxSamplers = 0;
  for (const CapValue &Got : Caps) {
    const DDICap *Want = nullptr;
    for (const DDICap &C : DDICaps)
      if (Got.Name == C.Name)
        Want = &C;
    std::uint64_t Expected =
        Want ? (Owned ? Want->Owned : Want->Stock) : NoQuery - 1;
    if (Got.Name == "OPTIONS19.MaxSamplerDescriptorHeapSize")
      MaxSamplers = UINT(Got.Value);
    if (Got.Value != Expected) {
      std::fprintf(stderr, "DDI cap %s: got 0x%llx, expected 0x%llx\n",
                   Got.Name.c_str(), static_cast<unsigned long long>(Got.Value),
                   static_cast<unsigned long long>(Expected));
      Result = E_FAIL;
    }
  }
  if (SUCCEEDED(Result))
    Result = checkDDILimits(Device, MaxSamplers);
  if (FAILED(Result))
    return check("DDI caps", Result);
  std::printf("DDI caps: %zu DDI 0110 answers match the %s table (%u owned "
              "deviations)\n",
              Caps.size(), Owned ? "owned" : "stock", Deviations);
  return S_OK;
}

//===----------------------------------------------------------------------===//
// gap-report
//===----------------------------------------------------------------------===//

// One feature level 12_2 requirement: the public answer, its minimum, the
// value each driver reports and, when FeMe falls short, the milestone that
// closes the gap. A requirement is met when the value reaches the minimum, or
// for a flag mask, when it holds every bit of the minimum.
struct GapRequirement {
  const char *Name;
  const char *Requirement;
  std::uint64_t Minimum;
  bool Mask;
  std::uint64_t Stock, Owned;
  const char *Row;
  const char *Deferral;
};

// The feature level 12_2 table from DirectX-Specs
// (d3d/D3D12_FeatureLevel12_2.md, "Capabilities"), plus the feature level
// 12_1 requirements 12_2 inherits that the 12_2 table does not restate. The
// required driver model (WDDM 2.0) is not a CheckFeatureSupport answer.
const GapRequirement GapRequirements[] = {
    {"FEATURE_LEVELS.MaxSupportedFeatureLevel", "12_2", D3D_FEATURE_LEVEL_12_2,
     false, D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_11_1, "H1", "W7"},
    {"SHADER_MODEL.HighestShaderModel", "6.5", D3D_SHADER_MODEL_6_5, false,
     D3D_SHADER_MODEL_6_8, D3D_SHADER_MODEL_6_8, "B1", nullptr},
    {"OPTIONS5.RaytracingTier", "1.1", D3D12_RAYTRACING_TIER_1_1, false,
     D3D12_RAYTRACING_TIER_1_1, D3D12_RAYTRACING_TIER_1_1, "H2", nullptr},
    {"OPTIONS6.VariableShadingRateTier", "Tier 2",
     D3D12_VARIABLE_SHADING_RATE_TIER_2, false,
     D3D12_VARIABLE_SHADING_RATE_TIER_1, D3D12_VARIABLE_SHADING_RATE_TIER_1,
     "C5", nullptr},
    {"OPTIONS7.MeshShaderTier", "Tier 1", D3D12_MESH_SHADER_TIER_1, false,
     D3D12_MESH_SHADER_TIER_1, D3D12_MESH_SHADER_TIER_1, "E1", nullptr},
    {"OPTIONS7.SamplerFeedbackTier", "Tier 0.9",
     D3D12_SAMPLER_FEEDBACK_TIER_0_9, false, D3D12_SAMPLER_FEEDBACK_TIER_1_0,
     D3D12_SAMPLER_FEEDBACK_TIER_1_0, "F5", nullptr},
    {"OPTIONS.ResourceBindingTier", "Tier 3", D3D12_RESOURCE_BINDING_TIER_3,
     false, D3D12_RESOURCE_BINDING_TIER_3, D3D12_RESOURCE_BINDING_TIER_3, "G1",
     nullptr},
    {"OPTIONS.TiledResourcesTier", "Tier 3", D3D12_TILED_RESOURCES_TIER_3,
     false, D3D12_TILED_RESOURCES_TIER_3, D3D12_TILED_RESOURCES_TIER_3, "D1",
     nullptr},
    {"OPTIONS.ConservativeRasterizationTier", "Tier 3",
     D3D12_CONSERVATIVE_RASTERIZATION_TIER_3, false,
     D3D12_CONSERVATIVE_RASTERIZATION_TIER_3,
     D3D12_CONSERVATIVE_RASTERIZATION_TIER_3, "C2", nullptr},
    {"ROOT_SIGNATURE.HighestVersion", "1.1", D3D_ROOT_SIGNATURE_VERSION_1_1,
     false, D3D_ROOT_SIGNATURE_VERSION_1_2, D3D_ROOT_SIGNATURE_VERSION_1_2,
     "G2", nullptr},
    {"OPTIONS2.DepthBoundsTestSupported", "TRUE", 1, false, 1, 1, "C1",
     nullptr},
    {"OPTIONS3.WriteBufferImmediateSupportFlags", "Direct, Compute, Bundle",
     D3D12_COMMAND_LIST_SUPPORT_FLAG_DIRECT |
         D3D12_COMMAND_LIST_SUPPORT_FLAG_BUNDLE |
         D3D12_COMMAND_LIST_SUPPORT_FLAG_COMPUTE,
     true, 0xf, 0xf, "G3", nullptr},
    {"GPU_VIRTUAL_ADDRESS_SUPPORT.MaxGPUVirtualAddressBitsPerResource",
     "40 (64-bit process)", 40, false, 32, 32, "G5", nullptr},
    {"GPU_VIRTUAL_ADDRESS_SUPPORT.MaxGPUVirtualAddressBitsPerProcess",
     "40 (64-bit process)", 40, false, 47, 47, "G5", nullptr},
    {"OPTIONS1.WaveOps", "TRUE", 1, false, 1, 1, "B7", nullptr},
    {"OPTIONS.OutputMergerLogicOp", "TRUE", 1, false, 1, 1, "G8", nullptr},
    {"OPTIONS."
     "VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulati"
     "on",
     "TRUE", 1, false, 1, 1, "G8", nullptr},
    {"OPTIONS3.CopyQueueTimestampQueriesSupported", "TRUE", 1, false, 1, 1,
     "G4", nullptr},
    {"OPTIONS3.CastingFullyTypedFormatSupported", "TRUE", 1, false, 1, 1, "G6",
     nullptr},
    {"OPTIONS8.UnalignedBlockTexturesSupported", "TRUE", 1, false, 1, 1, "G6",
     nullptr},
    {"OPTIONS1.Int64ShaderOps", "TRUE", 1, false, 1, 1, "B8", nullptr},
    // Inherited from feature level 12_1.
    {"OPTIONS.ROVsSupported", "TRUE (12_1)", 1, false, 1, 1, "C3", nullptr},
    {"OPTIONS.TypedUAVLoadAdditionalFormats", "TRUE (12_0)", 1, false, 1, 1,
     "G6", nullptr},
};

// Every W4 acceptance-list row and its closing status.
struct GapRow {
  const char *Row;
  const char *Status;
};
const GapRow GapRows[] = {
    {"A1", "covered"},
    {"A2", "covered"},
    {"A3", "covered"},
    {"A4", "covered"},
    {"A5", "covered"},
    {"A6", "covered"},
    {"A7", "covered"},
    {"A8", "covered"},
    {"A9", "covered"},
    {"A10", "covered"},
    {"A11", "covered"},
    {"A12", "covered"},
    {"A13", "covered"},
    {"B1", "covered"},
    {"B2", "covered"},
    {"B3", "covered"},
    {"B4", "covered (W5)"},
    {"B5", "covered"},
    {"B6", "covered"},
    {"B7", "covered"},
    {"B8", "covered"},
    {"B9", "covered (W6)"},
    {"B10", "covered (W6)"},
    {"C1", "covered"},
    {"C2", "covered"},
    {"C3", "covered"},
    {"C4", "covered"},
    {"C5", "covered (tier 1); stock does not support tier 2"},
    {"D1", "covered"},
    {"D2", "covered"},
    {"D3", "covered"},
    {"D4", "covered"},
    {"D5", "covered"},
    {"D6", "covered"},
    {"D7", "covered"},
    {"D8", "covered"},
    {"D9", "covered"},
    {"E1", "covered"},
    {"E2", "covered"},
    {"E3", "covered"},
    {"E4", "covered"},
    {"E5", "covered"},
    {"E6", "covered"},
    {"E7", "stock does not support"},
    {"F1", "covered"},
    {"F2", "covered"},
    {"F3", "covered"},
    {"F4", "covered"},
    {"F5", "covered"},
    {"G1", "covered"},
    {"G2", "covered"},
    {"G3", "covered"},
    {"G4", "covered"},
    {"G5", "covered (32 bits); stock does not support 40"},
    {"G6", "covered"},
    {"G7", "covered"},
    {"G8", "covered"},
    {"G9", "covered"},
    {"G10", "deferred W7 (0102 heap sizes); enhanced barriers and work "
            "graphs covered (W6)"},
    {"H1", "deferred W7"},
    {"H2", "covered (W5)"},
    {"H3", "covered"},
    {"H4", "covered"},
};

std::vector<CapValue> gapCaps(ID3D12Device *Device) {
  std::vector<CapValue> Caps;
  auto Add = [&](bool Queried, const char *Name, std::uint64_t Value) {
    Caps.push_back({Name, Queried ? Value : NoQuery});
  };
#define CAP(Struct, Field) Add(Q, #Struct "." #Field, std::uint64_t(D.Field))
  {
    const D3D_FEATURE_LEVEL Levels[] = {
        D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_12_0,
        D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_2};
    D3D12_FEATURE_DATA_FEATURE_LEVELS D{UINT(std::size(Levels)), Levels};
    bool Q = SUCCEEDED(Device->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS,
                                                   &D, sizeof(D)));
    CAP(FEATURE_LEVELS, MaxSupportedFeatureLevel);
  }
  {
    D3D12_FEATURE_DATA_SHADER_MODEL D{D3D_HIGHEST_SHADER_MODEL};
    bool Q = SUCCEEDED(
        Device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &D, sizeof(D)));
    CAP(SHADER_MODEL, HighestShaderModel);
  }
  {
    D3D12_FEATURE_DATA_ROOT_SIGNATURE D{D3D_ROOT_SIGNATURE_VERSION_1_2};
    bool Q = SUCCEEDED(Device->CheckFeatureSupport(D3D12_FEATURE_ROOT_SIGNATURE,
                                                   &D, sizeof(D)));
    CAP(ROOT_SIGNATURE, HighestVersion);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS, D);
    CAP(OPTIONS, ResourceBindingTier);
    CAP(OPTIONS, TiledResourcesTier);
    CAP(OPTIONS, ConservativeRasterizationTier);
    CAP(OPTIONS, OutputMergerLogicOp);
    CAP(OPTIONS,
        VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation);
    CAP(OPTIONS, ROVsSupported);
    CAP(OPTIONS, TypedUAVLoadAdditionalFormats);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS1, D);
    CAP(OPTIONS1, WaveOps);
    CAP(OPTIONS1, Int64ShaderOps);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS2 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS2, D);
    CAP(OPTIONS2, DepthBoundsTestSupported);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS3 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS3, D);
    CAP(OPTIONS3, WriteBufferImmediateSupportFlags);
    CAP(OPTIONS3, CopyQueueTimestampQueriesSupported);
    CAP(OPTIONS3, CastingFullyTypedFormatSupported);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS5, D);
    CAP(OPTIONS5, RaytracingTier);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS6 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS6, D);
    CAP(OPTIONS6, VariableShadingRateTier);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS7, D);
    CAP(OPTIONS7, MeshShaderTier);
    CAP(OPTIONS7, SamplerFeedbackTier);
  }
  {
    D3D12_FEATURE_DATA_D3D12_OPTIONS8 D;
    bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS8, D);
    CAP(OPTIONS8, UnalignedBlockTexturesSupported);
  }
  {
    D3D12_FEATURE_DATA_GPU_VIRTUAL_ADDRESS_SUPPORT D;
    bool Q = query(Device, D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT, D);
    CAP(GPU_VIRTUAL_ADDRESS_SUPPORT, MaxGPUVirtualAddressBitsPerResource);
    CAP(GPU_VIRTUAL_ADDRESS_SUPPORT, MaxGPUVirtualAddressBitsPerProcess);
  }
#undef CAP
  return Caps;
}

bool meets(const GapRequirement &R, std::uint64_t Value) {
  return R.Mask ? (Value & R.Minimum) == R.Minimum : Value >= R.Minimum;
}

std::string gapStatus(const GapRequirement &R, std::uint64_t Owned,
                      std::uint64_t Stock) {
  if (meets(R, Owned))
    return "meets";
  if (R.Deferral)
    return std::string("deferred ") + R.Deferral;
  if (Owned == Stock)
    return "matches-stock-below-12_2";
  return "unexplained";
}

std::string hex(std::uint64_t Value) {
  char Text[32];
  std::snprintf(Text, sizeof(Text), "\"0x%llx\"",
                static_cast<unsigned long long>(Value));
  return Text;
}

/// The report for \p Owned and \p Stock values in GapRequirements order.
std::string gapReport(const std::vector<std::uint64_t> &Owned,
                      const std::vector<std::uint64_t> &Stock) {
  std::string Out =
      "{\n"
      "  \"schema\": \"feme-warp-w4-gap-report/1\",\n"
      "  \"generator\": \"warp-compiler-harness --graphics-pipeline "
      "gap-report; set FEME_GAP_REPORT_WRITE to a path to regenerate\",\n"
      "  \"requirementSource\": \"DirectX-Specs "
      "d3d/D3D12_FeatureLevel12_2.md Capabilities, plus the inherited "
      "feature level 12_1 requirements\",\n"
      "  \"stock\": \"installed d3d10warp.dll at DDI 0110\",\n"
      "  \"requirements\": [\n";
  for (size_t I = 0; I < std::size(GapRequirements); ++I) {
    const GapRequirement &R = GapRequirements[I];
    Out += "    {\"name\": \"" + std::string(R.Name) +
           "\", \"requirement\": \"" + R.Requirement +
           "\", \"minimum\": " + hex(R.Minimum) + ", \"comparison\": \"" +
           (R.Mask ? "all-bits" : "at-least") +
           "\", \"feme\": " + hex(Owned[I]) + ", \"stock\": " + hex(Stock[I]) +
           ", \"status\": \"" + gapStatus(R, Owned[I], Stock[I]) +
           "\", \"row\": \"" + R.Row + "\"}";
    Out += I + 1 < std::size(GapRequirements) ? ",\n" : "\n";
  }
  Out += "  ],\n  \"rows\": [\n";
  for (size_t I = 0; I < std::size(GapRows); ++I) {
    Out += "    {\"row\": \"" + std::string(GapRows[I].Row) +
           "\", \"status\": \"" + GapRows[I].Status + "\"}";
    Out += I + 1 < std::size(GapRows) ? ",\n" : "\n";
  }
  Out += "  ]\n}\n";
  return Out;
}

/// Writes \p Report to FEME_GAP_REPORT_WRITE when it is set, and compares it
/// with the checked-in JSON at \p Path.
HRESULT checkReport(const char *What, const std::string &Report,
                    const wchar_t *Path) {
  wchar_t Write[MAX_PATH];
  DWORD Length =
      GetEnvironmentVariableW(L"FEME_GAP_REPORT_WRITE", Write, MAX_PATH);
  if (Length && Length < MAX_PATH) {
    FILE *File = nullptr;
    if (_wfopen_s(&File, Write, L"wb") || !File)
      return check("Write gap report", E_FAIL);
    std::fwrite(Report.data(), 1, Report.size(), File);
    std::fclose(File);
    std::printf("%s written to %ls\n", What, Write);
  }
  std::string Checked;
  FILE *Input = nullptr;
  if (_wfopen_s(&Input, Path, L"rb") || !Input) {
    std::fprintf(stderr, "Open %ls failed\n", Path);
    return E_FAIL;
  }
  char Chunk[4096];
  size_t Read;
  while ((Read = std::fread(Chunk, 1, sizeof(Chunk), Input)) != 0)
    Checked.append(Chunk, Read);
  std::fclose(Input);
  Checked.erase(std::remove(Checked.begin(), Checked.end(), '\r'),
                Checked.end());
  if (Checked == Report)
    return S_OK;
  std::fprintf(stderr, "%s: %ls differs from the generated report:\n%s", What,
               Path, Report.c_str());
  return E_FAIL;
}

/// Checks each live answer against this driver's column, and the report the
/// columns generate against the checked-in JSON at \p Path.
HRESULT exerciseGapReport(ID3D12Device *Device, const wchar_t *Path) {
  bool Owned = ownedDriver();
  HRESULT Result = S_OK;
  std::vector<CapValue> Caps = gapCaps(Device);
  if (FAILED(readPreviewAs0110(Caps)))
    Result = E_FAIL;
  std::vector<std::uint64_t> OwnedValues, StockValues;
  for (const GapRequirement &R : GapRequirements) {
    const CapValue *Got = nullptr;
    for (const CapValue &C : Caps)
      if (C.Name == R.Name)
        Got = &C;
    std::uint64_t Want = Owned ? R.Owned : R.Stock;
    std::uint64_t Live = Got ? Got->Value : NoQuery;
    if (Live != Want) {
      std::fprintf(stderr, "Gap report %s: got 0x%llx, expected 0x%llx\n",
                   R.Name, static_cast<unsigned long long>(Live),
                   static_cast<unsigned long long>(Want));
      Result = E_FAIL;
    }
    OwnedValues.push_back(Owned ? Live : R.Owned);
    StockValues.push_back(Owned ? R.Stock : Live);
    std::string Status = gapStatus(R, R.Owned, R.Stock);
    if (Status == "unexplained") {
      std::fprintf(stderr, "Gap report %s: FeMe misses 12_2 with no reason\n",
                   R.Name);
      Result = E_FAIL;
    }
  }
  if (Caps.size() != std::size(GapRequirements)) {
    std::fprintf(stderr, "Gap report: %zu answers for %zu requirements\n",
                 Caps.size(), std::size(GapRequirements));
    Result = E_FAIL;
  }
  std::string Report = gapReport(OwnedValues, StockValues);
  if (FAILED(checkReport("Gap report", Report, Path)))
    Result = E_FAIL;
  if (FAILED(Result))
    return check("Gap report", Result);
  size_t Met = 0;
  for (size_t I = 0; I < std::size(GapRequirements); ++I)
    Met += meets(GapRequirements[I], OwnedValues[I]);
  std::printf("Gap report: %zu of %zu feature level 12_2 requirements met; "
              "%s answers match %ls\n",
              Met, std::size(GapRequirements), Owned ? "FeMe" : "stock", Path);
  return S_OK;
}
//===----------------------------------------------------------------------===//
// gap-report-w6
//===----------------------------------------------------------------------===//

// One capability a W6 row delivers, or a deviation from stock that remains
// after W6, with its row and, for a deviation, the owning milestone
// (checkOwner).
struct W6Cap {
  const char *Name;
  std::uint64_t Stock, Owned;
  const char *Row;
  const char *Owner;
};

const W6Cap W6Caps[] = {
    {"FORMAT_SUPPORT.R8G8B8A8_UNORM.Display", 1, 1, "A5", nullptr},
    {"FORMAT_SUPPORT.R8G8B8A8_UNORM_SRGB.Display", 1, 1, "A5", nullptr},
    {"FORMAT_SUPPORT.B8G8R8A8_UNORM.Display", 1, 1, "A5", nullptr},
    {"FORMAT_SUPPORT.B8G8R8A8_UNORM_SRGB.Display", 1, 1, "A5", nullptr},
    {"FORMAT_SUPPORT.R10G10B10A2_UNORM.Display", 1, 1, "A5", nullptr},
    {"FORMAT_SUPPORT.R16G16B16A16_FLOAT.Display", 1, 1, "A5", nullptr},
    {"OPTIONS12.EnhancedBarriersSupported", 1, 1, "B1", nullptr},
    {"OPTIONS12.RelaxedFormatCastingSupported", 1, 1, "B4", nullptr},
    {"OPTIONS9.AtomicInt64OnTypedResourceSupported", 1, 1, "C3", nullptr},
    {"OPTIONS9.AtomicInt64OnGroupSharedSupported", 1, 1, "C3", nullptr},
    {"OPTIONS11.AtomicInt64OnDescriptorHeapResourceSupported", 1, 1, "C3",
     nullptr},
    {"OPTIONS1.WaveLaneCountMin", 4, 4, "C6", nullptr},
    {"OPTIONS1.WaveLaneCountMax", 4, 4, "C6", nullptr},
    {"OPTIONS9.DerivativesInMeshAndAmplificationShadersSupported", 1, 1, "C7",
     nullptr},
    {"OPTIONS14.AdvancedTextureOpsSupported", 1, 1, "D1", nullptr},
    {"OPTIONS14.WriteableMSAATexturesSupported", 1, 1, "D2", nullptr},
    {"OPTIONS17.NonNormalizedCoordinateSamplersSupported", 1, 1, "D5", nullptr},
    {"OPTIONS21.SampleCmpGradientAndBiasSupported", 1, 1, "E1", nullptr},
    {"OPTIONS21.ExtendedCommandInfoSupported", 1, 1, "E2", nullptr},
    {"SHADER_MODEL.HighestShaderModel", D3D_SHADER_MODEL_6_8,
     D3D_SHADER_MODEL_6_8, "E5", nullptr},
    {"OPTIONS21.WorkGraphsTier", D3D12_WORK_GRAPHS_TIER_1_0,
     D3D12_WORK_GRAPHS_TIER_1_0, "E6", nullptr},
    // The deviations outside W6: feature level 12_x (W4 H1), and the
    // OPTIONS13 fields and 0102 heap sizes (W6-D3). DXR (W4 H2) matches stock
    // since W5.
    {"FEATURE_LEVELS.MaxSupportedFeatureLevel", D3D_FEATURE_LEVEL_12_1,
     D3D_FEATURE_LEVEL_11_1, "W4 H1", "W7"},
    {"OPTIONS5.RaytracingTier", D3D12_RAYTRACING_TIER_1_1,
     D3D12_RAYTRACING_TIER_1_1, "W4 H2", nullptr},
    {"OPTIONS13.UnrestrictedBufferTextureCopyPitchSupported", 1, 0, "W6-D3",
     "W7"},
    {"OPTIONS13.UnrestrictedVertexElementAlignmentSupported", 1, 0, "W6-D3",
     "W7"},
    {"OPTIONS13.InvertedViewportHeightFlipsYSupported", 1, 0, "W6-D3", "W7"},
    {"OPTIONS19.MaxSamplerDescriptorHeapSize", 0x200000, 4000, "W6-D3", "W7"},
    {"OPTIONS19.MaxSamplerDescriptorHeapSizeWithStaticSamplers", 0x200000, 4000,
     "W6-D3", "W7"},
    {"OPTIONS19.MaxViewDescriptorHeapSize", 0x200000, 1000000, "W6-D3", "W7"},
};

// Every W6 acceptance-list row and its closing status.
const GapRow W6Rows[] = {
    {"A1", "covered"}, {"A2", "covered"},
    {"A3", "covered"}, {"A4", "covered"},
    {"A5", "covered"}, {"A6", "covered"},
    {"B1", "covered"}, {"B2", "covered"},
    {"B3", "covered"}, {"B4", "covered"},
    {"B5", "covered"}, {"C1", "covered"},
    {"C2", "covered"}, {"C3", "covered"},
    {"C4", "covered"}, {"C5", "covered"},
    {"C6", "covered"}, {"C7", "covered"},
    {"C8", "covered"}, {"C9", "covered"},
    {"D1", "covered"}, {"D2", "covered"},
    {"D3", "covered"}, {"D4", "covered"},
    {"D5", "covered"}, {"D6", "covered"},
    {"E1", "covered"}, {"E2", "covered"},
    {"E3", "covered"}, {"E4", "covered"},
    {"E5", "covered"}, {"E6", "covered"},
    {"F1", "covered"}, {"F2", "covered"},
    {"F3", "covered"},
};

std::vector<CapValue> w6Caps(ID3D12Device *Device) {
  std::vector<CapValue> Caps = ddiCaps(Device);
  for (CapValue &C : gapCaps(Device))
    Caps.push_back(std::move(C));
  D3D12_FEATURE_DATA_D3D12_OPTIONS1 Wave;
  bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS1, Wave);
  Caps.push_back({"OPTIONS1.WaveLaneCountMin",
                  Q ? std::uint64_t(Wave.WaveLaneCountMin) : NoQuery});
  Caps.push_back({"OPTIONS1.WaveLaneCountMax",
                  Q ? std::uint64_t(Wave.WaveLaneCountMax) : NoQuery});
  const std::pair<DXGI_FORMAT, const char *> DisplayFormats[] = {
      {DXGI_FORMAT_R8G8B8A8_UNORM, "R8G8B8A8_UNORM"},
      {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, "R8G8B8A8_UNORM_SRGB"},
      {DXGI_FORMAT_B8G8R8A8_UNORM, "B8G8R8A8_UNORM"},
      {DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, "B8G8R8A8_UNORM_SRGB"},
      {DXGI_FORMAT_R10G10B10A2_UNORM, "R10G10B10A2_UNORM"},
      {DXGI_FORMAT_R16G16B16A16_FLOAT, "R16G16B16A16_FLOAT"}};
  for (const auto &[Format, Name] : DisplayFormats) {
    D3D12_FEATURE_DATA_FORMAT_SUPPORT Support{Format};
    bool Supported = SUCCEEDED(Device->CheckFeatureSupport(
        D3D12_FEATURE_FORMAT_SUPPORT, &Support, sizeof(Support)));
    std::uint64_t Display =
        (Support.Support1 & D3D12_FORMAT_SUPPORT1_DISPLAY) != 0;
    Caps.push_back({std::string("FORMAT_SUPPORT.") + Name + ".Display",
                    Supported ? Display : NoQuery});
  }
  return Caps;
}

std::string w6Status(const W6Cap &C) {
  if (C.Owned == C.Stock)
    return C.Owner ? "stale" : "matches-stock";
  return C.Owner ? std::string("deferred ") + C.Owner : "unexplained";
}

std::string w6Report() {
  std::string Out =
      "{\n"
      "  \"schema\": \"feme-warp-w6-gap-report/1\",\n"
      "  \"generator\": \"warp-compiler-harness --graphics-pipeline "
      "gap-report-w6; set FEME_GAP_REPORT_WRITE to a path to regenerate\",\n"
      "  \"stock\": \"installed d3d10warp.dll at DDI 0110\",\n"
      "  \"capabilities\": [\n";
  for (size_t I = 0; I < std::size(W6Caps); ++I) {
    const W6Cap &C = W6Caps[I];
    Out += "    {\"name\": \"" + std::string(C.Name) +
           "\", \"feme\": " + hex(C.Owned) + ", \"stock\": " + hex(C.Stock) +
           ", \"status\": \"" + w6Status(C) + "\", \"row\": \"" + C.Row + "\"}";
    Out += I + 1 < std::size(W6Caps) ? ",\n" : "\n";
  }
  Out += "  ],\n  \"rows\": [\n";
  for (size_t I = 0; I < std::size(W6Rows); ++I) {
    Out += "    {\"row\": \"" + std::string(W6Rows[I].Row) +
           "\", \"status\": \"" + W6Rows[I].Status + "\"}";
    Out += I + 1 < std::size(W6Rows) ? ",\n" : "\n";
  }
  Out += "  ]\n}\n";
  return Out;
}

/// Checks each live answer against this driver's column, that each deviation
/// has an allowed owner and every row is covered, and the report
/// against the checked-in JSON at \p Path.
HRESULT exerciseW6GapReport(ID3D12Device *Device, const wchar_t *Path) {
  bool Owned = ownedDriver();
  HRESULT Result = S_OK;
  std::vector<CapValue> Caps = w6Caps(Device);
  if (FAILED(readPreviewAs0110(Caps)))
    Result = E_FAIL;
  size_t Deviations = 0;
  for (const W6Cap &C : W6Caps) {
    const CapValue *Got = nullptr;
    for (const CapValue &V : Caps)
      if (!Got && V.Name == C.Name)
        Got = &V;
    std::uint64_t Want = Owned ? C.Owned : C.Stock;
    std::uint64_t Live = Got ? Got->Value : NoQuery;
    if (Live != Want) {
      std::fprintf(stderr, "W6 gap report %s: got 0x%llx, expected 0x%llx\n",
                   C.Name, static_cast<unsigned long long>(Live),
                   static_cast<unsigned long long>(Want));
      Result = E_FAIL;
    }
    if (FAILED(checkOwner(C.Name, C.Owned != C.Stock, C.Owner)))
      Result = E_FAIL;
    Deviations += C.Owned != C.Stock;
  }
  for (const GapRow &R : W6Rows)
    if (std::strcmp(R.Status, "covered") != 0) {
      std::fprintf(stderr, "W6 gap report: row %s is %s\n", R.Row, R.Status);
      Result = E_FAIL;
    }
  if (FAILED(checkReport("W6 gap report", w6Report(), Path)))
    Result = E_FAIL;
  if (FAILED(Result))
    return check("W6 gap report", Result);
  std::printf("W6 gap report: %zu capabilities, %zu owned deviations; %s "
              "answers match %ls\n",
              std::size(W6Caps), Deviations, Owned ? "FeMe" : "stock", Path);
  return S_OK;
}

//===----------------------------------------------------------------------===//
// gap-report-w5
//===----------------------------------------------------------------------===//

// The capabilities W5 delivers. Each must match stock: W5 leaves no owned
// deviation.
const W6Cap W5Caps[] = {
    {"OPTIONS5.RaytracingTier", D3D12_RAYTRACING_TIER_1_1,
     D3D12_RAYTRACING_TIER_1_1, "A1", nullptr},
    {"OPTIONS5.RenderPassesTier", D3D12_RENDER_PASS_TIER_0,
     D3D12_RENDER_PASS_TIER_0, "A1", nullptr},
    {"SHADER_MODEL.HighestShaderModel", D3D_SHADER_MODEL_6_8,
     D3D_SHADER_MODEL_6_8, "A2", nullptr},
};

// Every W5 acceptance-list row and its closing status.
const GapRow W5Rows[] = {
    {"A1", "covered"},  {"A2", "covered"},  {"A3", "covered"},
    {"A4", "covered"},  {"B1", "covered"},  {"B2", "covered"},
    {"B3", "covered"},  {"B4", "covered"},  {"B5", "covered"},
    {"B6", "covered"},  {"B7", "covered"},  {"B8", "covered"},
    {"B9", "covered"},  {"B10", "covered"}, {"B11", "covered"},
    {"B12", "covered"}, {"B13", "covered"}, {"B14", "covered"},
    {"C1", "covered"},  {"C2", "covered"},  {"C3", "covered"},
    {"C4", "covered"},  {"C5", "covered"},  {"C6", "covered"},
    {"C7", "covered"},  {"C8", "covered"},  {"C9", "covered"},
    {"C10", "covered"}, {"D1", "covered"},  {"D2", "covered"},
    {"D3", "covered"},  {"D4", "covered"},  {"E1", "covered"},
    {"E2", "covered"},  {"E3", "covered"},  {"E4", "covered"},
    {"E5", "covered"},  {"E6", "covered"},  {"E7", "covered"},
    {"E8", "covered"},  {"F1", "covered"},  {"F2", "covered"},
    {"F3", "covered"},  {"F4", "covered"},  {"F5", "covered"},
    {"F6", "covered"},  {"F7", "covered"},  {"G1", "covered"},
    {"G2", "covered"},  {"G3", "covered"},  {"H1", "covered"},
    {"H2", "covered"},  {"H3", "covered"},  {"H4", "covered"},
};

// Observable differences from stock that the W5 rows accept, with the row
// that records each. None is a capability answer.
const GapRow W5AcceptedDeviations[] = {
    {"B1", "prebuild sizes: FeMe aligns to 256 bytes and asks 256 bytes of "
           "update scratch; stock sizes are unaligned and its update scratch "
           "is 0 (W5-D2: sizes are the driver's own)"},
    {"B5", "stock bug: a BLAS updated into a different destination traces as "
           "empty on stock; FeMe traces the refitted geometry"},
    {"B7", "stock bug: an empty TLAS reports current and compacted sizes "
           "0xFFFFFFF0 (a 32-bit wrap) and serialized size 4294967336 (B9); "
           "FeMe reports its real size"},
    {"B8", "tools visualization size of the quad BLAS: FeMe 136, stock 192 "
           "(W5-D2)"},
    {"B13", "a null acceleration-structure SRV in a descriptor table removes "
            "the stock device when traced; FeMe traces nothing and keeps the "
            "device"},
    {"B13", "CopyDescriptors of an acceleration-structure SRV: FeMe requires "
            "the source in a CPU-only heap, as the API does; stock does not "
            "enforce it"},
    {"C7", "a collection that calls a function defined only in the importing "
           "pipeline: stock creates it, the runtime refuses the import with "
           "E_INVALIDARG; FeMe matches each answer"},
    {"F2", "candidate order is unspecified: with FORCE_NON_OPAQUE on two "
           "stacked quads stock proposes both, FeMe proposes the nearer and "
           "culls the farther behind the committed t"},
    {"G3", "a DispatchRays launch above 2^30 rays is invalid: stock's release "
           "runtime accepts a 2^31-ray launch, FeMe fails it and removes the "
           "device"},
    {"W5-D1", "opacity micromaps (tier 1.2) and shader execution reordering "
              "(SM 6.9) are excluded; the installed stock does not expose "
              "them"},
    {"W5-D2", "FeMe's own execution model, BVH layout, scratch use and "
              "serialized bytes; only sizes, round trips and observable "
              "results are compared"},
    {"W5-D4", "stock bug: a ray that starts on a non-planar triangle grid "
              "commits a hit at t near 0, below its TMin; FeMe reports no "
              "hit, and the corpus keeps its mirror flat"},
};

std::vector<CapValue> w5Caps(ID3D12Device *Device) {
  std::vector<CapValue> Caps;
  D3D12_FEATURE_DATA_D3D12_OPTIONS5 Options;
  bool Q = query(Device, D3D12_FEATURE_D3D12_OPTIONS5, Options);
  Caps.push_back({"OPTIONS5.RaytracingTier",
                  Q ? std::uint64_t(Options.RaytracingTier) : NoQuery});
  Caps.push_back({"OPTIONS5.RenderPassesTier",
                  Q ? std::uint64_t(Options.RenderPassesTier) : NoQuery});
  D3D12_FEATURE_DATA_SHADER_MODEL Model{D3D_HIGHEST_SHADER_MODEL};
  Q = SUCCEEDED(Device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &Model,
                                            sizeof(Model)));
  Caps.push_back({"SHADER_MODEL.HighestShaderModel",
                  Q ? std::uint64_t(Model.HighestShaderModel) : NoQuery});
  return Caps;
}

std::string w5Report() {
  std::string Out =
      "{\n"
      "  \"schema\": \"feme-warp-w5-gap-report/1\",\n"
      "  \"generator\": \"warp-compiler-harness --graphics-pipeline "
      "gap-report-w5; set FEME_GAP_REPORT_WRITE to a path to regenerate\",\n"
      "  \"stock\": \"installed d3d10warp.dll at DDI 0110\",\n"
      "  \"capabilities\": [\n";
  for (size_t I = 0; I < std::size(W5Caps); ++I) {
    const W6Cap &C = W5Caps[I];
    Out += "    {\"name\": \"" + std::string(C.Name) +
           "\", \"feme\": " + hex(C.Owned) + ", \"stock\": " + hex(C.Stock) +
           ", \"status\": \"" + w6Status(C) + "\", \"row\": \"" + C.Row + "\"}";
    Out += I + 1 < std::size(W5Caps) ? ",\n" : "\n";
  }
  Out += "  ],\n  \"rows\": [\n";
  for (size_t I = 0; I < std::size(W5Rows); ++I) {
    Out += "    {\"row\": \"" + std::string(W5Rows[I].Row) +
           "\", \"status\": \"" + W5Rows[I].Status + "\"}";
    Out += I + 1 < std::size(W5Rows) ? ",\n" : "\n";
  }
  Out += "  ],\n  \"acceptedDeviations\": [\n";
  for (size_t I = 0; I < std::size(W5AcceptedDeviations); ++I) {
    Out += "    {\"row\": \"" + std::string(W5AcceptedDeviations[I].Row) +
           "\", \"deviation\": \"" + W5AcceptedDeviations[I].Status + "\"}";
    Out += I + 1 < std::size(W5AcceptedDeviations) ? ",\n" : "\n";
  }
  Out += "  ]\n}\n";
  return Out;
}

/// Checks each live answer against this driver's column, that every W5
/// capability matches stock and every row is covered, and the report
/// against the checked-in JSON at \p Path.
HRESULT exerciseW5GapReport(ID3D12Device *Device, const wchar_t *Path) {
  bool Owned = ownedDriver();
  HRESULT Result = S_OK;
  std::vector<CapValue> Caps = w5Caps(Device);
  if (FAILED(readPreviewAs0110(Caps)))
    Result = E_FAIL;
  for (const W6Cap &C : W5Caps) {
    const CapValue *Got = nullptr;
    for (const CapValue &V : Caps)
      if (!Got && V.Name == C.Name)
        Got = &V;
    std::uint64_t Want = Owned ? C.Owned : C.Stock;
    std::uint64_t Live = Got ? Got->Value : NoQuery;
    if (Live != Want) {
      std::fprintf(stderr, "W5 gap report %s: got 0x%llx, expected 0x%llx\n",
                   C.Name, static_cast<unsigned long long>(Live),
                   static_cast<unsigned long long>(Want));
      Result = E_FAIL;
    }
    if (C.Owned != C.Stock || C.Owner) {
      std::fprintf(stderr, "W5 gap report %s: %s\n", C.Name,
                   w6Status(C).c_str());
      Result = E_FAIL;
    }
  }
  for (const GapRow &R : W5Rows)
    if (std::strcmp(R.Status, "covered") != 0) {
      std::fprintf(stderr, "W5 gap report: row %s is %s\n", R.Row, R.Status);
      Result = E_FAIL;
    }
  if (FAILED(checkReport("W5 gap report", w5Report(), Path)))
    Result = E_FAIL;
  if (FAILED(Result))
    return check("W5 gap report", Result);
  std::printf("W5 gap report: %zu capabilities match stock, %zu rows "
              "covered, %zu accepted deviations; %s answers match %ls\n",
              std::size(W5Caps), std::size(W5Rows),
              std::size(W5AcceptedDeviations), Owned ? "FeMe" : "stock", Path);
  return S_OK;
}

//===----------------------------------------------------------------------===//
// corpus
//===----------------------------------------------------------------------===//

constexpr UINT Size = 64;

enum : UINT { ConstantsParam, SceneParam, TableParam, UAVParam };

// The W6 root's heap layout: t0-t7 in slots 0 to 7, u0-u3 in slots 8 to 11,
// and the descriptors shaders index directly from slot 12.
enum : UINT { W6SRVs = 8, W6UAVs = 4, W6Indexed = 12, W6Descriptors = 24 };

struct Output {
  std::string Name;
  std::vector<std::uint8_t> Bytes;
};

struct Context {
  ID3D12Device *Device = nullptr;
  ID3D12CommandQueue *Queue = nullptr;
  std::wstring Prefix;
  // The W4 scenes' root adds a UAV table for u0.
  bool W4 = false;
  // The W6 scenes' root is version 1.1 with eight SRVs, four UAVs, a
  // comparison sampler and directly indexed descriptor heaps.
  bool W6 = false;
  ComPtr<ID3D12RootSignature> Root;
  std::deque<std::vector<unsigned char>> Blobs;

  HRESULT shader(const wchar_t *Entry, D3D12_SHADER_BYTECODE &Out) {
    std::wstring Path = Prefix + L"-" + Entry + L".dxil";
    FILE *Input = nullptr;
    if (_wfopen_s(&Input, Path.c_str(), L"rb") || !Input) {
      std::fprintf(stderr, "Open %ls failed\n", Path.c_str());
      return E_FAIL;
    }
    std::vector<unsigned char> Bytes;
    unsigned char Chunk[4096];
    size_t Read;
    while ((Read = std::fread(Chunk, 1, sizeof(Chunk), Input)) != 0)
      Bytes.insert(Bytes.end(), Chunk, Chunk + Read);
    std::fclose(Input);
    if (Bytes.empty())
      return check("Read shader", E_FAIL);
    Blobs.push_back(std::move(Bytes));
    Out = {Blobs.back().data(), Blobs.back().size()};
    return S_OK;
  }

  HRESULT init() {
    if (W6)
      return initW6();
    D3D12_DESCRIPTOR_RANGE Range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0};
    D3D12_DESCRIPTOR_RANGE UAVRange{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0,
                                    0};
    D3D12_ROOT_PARAMETER Params[4] = {};
    Params[ConstantsParam].ParameterType =
        D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    Params[ConstantsParam].Constants = {0, 0, 4};
    Params[SceneParam].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    Params[SceneParam].Descriptor = {1, 0};
    Params[TableParam].ParameterType =
        D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    Params[TableParam].DescriptorTable = {1, &Range};
    Params[UAVParam].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    Params[UAVParam].DescriptorTable = {1, &UAVRange};
    D3D12_STATIC_SAMPLER_DESC Sampler{};
    Sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    Sampler.AddressU = Sampler.AddressV = Sampler.AddressW =
        D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    Sampler.MaxLOD = D3D12_FLOAT32_MAX;
    Sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC Desc{
        W4 ? 4u : 3u, Params, 1, &Sampler,
        W4 ? D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
           : D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
                 D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT};
    ComPtr<ID3DBlob> Blob, Error;
    HRESULT Result =
        check("Serialize corpus root",
              D3D12SerializeRootSignature(&Desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                          &Blob, &Error));
    if (SUCCEEDED(Result))
      Result = check("Create corpus root",
                     Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                                 Blob->GetBufferSize(),
                                                 IID_PPV_ARGS(&Root)));
    return Result;
  }

  HRESULT initW6() {
    constexpr auto Volatile = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE |
                              D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
    D3D12_DESCRIPTOR_RANGE1 Range{
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV, W6SRVs, 0, 0, Volatile, 0};
    D3D12_DESCRIPTOR_RANGE1 UAVRange{
        D3D12_DESCRIPTOR_RANGE_TYPE_UAV, W6UAVs, 0, 0, Volatile, 0};
    D3D12_ROOT_PARAMETER1 Params[4] = {};
    Params[ConstantsParam].ParameterType =
        D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    Params[ConstantsParam].Constants = {0, 0, 4};
    Params[SceneParam].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    Params[SceneParam].Descriptor = {1, 0,
                                     D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    Params[TableParam].ParameterType =
        D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    Params[TableParam].DescriptorTable = {1, &Range};
    Params[UAVParam].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    Params[UAVParam].DescriptorTable = {1, &UAVRange};
    D3D12_STATIC_SAMPLER_DESC Samplers[2] = {};
    for (D3D12_STATIC_SAMPLER_DESC &S : Samplers) {
      S.MaxLOD = D3D12_FLOAT32_MAX;
      S.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    Samplers[0].Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    Samplers[0].AddressU = Samplers[0].AddressV = Samplers[0].AddressW =
        D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    Samplers[1].Filter = D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT;
    Samplers[1].AddressU = Samplers[1].AddressV = Samplers[1].AddressW =
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    Samplers[1].ComparisonFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    Samplers[1].ShaderRegister = 1;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC Desc{D3D_ROOT_SIGNATURE_VERSION_1_1};
    Desc.Desc_1_1 = {
        4, Params, 2, Samplers,
        D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
            D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
            D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED};
    ComPtr<ID3DBlob> Blob, Error;
    HRESULT Result =
        check("Serialize W6 corpus root",
              D3D12SerializeVersionedRootSignature(&Desc, &Blob, &Error));
    if (SUCCEEDED(Result))
      Result = check("Create W6 corpus root",
                     Device->CreateRootSignature(0, Blob->GetBufferPointer(),
                                                 Blob->GetBufferSize(),
                                                 IID_PPV_ARGS(&Root)));
    return Result;
  }

  HRESULT compute(const wchar_t *Entry, ComPtr<ID3D12PipelineState> &Out) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC Desc{Root.Get()};
    HRESULT Result = shader(Entry, Desc.CS);
    if (SUCCEEDED(Result))
      Result =
          check("Create corpus compute pipeline",
                Device->CreateComputePipelineState(&Desc, IID_PPV_ARGS(&Out)));
    return Result;
  }

  /// A one-target RGBA8 triangle pipeline without blending or depth.
  D3D12_GRAPHICS_PIPELINE_STATE_DESC baseDesc() {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc{};
    Desc.pRootSignature = Root.Get();
    for (auto &B : Desc.BlendState.RenderTarget) {
      B.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
      B.SrcBlend = B.SrcBlendAlpha = D3D12_BLEND_ONE;
      B.DestBlend = B.DestBlendAlpha = D3D12_BLEND_ZERO;
      B.BlendOp = B.BlendOpAlpha = D3D12_BLEND_OP_ADD;
      B.LogicOp = D3D12_LOGIC_OP_NOOP;
    }
    Desc.SampleMask = UINT_MAX;
    Desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    Desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    Desc.RasterizerState.DepthClipEnable = TRUE;
    Desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    Desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    Desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    Desc.NumRenderTargets = 1;
    Desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    Desc.SampleDesc.Count = 1;
    return Desc;
  }

  HRESULT pipeline(const D3D12_GRAPHICS_PIPELINE_STATE_DESC &Desc,
                   ComPtr<ID3D12PipelineState> &Out) {
    return check("Create corpus pipeline", Device->CreateGraphicsPipelineState(
                                               &Desc, IID_PPV_ARGS(&Out)));
  }

  /// \p Desc as a pipeline state stream, optionally with amplification and
  /// mesh shaders in place of the vertex stages, view instancing and the
  /// depth-bounds test.
  HRESULT pipeline(const D3D12_GRAPHICS_PIPELINE_STATE_DESC &Desc,
                   ComPtr<ID3D12PipelineState> &Out,
                   const D3D12_SHADER_BYTECODE *AS,
                   const D3D12_SHADER_BYTECODE *MS,
                   const D3D12_VIEW_INSTANCING_DESC *Views = nullptr,
                   bool DepthBounds = false) {
    Stream S;
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE,
          Desc.pRootSignature);
    if (AS)
      S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS, *AS);
    if (MS)
      S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, *MS);
    else
      S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, Desc.VS);
    if (Desc.PS.pShaderBytecode)
      S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, Desc.PS);
    if (Views)
      S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING, *Views);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, Desc.BlendState);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, Desc.SampleMask);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, Desc.RasterizerState);
    const D3D12_DEPTH_STENCIL_DESC &D = Desc.DepthStencilState;
    D3D12_DEPTH_STENCIL_DESC1 Depth{
        D.DepthEnable,   D.DepthWriteMask,  D.DepthFunc,
        D.StencilEnable, D.StencilReadMask, D.StencilWriteMask,
        D.FrontFace,     D.BackFace,        BOOL(DepthBounds)};
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1, Depth);
    if (!MS)
      S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT, Desc.InputLayout);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY,
          Desc.PrimitiveTopologyType);
    D3D12_RT_FORMAT_ARRAY Formats{};
    Formats.NumRenderTargets = Desc.NumRenderTargets;
    std::copy(std::begin(Desc.RTVFormats), std::end(Desc.RTVFormats),
              Formats.RTFormats);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, Formats);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT,
          Desc.DSVFormat);
    S.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, Desc.SampleDesc);
    ComPtr<ID3D12Device2> Device2;
    HRESULT Result = check("Query ID3D12Device2",
                           Device->QueryInterface(IID_PPV_ARGS(&Device2)));
    D3D12_PIPELINE_STATE_STREAM_DESC StreamDesc = S.desc();
    if (SUCCEEDED(Result))
      Result =
          check("Create corpus stream pipeline",
                Device2->CreatePipelineState(&StreamDesc, IID_PPV_ARGS(&Out)));
    return Result;
  }

private:
  // A pipeline state stream; each subobject is pointer aligned, like
  // CD3DX12_PIPELINE_STATE_STREAM_SUBOBJECT.
  class Stream {
  public:
    template <typename T>
    void add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, const T &Value) {
      size_t Start = Bytes.size();
      size_t Offset =
          (Start + sizeof(Type) + alignof(T) - 1) & ~(alignof(T) - 1);
      size_t End = (Offset + sizeof(T) + 7) & ~size_t(7);
      Bytes.resize(End);
      std::memcpy(Bytes.data() + Start, &Type, sizeof(Type));
      std::memcpy(Bytes.data() + Offset, &Value, sizeof(T));
    }
    D3D12_PIPELINE_STATE_STREAM_DESC desc() {
      Storage.assign((Bytes.size() + 7) / 8, 0);
      std::memcpy(Storage.data(), Bytes.data(), Bytes.size());
      return {Bytes.size(), Storage.data()};
    }

  private:
    std::vector<unsigned char> Bytes;
    std::vector<std::uint64_t> Storage;
  };
};

/// One direct command list with descriptor heaps, kept-alive resources and
/// readbacks that land in the scene's outputs on submit.
class Frame {
public:
  explicit Frame(Context &Ctx, std::vector<Output> &Outputs)
      : Ctx(Ctx), Outputs(Outputs) {}

  ID3D12GraphicsCommandList *operator->() const { return List.Get(); }
  ID3D12GraphicsCommandList *list() const { return List.Get(); }

  /// The list as a newer command list interface.
  template <typename T> HRESULT as(ComPtr<T> &Out) const {
    return check("Query command list interface",
                 List->QueryInterface(IID_PPV_ARGS(&Out)));
  }

  HRESULT begin() {
    ID3D12Device *Device = Ctx.Device;
    HRESULT Result =
        check("CreateCommandAllocator",
              Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                             IID_PPV_ARGS(&Allocator)));
    if (SUCCEEDED(Result))
      Result = check("CreateCommandList",
                     Device->CreateCommandList(
                         0, D3D12_COMMAND_LIST_TYPE_DIRECT, Allocator.Get(),
                         nullptr, IID_PPV_ARGS(&List)));
    D3D12_DESCRIPTOR_HEAP_DESC RTVDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 8};
    D3D12_DESCRIPTOR_HEAP_DESC DSVDesc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
    D3D12_DESCRIPTOR_HEAP_DESC SRVDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, Ctx.W6 ? W6Descriptors : 4u,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    D3D12_DESCRIPTOR_HEAP_DESC SamplerDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 2,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    if (SUCCEEDED(Result) && Ctx.W6)
      Result = check(
          "Create sampler heap",
          Device->CreateDescriptorHeap(&SamplerDesc, IID_PPV_ARGS(&Samplers)));
    if (SUCCEEDED(Result))
      Result =
          check("Create RTV heap",
                Device->CreateDescriptorHeap(&RTVDesc, IID_PPV_ARGS(&RTVs)));
    if (SUCCEEDED(Result))
      Result =
          check("Create DSV heap",
                Device->CreateDescriptorHeap(&DSVDesc, IID_PPV_ARGS(&DSVs)));
    if (SUCCEEDED(Result))
      Result =
          check("Create SRV heap",
                Device->CreateDescriptorHeap(&SRVDesc, IID_PPV_ARGS(&SRVs)));
    const float Identity[4] = {1.0f / 32, -1.0f / 32, -1, 1};
    ID3D12Resource *Scene = nullptr;
    if (SUCCEEDED(Result))
      Result = upload(Identity, sizeof(Identity), Scene, 256);
    if (FAILED(Result))
      return Result;
    for (UINT I = 0; I < (Ctx.W6 ? UINT(W6SRVs) : 3u); ++I)
      srv(I, nullptr, DXGI_FORMAT_R8G8B8A8_UNORM);
    ID3D12DescriptorHeap *Heaps[] = {SRVs.Get(), Samplers.Get()};
    List->SetDescriptorHeaps(Ctx.W6 ? 2 : 1, Heaps);
    List->SetGraphicsRootSignature(Ctx.Root.Get());
    if (Ctx.W6)
      beginW6(Scene);
    List->SetGraphicsRootConstantBufferView(SceneParam,
                                            Scene->GetGPUVirtualAddress());
    List->SetGraphicsRootDescriptorTable(
        TableParam, SRVs->GetGPUDescriptorHandleForHeapStart());
    if (Ctx.W4) {
      uav(nullptr, DXGI_FORMAT_R32_UINT);
      D3D12_GPU_DESCRIPTOR_HANDLE UAVs =
          SRVs->GetGPUDescriptorHandleForHeapStart();
      UAVs.ptr += 3 * Ctx.Device->GetDescriptorHandleIncrementSize(
                          D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
      List->SetGraphicsRootDescriptorTable(UAVParam, UAVs);
    }
    constants(0);
    D3D12_VIEWPORT VP{0, 0, Size, Size, 0, 1};
    D3D12_RECT Scissor{0, 0, LONG(Size), LONG(Size)};
    List->RSSetViewports(1, &VP);
    List->RSSetScissorRects(1, &Scissor);
    return S_OK;
  }

  /// Fills the W6 sampler heap (point wrap, point mirror) and the null UAVs,
  /// and binds the W6 root's UAV table and the compute root.
  void beginW6(ID3D12Resource *Scene) {
    D3D12_SAMPLER_DESC Sampler{};
    Sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    Sampler.MaxLOD = D3D12_FLOAT32_MAX;
    D3D12_CPU_DESCRIPTOR_HANDLE H =
        Samplers->GetCPUDescriptorHandleForHeapStart();
    for (D3D12_TEXTURE_ADDRESS_MODE Mode :
         {D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_MIRROR}) {
      Sampler.AddressU = Sampler.AddressV = Sampler.AddressW = Mode;
      Ctx.Device->CreateSampler(&Sampler, H);
      H.ptr += Ctx.Device->GetDescriptorHandleIncrementSize(
          D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC Null{};
    Null.Format = DXGI_FORMAT_R32_UINT;
    Null.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    for (UINT I = 0; I < W6UAVs; ++I)
      Ctx.Device->CreateUnorderedAccessView(nullptr, nullptr, &Null,
                                            view(W6SRVs + I));
    D3D12_GPU_DESCRIPTOR_HANDLE Table =
        SRVs->GetGPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE UAVs = Table;
    UAVs.ptr += W6SRVs * Ctx.Device->GetDescriptorHandleIncrementSize(
                             D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    List->SetGraphicsRootDescriptorTable(UAVParam, UAVs);
    List->SetComputeRootSignature(Ctx.Root.Get());
    List->SetComputeRootConstantBufferView(SceneParam,
                                           Scene->GetGPUVirtualAddress());
    List->SetComputeRootDescriptorTable(TableParam, Table);
    List->SetComputeRootDescriptorTable(UAVParam, UAVs);
  }

  void constants(std::uint32_t X, std::uint32_t Y = 0, std::uint32_t Z = 0,
                 std::uint32_t W = 0) {
    std::uint32_t Values[4] = {X, Y, Z, W};
    List->SetGraphicsRoot32BitConstants(ConstantsParam, 4, Values, 0);
    if (Ctx.W6)
      List->SetComputeRoot32BitConstants(ConstantsParam, 4, Values, 0);
  }

  /// An RTV \p Index of \p Resource viewed as \p Format (or the resource's
  /// format for UNKNOWN), cleared to \p Clear.
  void targetView(UINT Index, ID3D12Resource *Resource, DXGI_FORMAT Format,
                  const float (&Clear)[4]) {
    D3D12_RENDER_TARGET_VIEW_DESC View{};
    View.Format = Format;
    View.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    Ctx.Device->CreateRenderTargetView(
        Resource, Format == DXGI_FORMAT_UNKNOWN ? nullptr : &View, rtv(Index));
    List->ClearRenderTargetView(rtv(Index), Clear, 0, nullptr);
  }

  /// A 64x64 texture created through CreateCommittedResource3 in
  /// \p Layout, castable to \p Castable.
  HRESULT layoutTexture(DXGI_FORMAT Format, D3D12_RESOURCE_FLAGS Flags,
                        D3D12_BARRIER_LAYOUT Layout,
                        const std::vector<DXGI_FORMAT> &Castable,
                        ID3D12Resource *&Out,
                        const D3D12_CLEAR_VALUE *ClearValue = nullptr) {
    ComPtr<ID3D12Device10> Device10;
    HRESULT Result = check("Query ID3D12Device10",
                           Ctx.Device->QueryInterface(IID_PPV_ARGS(&Device10)));
    if (FAILED(Result))
      return Result;
    D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC1 Desc{};
    Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    Desc.Width = Size;
    Desc.Height = Size;
    Desc.DepthOrArraySize = 1;
    Desc.MipLevels = 1;
    Desc.Format = Format;
    Desc.SampleDesc.Count = 1;
    Desc.Flags = Flags;
    ComPtr<ID3D12Resource> Resource;
    Result = check("CreateCommittedResource3",
                   Device10->CreateCommittedResource3(
                       &Default, D3D12_HEAP_FLAG_NONE, &Desc, Layout,
                       ClearValue, nullptr, UINT32(Castable.size()),
                       Castable.empty() ? nullptr : Castable.data(),
                       IID_PPV_ARGS(&Resource)));
    if (FAILED(Result))
      return Result;
    Keep.push_back(Resource);
    Out = Resource.Get();
    return S_OK;
  }

  /// An enhanced barrier over every subresource of \p Texture.
  HRESULT barrier(ID3D12Resource *Texture, D3D12_BARRIER_SYNC SyncBefore,
                  D3D12_BARRIER_SYNC SyncAfter,
                  D3D12_BARRIER_ACCESS AccessBefore,
                  D3D12_BARRIER_ACCESS AccessAfter,
                  D3D12_BARRIER_LAYOUT LayoutBefore,
                  D3D12_BARRIER_LAYOUT LayoutAfter) {
    ComPtr<ID3D12GraphicsCommandList7> List7;
    HRESULT Result = as(List7);
    if (FAILED(Result))
      return Result;
    D3D12_TEXTURE_BARRIER Barrier{SyncBefore,
                                  SyncAfter,
                                  AccessBefore,
                                  AccessAfter,
                                  LayoutBefore,
                                  LayoutAfter,
                                  Texture,
                                  {0xffffffff, 0, 0, 0, 0, 0},
                                  D3D12_TEXTURE_BARRIER_FLAG_NONE};
    D3D12_BARRIER_GROUP Group{D3D12_BARRIER_TYPE_TEXTURE, 1};
    Group.pTextureBarriers = &Barrier;
    List7->Barrier(1, &Group);
    return S_OK;
  }

  D3D12_CPU_DESCRIPTOR_HANDLE rtv(UINT Index) const {
    D3D12_CPU_DESCRIPTOR_HANDLE H = RTVs->GetCPUDescriptorHandleForHeapStart();
    H.ptr += SIZE_T(Index) * Ctx.Device->GetDescriptorHandleIncrementSize(
                                 D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    return H;
  }
  D3D12_CPU_DESCRIPTOR_HANDLE dsv() const {
    return DSVs->GetCPUDescriptorHandleForHeapStart();
  }

  void srv(UINT Index, ID3D12Resource *Resource, DXGI_FORMAT Format,
           bool Multisampled = false) {
    D3D12_SHADER_RESOURCE_VIEW_DESC View{};
    View.Format = Format;
    View.ViewDimension = Multisampled ? D3D12_SRV_DIMENSION_TEXTURE2DMS
                                      : D3D12_SRV_DIMENSION_TEXTURE2D;
    View.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (!Multisampled)
      View.Texture2D.MipLevels = 1;
    Ctx.Device->CreateShaderResourceView(Resource, &View, view(Index));
  }

  /// The u0 view of the W4 root, a 2D texture.
  void uav(ID3D12Resource *Resource, DXGI_FORMAT Format) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC View{};
    View.Format = Format;
    View.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    Ctx.Device->CreateUnorderedAccessView(Resource, nullptr, &View, view(3));
  }

  HRESULT buffer(UINT64 Bytes, D3D12_HEAP_TYPE Heap,
                 D3D12_RESOURCE_STATES State, ID3D12Resource *&Out,
                 D3D12_RESOURCE_FLAGS Flags = D3D12_RESOURCE_FLAG_NONE) {
    D3D12_HEAP_PROPERTIES Properties{Heap};
    D3D12_RESOURCE_DESC Desc{};
    Desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    Desc.Width = std::max<UINT64>(Bytes, 4);
    Desc.Height = 1;
    Desc.DepthOrArraySize = 1;
    Desc.MipLevels = 1;
    Desc.SampleDesc.Count = 1;
    Desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    Desc.Flags = Flags;
    ComPtr<ID3D12Resource> Resource;
    HRESULT Result =
        check("Create buffer", Ctx.Device->CreateCommittedResource(
                                   &Properties, D3D12_HEAP_FLAG_NONE, &Desc,
                                   State, nullptr, IID_PPV_ARGS(&Resource)));
    if (FAILED(Result))
      return Result;
    Keep.push_back(Resource);
    Out = Resource.Get();
    return S_OK;
  }

  /// An upload buffer holding \p Bytes of \p Data.
  HRESULT upload(const void *Data, UINT64 Bytes, ID3D12Resource *&Out,
                 UINT64 Reserve = 0) {
    HRESULT Result = buffer(std::max(Bytes, Reserve), D3D12_HEAP_TYPE_UPLOAD,
                            D3D12_RESOURCE_STATE_GENERIC_READ, Out);
    void *Mapped = nullptr;
    D3D12_RANGE Empty{0, 0};
    if (SUCCEEDED(Result))
      Result = check("Map upload", Out->Map(0, &Empty, &Mapped));
    if (FAILED(Result))
      return Result;
    std::memcpy(Mapped, Data, size_t(Bytes));
    Out->Unmap(0, nullptr);
    return S_OK;
  }

  /// A default buffer initialized from \p Data and left in \p State.
  HRESULT initialized(const void *Data, UINT64 Bytes,
                      D3D12_RESOURCE_STATES State, ID3D12Resource *&Out) {
    ID3D12Resource *Source = nullptr;
    HRESULT Result = upload(Data, Bytes, Source);
    if (SUCCEEDED(Result))
      Result = buffer(Bytes, D3D12_HEAP_TYPE_DEFAULT,
                      D3D12_RESOURCE_STATE_COPY_DEST, Out);
    if (FAILED(Result))
      return Result;
    List->CopyBufferRegion(Out, 0, Source, 0, Bytes);
    transition(Out, D3D12_RESOURCE_STATE_COPY_DEST, State);
    return S_OK;
  }

  HRESULT texture(DXGI_FORMAT Format, UINT Width, UINT Height, UINT Samples,
                  D3D12_RESOURCE_FLAGS Flags, D3D12_RESOURCE_STATES State,
                  ID3D12Resource *&Out, UINT16 Slices = 1, UINT16 Mips = 1) {
    D3D12_HEAP_PROPERTIES Default{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC Desc{};
    Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    Desc.Width = Width;
    Desc.Height = Height;
    Desc.DepthOrArraySize = Slices;
    Desc.MipLevels = Mips;
    Desc.Format = Format;
    Desc.SampleDesc.Count = Samples;
    Desc.Flags = Flags;
    ComPtr<ID3D12Resource> Resource;
    HRESULT Result =
        check("Create texture", Ctx.Device->CreateCommittedResource(
                                    &Default, D3D12_HEAP_FLAG_NONE, &Desc,
                                    State, nullptr, IID_PPV_ARGS(&Resource)));
    if (FAILED(Result))
      return Result;
    Keep.push_back(Resource);
    Out = Resource.Get();
    return S_OK;
  }

  /// A render target of \p Format cleared to \p Clear, with RTV \p Index.
  HRESULT target(DXGI_FORMAT Format, UINT Index, const float (&Clear)[4],
                 ID3D12Resource *&Out, UINT Samples = 1) {
    HRESULT Result = texture(Format, Size, Size, Samples,
                             D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                             D3D12_RESOURCE_STATE_RENDER_TARGET, Out);
    if (FAILED(Result))
      return Result;
    Ctx.Device->CreateRenderTargetView(Out, nullptr, rtv(Index));
    List->ClearRenderTargetView(rtv(Index), Clear, 0, nullptr);
    return S_OK;
  }

  /// A depth-stencil target cleared to depth 1 and \p Stencil. A typeless
  /// \p Format is viewed as \p View.
  HRESULT depth(DXGI_FORMAT Format, ID3D12Resource *&Out, UINT Samples = 1,
                UINT8 Stencil = 0, DXGI_FORMAT View = DXGI_FORMAT_UNKNOWN) {
    HRESULT Result = texture(Format, Size, Size, Samples,
                             D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                             D3D12_RESOURCE_STATE_DEPTH_WRITE, Out);
    if (FAILED(Result))
      return Result;
    D3D12_DEPTH_STENCIL_VIEW_DESC DSV{};
    DSV.Format = View;
    DSV.ViewDimension = Samples > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DMS
                                    : D3D12_DSV_DIMENSION_TEXTURE2D;
    Ctx.Device->CreateDepthStencilView(
        Out, View == DXGI_FORMAT_UNKNOWN ? nullptr : &DSV, dsv());
    D3D12_CLEAR_FLAGS Flags = D3D12_CLEAR_FLAG_DEPTH;
    if (Format == DXGI_FORMAT_D24_UNORM_S8_UINT)
      Flags |= D3D12_CLEAR_FLAG_STENCIL;
    List->ClearDepthStencilView(dsv(), Flags, 1.0f, Stencil, 0, nullptr);
    return S_OK;
  }

  /// Uploads tightly packed texels into subresource \p Sub of \p Texture,
  /// which starts in COPY_DEST, and leaves every subresource in \p State.
  HRESULT fill(ID3D12Resource *Texture, const void *Texels, UINT TexelBytes,
               D3D12_RESOURCE_STATES State, UINT Sub = 0) {
    D3D12_RESOURCE_DESC Desc = Texture->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT Footprint{};
    UINT Rows = 0;
    UINT64 RowBytes = 0, Total = 0;
    Ctx.Device->GetCopyableFootprints(&Desc, Sub, 1, 0, &Footprint, &Rows,
                                      &RowBytes, &Total);
    size_t Pitch = size_t(Footprint.Footprint.Width) * TexelBytes;
    std::vector<std::uint8_t> Staging(static_cast<size_t>(Total));
    for (UINT Y = 0; Y < Rows; ++Y)
      std::memcpy(Staging.data() + Y * Footprint.Footprint.RowPitch,
                  static_cast<const std::uint8_t *>(Texels) + Y * Pitch, Pitch);
    ID3D12Resource *Source = nullptr;
    HRESULT Result = upload(Staging.data(), Total, Source);
    if (FAILED(Result))
      return Result;
    D3D12_TEXTURE_COPY_LOCATION Dst{Texture,
                                    D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    Dst.SubresourceIndex = Sub;
    D3D12_TEXTURE_COPY_LOCATION Src{Source,
                                    D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    Src.PlacedFootprint = Footprint;
    List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
    if (State != D3D12_RESOURCE_STATE_COPY_DEST)
      transition(Texture, D3D12_RESOURCE_STATE_COPY_DEST, State);
    return S_OK;
  }

  D3D12_CPU_DESCRIPTOR_HANDLE view(UINT Index) const {
    D3D12_CPU_DESCRIPTOR_HANDLE H = SRVs->GetCPUDescriptorHandleForHeapStart();
    H.ptr += SIZE_T(Index) * Ctx.Device->GetDescriptorHandleIncrementSize(
                                 D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return H;
  }

  /// Keeps \p Resource alive until the frame ends.
  void keep(ComPtr<ID3D12Resource> Resource) {
    Keep.push_back(std::move(Resource));
  }

  void transition(ID3D12Resource *Resource, D3D12_RESOURCE_STATES Before,
                  D3D12_RESOURCE_STATES After) {
    D3D12_RESOURCE_BARRIER Barrier{};
    Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition.pResource = Resource;
    Barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    Barrier.Transition.StateBefore = Before;
    Barrier.Transition.StateAfter = After;
    List->ResourceBarrier(1, &Barrier);
  }

  /// Reads subresource \p Sub of \p Texture, in \p State, into output \p Name
  /// as tightly packed rows. A texture in COPY_SOURCE, such as one an
  /// enhanced barrier moved to LAYOUT_COPY_SOURCE, is not transitioned.
  HRESULT readTexture(ID3D12Resource *Texture, D3D12_RESOURCE_STATES State,
                      const char *Name, UINT Sub = 0) {
    D3D12_RESOURCE_DESC Desc = Texture->GetDesc();
    Read R;
    UINT64 Total = 0;
    Ctx.Device->GetCopyableFootprints(&Desc, Sub, 1, 0, &R.Footprint, &R.Rows,
                                      &R.RowBytes, &Total);
    HRESULT Result = buffer(Total, D3D12_HEAP_TYPE_READBACK,
                            D3D12_RESOURCE_STATE_COPY_DEST, R.Buffer);
    if (FAILED(Result))
      return Result;
    bool Transition = State != D3D12_RESOURCE_STATE_COPY_SOURCE;
    if (Transition)
      transition(Texture, State, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION Dst{R.Buffer,
                                    D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    Dst.PlacedFootprint = R.Footprint;
    D3D12_TEXTURE_COPY_LOCATION Src{Texture,
                                    D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    Src.SubresourceIndex = Sub;
    List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
    if (Transition)
      transition(Texture, D3D12_RESOURCE_STATE_COPY_SOURCE, State);
    R.Output = Outputs.size();
    Outputs.push_back({Name, {}});
    Reads.push_back(R);
    return S_OK;
  }

  /// Reads \p Bytes of \p Source, in \p State, into output \p Name.
  HRESULT readBuffer(ID3D12Resource *Source, D3D12_RESOURCE_STATES State,
                     UINT64 Bytes, const char *Name) {
    Read R;
    R.Rows = 0;
    R.RowBytes = Bytes;
    HRESULT Result = buffer(Bytes, D3D12_HEAP_TYPE_READBACK,
                            D3D12_RESOURCE_STATE_COPY_DEST, R.Buffer);
    if (FAILED(Result))
      return Result;
    transition(Source, State, D3D12_RESOURCE_STATE_COPY_SOURCE);
    List->CopyBufferRegion(R.Buffer, 0, Source, 0, Bytes);
    transition(Source, D3D12_RESOURCE_STATE_COPY_SOURCE, State);
    R.Output = Outputs.size();
    Outputs.push_back({Name, {}});
    Reads.push_back(R);
    return S_OK;
  }

  HRESULT submit() {
    HRESULT Result = check("Close corpus list", List->Close());
    if (FAILED(Result))
      return Result;
    ID3D12CommandList *Lists[] = {List.Get()};
    Ctx.Queue->ExecuteCommandLists(1, Lists);
    ComPtr<ID3D12Fence> Fence;
    Result =
        check("CreateFence", Ctx.Device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                                     IID_PPV_ARGS(&Fence)));
    if (SUCCEEDED(Result))
      Result = check("Signal", Ctx.Queue->Signal(Fence.Get(), 1));
    if (FAILED(Result))
      return Result;
    HANDLE Event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!Event)
      return check("CreateEvent", HRESULT_FROM_WIN32(GetLastError()));
    Result = Fence->SetEventOnCompletion(1, Event);
    if (SUCCEEDED(Result) &&
        WaitForSingleObject(Event, 120000) != WAIT_OBJECT_0)
      Result = E_FAIL;
    CloseHandle(Event);
    if (SUCCEEDED(Result) && Fence->GetCompletedValue() != 1)
      Result = E_FAIL;
    if (FAILED(Result))
      return check("Wait for corpus queue", Result);
    for (const Read &R : Reads) {
      void *Mapped = nullptr;
      Result = check("Map readback", R.Buffer->Map(0, nullptr, &Mapped));
      if (FAILED(Result))
        return Result;
      auto *Bytes = static_cast<const std::uint8_t *>(Mapped);
      std::vector<std::uint8_t> &Out = Outputs[R.Output].Bytes;
      if (!R.Rows) {
        Out.assign(Bytes, Bytes + R.RowBytes);
      } else {
        for (UINT Y = 0; Y < R.Rows; ++Y) {
          const std::uint8_t *Row =
              Bytes + R.Footprint.Offset + Y * R.Footprint.Footprint.RowPitch;
          Out.insert(Out.end(), Row, Row + R.RowBytes);
        }
      }
      D3D12_RANGE Written{0, 0};
      R.Buffer->Unmap(0, &Written);
    }
    return S_OK;
  }

private:
  struct Read {
    ID3D12Resource *Buffer = nullptr;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT Footprint{};
    UINT Rows = 0;
    UINT64 RowBytes = 0;
    size_t Output = 0;
  };

  Context &Ctx;
  std::vector<Output> &Outputs;
  ComPtr<ID3D12CommandAllocator> Allocator;
  ComPtr<ID3D12GraphicsCommandList> List;
  ComPtr<ID3D12DescriptorHeap> RTVs, DSVs, SRVs, Samplers;
  std::vector<ComPtr<ID3D12Resource>> Keep;
  std::vector<Read> Reads;
};

std::uint32_t rgba(std::uint32_t R, std::uint32_t G, std::uint32_t B,
                   std::uint32_t A = 255) {
  return R | G << 8 | B << 16 | A << 24;
}

constexpr float Black[4] = {0, 0, 0, 1};
constexpr float Clear[4] = {0.1f, 0.2f, 0.3f, 1};

D3D12_INPUT_ELEMENT_DESC element(const char *Semantic, DXGI_FORMAT Format,
                                 UINT Slot = 0, bool Instance = false,
                                 UINT Step = 0) {
  return {Semantic,
          0,
          Format,
          Slot,
          D3D12_APPEND_ALIGNED_ELEMENT,
          Instance ? D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA
                   : D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,
          Instance ? Step : 0};
}

template <typename T>
HRESULT vertices(Frame &F, const std::vector<T> &Data,
                 D3D12_VERTEX_BUFFER_VIEW &View) {
  ID3D12Resource *Buffer = nullptr;
  UINT Bytes = UINT(Data.size() * sizeof(T));
  HRESULT Result = F.upload(Data.data(), Bytes, Buffer);
  if (SUCCEEDED(Result))
    View = {Buffer->GetGPUVirtualAddress(), Bytes, UINT(sizeof(T))};
  return Result;
}

HRESULT indices(Frame &F, const std::vector<std::uint16_t> &Data,
                D3D12_INDEX_BUFFER_VIEW &View) {
  ID3D12Resource *Buffer = nullptr;
  UINT Bytes = UINT(Data.size() * sizeof(std::uint16_t));
  HRESULT Result = F.upload(Data.data(), Bytes, Buffer);
  if (SUCCEEDED(Result))
    View = {Buffer->GetGPUVirtualAddress(), Bytes, DXGI_FORMAT_R16_UINT};
  return Result;
}

// textured-mesh: two interpenetrating perspective quads, drawn indexed with a
// point-sampled wrapping texture and depth testing, then a translucent quad
// drawn with alpha blending, a base vertex and depth writes off.
HRESULT texturedMesh(Context &Ctx, std::vector<Output> &Outputs) {
  struct Vertex {
    float X, Y, Z, W, U, V;
    std::uint32_t Color;
  };
  D3D12_INPUT_ELEMENT_DESC Elements[] = {
      element("POSITION", DXGI_FORMAT_R32G32_FLOAT),
      element("DEPTH", DXGI_FORMAT_R32_FLOAT),
      element("WEIGHT", DXGI_FORMAT_R32_FLOAT),
      element("TEXCOORD", DXGI_FORMAT_R32G32_FLOAT),
      element("COLOR", DXGI_FORMAT_R8G8B8A8_UNORM)};
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc = Ctx.baseDesc();
  Desc.InputLayout = {Elements, UINT(std::size(Elements))};
  Desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
  Desc.DepthStencilState.DepthEnable = TRUE;
  HRESULT Result = Ctx.shader(L"MeshVS", Desc.VS);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(L"MeshPS", Desc.PS);
  ComPtr<ID3D12PipelineState> Opaque, Translucent;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Opaque);
  auto &B = Desc.BlendState.RenderTarget[0];
  B.BlendEnable = TRUE;
  B.SrcBlend = D3D12_BLEND_SRC_ALPHA;
  B.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
  Desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
  Desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Translucent);
  Frame F(Ctx, Outputs);
  if (SUCCEEDED(Result))
    Result = F.begin();
  if (FAILED(Result))
    return Result;

  std::uint32_t Texels[8 * 8];
  for (UINT Y = 0; Y < 8; ++Y)
    for (UINT X = 0; X < 8; ++X)
      Texels[Y * 8 + X] = rgba(X * 32 + 16, Y * 32 + 16, ((X ^ Y) & 1) * 255);
  ID3D12Resource *Texture = nullptr, *Target = nullptr, *Depth = nullptr;
  Result =
      F.texture(DXGI_FORMAT_R8G8B8A8_UNORM, 8, 8, 1, D3D12_RESOURCE_FLAG_NONE,
                D3D12_RESOURCE_STATE_COPY_DEST, Texture);
  if (SUCCEEDED(Result))
    Result =
        F.fill(Texture, Texels, 4, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  if (SUCCEEDED(Result))
    Result = F.target(DXGI_FORMAT_R8G8B8A8_UNORM, 0, Clear, Target);
  if (SUCCEEDED(Result))
    Result = F.depth(DXGI_FORMAT_D32_FLOAT, Depth);
  std::vector<Vertex> V = {
      {4, 6, 0.2f, 1.0f, 0, 0, rgba(255, 255, 255)},
      {52, 4, 0.5f, 1.5f, 2, 0, rgba(255, 192, 128)},
      {8, 56, 0.4f, 2.0f, 0, 2, rgba(128, 255, 192)},
      {58, 50, 0.8f, 1.25f, 2, 2, rgba(192, 128, 255)},
      {20, 10, 0.7f, 1.0f, -1, -1, rgba(255, 255, 0)},
      {60, 18, 0.3f, 1.75f, 1.5f, -1, rgba(0, 255, 255)},
      {14, 44, 0.6f, 1.0f, -1, 1.5f, rgba(255, 0, 255)},
      {56, 60, 0.1f, 1.5f, 1.5f, 1.5f, rgba(255, 255, 255)},
      {0, 28, 0.05f, 1.0f, 0, 0, rgba(255, 64, 64, 128)},
      {40, 20, 0.05f, 1.0f, 3, 0, rgba(64, 255, 64, 96)},
      {10, 63, 0.05f, 1.0f, 0, 3, rgba(64, 64, 255, 160)},
      {63, 40, 0.05f, 1.0f, 3, 3, rgba(255, 255, 255, 200)}};
  std::vector<std::uint16_t> I = {0, 1, 2, 2, 1, 3, 4, 5, 6, 6, 5, 7};
  D3D12_VERTEX_BUFFER_VIEW VB;
  D3D12_INDEX_BUFFER_VIEW IB;
  if (SUCCEEDED(Result))
    Result = vertices(F, V, VB);
  if (SUCCEEDED(Result))
    Result = indices(F, I, IB);
  if (FAILED(Result))
    return Result;
  F.srv(0, Texture, DXGI_FORMAT_R8G8B8A8_UNORM);
  D3D12_CPU_DESCRIPTOR_HANDLE RTV = F.rtv(0), DSV = F.dsv();
  F->OMSetRenderTargets(1, &RTV, FALSE, &DSV);
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  F->IASetVertexBuffers(0, 1, &VB);
  F->IASetIndexBuffer(&IB);
  F->SetPipelineState(Opaque.Get());
  F->DrawIndexedInstanced(12, 1, 0, 0, 0);
  F->SetPipelineState(Translucent.Get());
  F->DrawIndexedInstanced(6, 1, 0, 8, 0);
  Result = F.readTexture(Target, D3D12_RESOURCE_STATE_RENDER_TARGET, "color");
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

struct ColorVertex {
  float X, Y, Z;
  std::uint32_t Color;
};

const D3D12_INPUT_ELEMENT_DESC ColorElements[] = {
    element("POSITION", DXGI_FORMAT_R32G32_FLOAT),
    element("DEPTH", DXGI_FORMAT_R32_FLOAT),
    element("COLOR", DXGI_FORMAT_R8G8B8A8_UNORM)};

// msaa-resolve: depth-tested triangles at arbitrary angles into a 4x target
// with a 4x depth buffer, resolved to one sample.
HRESULT msaaResolve(Context &Ctx, std::vector<Output> &Outputs) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc = Ctx.baseDesc();
  Desc.InputLayout = {ColorElements, UINT(std::size(ColorElements))};
  Desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
  Desc.DepthStencilState.DepthEnable = TRUE;
  Desc.SampleDesc.Count = 4;
  Desc.RasterizerState.MultisampleEnable = TRUE;
  HRESULT Result = Ctx.shader(L"ColorVS", Desc.VS);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(L"ColorPS", Desc.PS);
  ComPtr<ID3D12PipelineState> Pipeline;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Pipeline);
  Frame F(Ctx, Outputs);
  if (SUCCEEDED(Result))
    Result = F.begin();
  ID3D12Resource *Target = nullptr, *Depth = nullptr, *Resolved = nullptr;
  if (SUCCEEDED(Result))
    Result = F.target(DXGI_FORMAT_R8G8B8A8_UNORM, 0, Black, Target, 4);
  if (SUCCEEDED(Result))
    Result = F.depth(DXGI_FORMAT_D32_FLOAT, Depth, 4);
  if (SUCCEEDED(Result))
    Result = F.texture(DXGI_FORMAT_R8G8B8A8_UNORM, Size, Size, 1,
                       D3D12_RESOURCE_FLAG_NONE,
                       D3D12_RESOURCE_STATE_RESOLVE_DEST, Resolved);
  std::vector<ColorVertex> V = {
      {2, 3, 0.5f, rgba(255, 0, 0)},     {61, 13, 0.5f, rgba(255, 128, 0)},
      {9, 59, 0.5f, rgba(255, 0, 128)},  {32, 1, 0.2f, rgba(0, 255, 0)},
      {37, 62, 0.8f, rgba(0, 255, 128)}, {27, 62, 0.8f, rgba(128, 255, 0)},
      {63, 33, 0.3f, rgba(0, 0, 255)},   {1, 29, 0.6f, rgba(0, 128, 255)},
      {1, 37, 0.3f, rgba(128, 0, 255)},  {12, 12, 0.1f, rgba(255, 255, 255)},
      {20, 13, 0.1f, rgba(255, 255, 0)}, {14, 21, 0.1f, rgba(0, 255, 255)}};
  D3D12_VERTEX_BUFFER_VIEW VB;
  if (SUCCEEDED(Result))
    Result = vertices(F, V, VB);
  if (FAILED(Result))
    return Result;
  D3D12_CPU_DESCRIPTOR_HANDLE RTV = F.rtv(0), DSV = F.dsv();
  F->OMSetRenderTargets(1, &RTV, FALSE, &DSV);
  F->SetPipelineState(Pipeline.Get());
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  F->IASetVertexBuffers(0, 1, &VB);
  F->DrawInstanced(UINT(V.size()), 1, 0, 0);
  F.transition(Target, D3D12_RESOURCE_STATE_RENDER_TARGET,
               D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
  F->ResolveSubresource(Resolved, 0, Target, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
  Result =
      F.readTexture(Resolved, D3D12_RESOURCE_STATE_RESOLVE_DEST, "resolved");
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

// gs-stream-output: a geometry shader expands points into sprites that are
// streamed out and rasterized with additive blending.
HRESULT gsStreamOutput(Context &Ctx, std::vector<Output> &Outputs) {
  struct Point {
    float X, Y, Size;
    std::uint32_t Color;
  };
  D3D12_INPUT_ELEMENT_DESC Elements[] = {
      element("CENTER", DXGI_FORMAT_R32G32_FLOAT),
      element("SIZE", DXGI_FORMAT_R32_FLOAT),
      element("COLOR", DXGI_FORMAT_R8G8B8A8_UNORM)};
  D3D12_SO_DECLARATION_ENTRY Entries[] = {{0, "SV_Position", 0, 0, 4, 0},
                                          {0, "COLOR", 0, 0, 4, 0},
                                          {0, "TEXCOORD", 0, 0, 2, 0}};
  constexpr UINT Stride = 40;
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc = Ctx.baseDesc();
  Desc.InputLayout = {Elements, UINT(std::size(Elements))};
  Desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
  Desc.StreamOutput = {Entries, UINT(std::size(Entries)), &Stride, 1, 0};
  auto &B = Desc.BlendState.RenderTarget[0];
  B.BlendEnable = TRUE;
  B.DestBlend = B.DestBlendAlpha = D3D12_BLEND_ONE;
  HRESULT Result = Ctx.shader(L"PointVS", Desc.VS);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(L"SpriteGS", Desc.GS);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(L"SpritePS", Desc.PS);
  ComPtr<ID3D12PipelineState> Pipeline;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Pipeline);
  Frame F(Ctx, Outputs);
  if (SUCCEEDED(Result))
    Result = F.begin();
  std::vector<Point> V = {
      {12, 12, 9, rgba(255, 0, 0)},       {40, 14, 11.5f, rgba(0, 255, 0)},
      {24, 30, 13, rgba(0, 0, 255)},      {50, 44, 10, rgba(255, 255, 0)},
      {14, 50, 7.25f, rgba(0, 255, 255)}, {34, 52, 6, rgba(255, 0, 255)}};
  constexpr UINT StreamBytes = 6 * 2 * 3 * Stride;
  ID3D12Resource *Target = nullptr, *Stream = nullptr, *Filled = nullptr;
  D3D12_VERTEX_BUFFER_VIEW VB;
  if (SUCCEEDED(Result))
    Result = F.target(DXGI_FORMAT_R8G8B8A8_UNORM, 0, Black, Target);
  if (SUCCEEDED(Result))
    Result = vertices(F, V, VB);
  std::vector<std::uint8_t> Sentinel(StreamBytes + 4 * Stride, 0xcd);
  std::uint32_t Zero = 0;
  if (SUCCEEDED(Result))
    Result = F.initialized(Sentinel.data(), Sentinel.size(),
                           D3D12_RESOURCE_STATE_STREAM_OUT, Stream);
  if (SUCCEEDED(Result))
    Result = F.initialized(&Zero, 4, D3D12_RESOURCE_STATE_STREAM_OUT, Filled);
  if (FAILED(Result))
    return Result;
  D3D12_STREAM_OUTPUT_BUFFER_VIEW SO{Stream->GetGPUVirtualAddress(),
                                     Sentinel.size(),
                                     Filled->GetGPUVirtualAddress()};
  D3D12_CPU_DESCRIPTOR_HANDLE RTV = F.rtv(0);
  F->OMSetRenderTargets(1, &RTV, FALSE, nullptr);
  F->SetPipelineState(Pipeline.Get());
  F->SOSetTargets(0, 1, &SO);
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
  F->IASetVertexBuffers(0, 1, &VB);
  F->DrawInstanced(UINT(V.size()), 1, 0, 0);
  Result = F.readTexture(Target, D3D12_RESOURCE_STATE_RENDER_TARGET, "color");
  if (SUCCEEDED(Result))
    Result = F.readBuffer(Stream, D3D12_RESOURCE_STATE_STREAM_OUT,
                          Sentinel.size(), "stream");
  if (SUCCEEDED(Result))
    Result = F.readBuffer(Filled, D3D12_RESOURCE_STATE_STREAM_OUT, 4, "filled");
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

// tessellation: two fractional-odd quad patches with per-patch factors,
// shaded solid and then overlaid in wireframe.
HRESULT tessellation(Context &Ctx, std::vector<Output> &Outputs) {
  D3D12_INPUT_ELEMENT_DESC Elements[] = {
      element("POSITION", DXGI_FORMAT_R32G32_FLOAT)};
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc = Ctx.baseDesc();
  Desc.InputLayout = {Elements, UINT(std::size(Elements))};
  Desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
  HRESULT Result = Ctx.shader(L"PatchVS", Desc.VS);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(L"QuadHS", Desc.HS);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(L"QuadDS", Desc.DS);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(L"FlatPS", Desc.PS);
  ComPtr<ID3D12PipelineState> Solid, Wire;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Solid);
  Desc.RasterizerState.FillMode = D3D12_FILL_MODE_WIREFRAME;
  if (SUCCEEDED(Result))
    Result = Ctx.shader(L"WirePS", Desc.PS);
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Wire);
  Frame F(Ctx, Outputs);
  if (SUCCEEDED(Result))
    Result = F.begin();
  struct Float2 {
    float X, Y;
  };
  std::vector<Float2> V = {{3, 2},   {30, 5},  {1, 30},  {29, 26},
                           {34, 24}, {62, 30}, {36, 62}, {60, 58}};
  ID3D12Resource *Target = nullptr;
  D3D12_VERTEX_BUFFER_VIEW VB;
  if (SUCCEEDED(Result))
    Result = F.target(DXGI_FORMAT_R8G8B8A8_UNORM, 0, Black, Target);
  if (SUCCEEDED(Result))
    Result = vertices(F, V, VB);
  if (FAILED(Result))
    return Result;
  D3D12_CPU_DESCRIPTOR_HANDLE RTV = F.rtv(0);
  F->OMSetRenderTargets(1, &RTV, FALSE, nullptr);
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST);
  F->IASetVertexBuffers(0, 1, &VB);
  F->SetPipelineState(Solid.Get());
  F->DrawInstanced(8, 1, 0, 0);
  F->SetPipelineState(Wire.Get());
  F->DrawInstanced(8, 1, 0, 0);
  Result = F.readTexture(Target, D3D12_RESOURCE_STATE_RENDER_TARGET, "color");
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

// instancing: an indexed instanced draw with a start instance, mixing
// per-vertex FLOAT and UNORM elements, per-instance SNORM and 10:10:10:2
// elements, and a UINT element that advances every second instance, into a
// half-float target.
HRESULT instancing(Context &Ctx, std::vector<Output> &Outputs) {
  struct Vertex {
    float X, Y;
    std::uint32_t Color;
  };
  struct Instance {
    std::int16_t X, Y;
    std::uint32_t Tint;
  };
  D3D12_INPUT_ELEMENT_DESC Elements[] = {
      element("POSITION", DXGI_FORMAT_R32G32_FLOAT),
      element("COLOR", DXGI_FORMAT_R8G8B8A8_UNORM),
      element("OFFSET", DXGI_FORMAT_R16G16_SNORM, 1, true, 1),
      element("TINT", DXGI_FORMAT_R10G10B10A2_UNORM, 1, true, 1),
      element("SIZE", DXGI_FORMAT_R16_UINT, 2, true, 2)};
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc = Ctx.baseDesc();
  Desc.InputLayout = {Elements, UINT(std::size(Elements))};
  Desc.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
  HRESULT Result = Ctx.shader(L"InstanceVS", Desc.VS);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(L"FlatPS", Desc.PS);
  ComPtr<ID3D12PipelineState> Pipeline;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Pipeline);
  Frame F(Ctx, Outputs);
  if (SUCCEEDED(Result))
    Result = F.begin();
  auto Tint = [](std::uint32_t R, std::uint32_t G, std::uint32_t B,
                 std::uint32_t A) { return R | G << 10 | B << 20 | A << 30; };
  std::vector<Vertex> V = {{0, -1, rgba(255, 255, 255)},
                           {1, 0, rgba(255, 128, 64)},
                           {-1, 0, rgba(64, 128, 255)},
                           {0, 1, rgba(128, 255, 128)}};
  std::vector<std::uint16_t> I = {0, 1, 2, 2, 1, 3};
  std::vector<Instance> Inst = {{0, 0, Tint(1023, 1023, 1023, 3)},
                                {-24576, 21000, Tint(1023, 300, 100, 3)},
                                {-8192, 18000, Tint(200, 1023, 700, 2)},
                                {9000, 22000, Tint(512, 512, 1023, 1)},
                                {24000, 16000, Tint(1023, 1023, 0, 0)},
                                {-20000, -12000, Tint(0, 800, 1023, 3)},
                                {2000, -6000, Tint(1023, 0, 1023, 2)},
                                {20000, -20000, Tint(700, 700, 700, 1)}};
  std::vector<std::uint16_t> Sizes = {99, 7, 12, 5, 9};
  ID3D12Resource *Target = nullptr;
  D3D12_VERTEX_BUFFER_VIEW VB[3];
  D3D12_INDEX_BUFFER_VIEW IB;
  if (SUCCEEDED(Result))
    Result = F.target(DXGI_FORMAT_R16G16B16A16_FLOAT, 0, Clear, Target);
  if (SUCCEEDED(Result))
    Result = vertices(F, V, VB[0]);
  if (SUCCEEDED(Result))
    Result = vertices(F, Inst, VB[1]);
  if (SUCCEEDED(Result))
    Result = vertices(F, Sizes, VB[2]);
  if (SUCCEEDED(Result))
    Result = indices(F, I, IB);
  if (FAILED(Result))
    return Result;
  D3D12_CPU_DESCRIPTOR_HANDLE RTV = F.rtv(0);
  F->OMSetRenderTargets(1, &RTV, FALSE, nullptr);
  F->SetPipelineState(Pipeline.Get());
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  F->IASetVertexBuffers(0, 3, VB);
  F->IASetIndexBuffer(&IB);
  F->DrawIndexedInstanced(6, 7, 0, 0, 1);
  Result = F.readTexture(Target, D3D12_RESOURCE_STATE_RENDER_TARGET, "color");
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

// deferred: a depth-tested G-buffer pass into RGBA8, RGBA16F and R32F
// targets, then a full-target lighting pass that loads all three into an
// sRGB target.
HRESULT deferred(Context &Ctx, std::vector<Output> &Outputs) {
  struct Vertex {
    float X, Y, Z, NX, NY, NZ;
    std::uint32_t Albedo;
  };
  D3D12_INPUT_ELEMENT_DESC Elements[] = {
      element("POSITION", DXGI_FORMAT_R32G32_FLOAT),
      element("DEPTH", DXGI_FORMAT_R32_FLOAT),
      element("NORMAL", DXGI_FORMAT_R32G32B32_FLOAT),
      element("COLOR", DXGI_FORMAT_R8G8B8A8_UNORM)};
  constexpr DXGI_FORMAT Formats[] = {DXGI_FORMAT_R8G8B8A8_UNORM,
                                     DXGI_FORMAT_R16G16B16A16_FLOAT,
                                     DXGI_FORMAT_R32_FLOAT};
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc = Ctx.baseDesc();
  Desc.InputLayout = {Elements, UINT(std::size(Elements))};
  Desc.NumRenderTargets = 3;
  std::copy(std::begin(Formats), std::end(Formats), Desc.RTVFormats);
  Desc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
  Desc.DepthStencilState.DepthEnable = TRUE;
  HRESULT Result = Ctx.shader(L"GBufferVS", Desc.VS);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(L"GBufferPS", Desc.PS);
  ComPtr<ID3D12PipelineState> GBuffer, Light;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, GBuffer);
  Desc = Ctx.baseDesc();
  Desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
  if (SUCCEEDED(Result))
    Result = Ctx.shader(L"FullVS", Desc.VS);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(L"LightPS", Desc.PS);
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Light);
  Frame F(Ctx, Outputs);
  if (SUCCEEDED(Result))
    Result = F.begin();
  ID3D12Resource *Targets[3] = {}, *Depth = nullptr, *Final = nullptr;
  constexpr float Zero[4] = {0, 0, 0, 0};
  for (UINT I = 0; I < 3 && SUCCEEDED(Result); ++I)
    Result = F.target(Formats[I], I, Zero, Targets[I]);
  if (SUCCEEDED(Result))
    Result = F.target(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 3, Black, Final);
  if (SUCCEEDED(Result))
    Result = F.depth(DXGI_FORMAT_D24_UNORM_S8_UINT, Depth);
  std::vector<Vertex> V = {
      {2, 2, 0.6f, 0, 0, 1, rgba(200, 180, 160)},
      {62, 6, 0.6f, 0.6f, 0, 0.8f, rgba(220, 100, 80)},
      {6, 62, 0.6f, 0, 0.6f, 0.8f, rgba(80, 220, 100)},
      {30, 4, 0.2f, -0.8f, 0.6f, 0, rgba(255, 255, 255)},
      {58, 60, 0.9f, 0.48f, 0.6f, 0.64f, rgba(100, 120, 240)},
      {12, 40, 0.4f, 0.36f, -0.48f, 0.8f, rgba(240, 200, 60)},
      {40, 30, 0.1f, 0, 0, -1, rgba(255, 0, 0)},
      {63, 63, 0.1f, 0, 1, 0, rgba(0, 0, 255)},
      {20, 63, 0.1f, 1, 0, 0, rgba(0, 255, 0)}};
  D3D12_VERTEX_BUFFER_VIEW VB;
  if (SUCCEEDED(Result))
    Result = vertices(F, V, VB);
  if (FAILED(Result))
    return Result;
  D3D12_CPU_DESCRIPTOR_HANDLE RTVs = F.rtv(0), DSV = F.dsv();
  F->OMSetRenderTargets(3, &RTVs, TRUE, &DSV);
  F->SetPipelineState(GBuffer.Get());
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  F->IASetVertexBuffers(0, 1, &VB);
  for (UINT I = 0; I < 3; ++I) {
    F.constants(I + 1);
    F->DrawInstanced(3, 1, 3 * I, 0);
  }
  for (UINT I = 0; I < 3; ++I) {
    F.transition(Targets[I], D3D12_RESOURCE_STATE_RENDER_TARGET,
                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    F.srv(I, Targets[I], Formats[I]);
  }
  D3D12_CPU_DESCRIPTOR_HANDLE FinalRTV = F.rtv(3);
  F->OMSetRenderTargets(1, &FinalRTV, FALSE, nullptr);
  F->SetPipelineState(Light.Get());
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
  F->DrawInstanced(4, 1, 0, 0);
  const char *Names[] = {"albedo", "normal", "material"};
  for (UINT I = 0; I < 3 && SUCCEEDED(Result); ++I)
    Result = F.readTexture(
        Targets[I], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, Names[I]);
  if (SUCCEEDED(Result))
    Result = F.readTexture(Final, D3D12_RESOURCE_STATE_RENDER_TARGET, "lit");
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

// stencil-mask: a color-masked stencil REPLACE pass, two-sided INCR_SAT and
// DECR_SAT counting with both windings, then stencil-tested full-target
// passes at three references.
HRESULT stencilMask(Context &Ctx, std::vector<Output> &Outputs) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc = Ctx.baseDesc();
  Desc.InputLayout = {ColorElements, UINT(std::size(ColorElements))};
  Desc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
  auto &DS = Desc.DepthStencilState;
  DS.StencilEnable = TRUE;
  DS.StencilReadMask = DS.StencilWriteMask = 0xff;
  DS.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                  D3D12_STENCIL_OP_REPLACE, D3D12_COMPARISON_FUNC_ALWAYS};
  DS.BackFace = DS.FrontFace;
  Desc.BlendState.RenderTarget[0].RenderTargetWriteMask = 0;
  HRESULT Result = Ctx.shader(L"ColorVS", Desc.VS);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(L"ColorPS", Desc.PS);
  ComPtr<ID3D12PipelineState> Mask, Count, Test;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Mask);
  Desc.BlendState.RenderTarget[0].RenderTargetWriteMask =
      D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN;
  DS.FrontFace.StencilPassOp = D3D12_STENCIL_OP_INCR_SAT;
  DS.BackFace.StencilPassOp = D3D12_STENCIL_OP_DECR_SAT;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Count);
  Desc.BlendState.RenderTarget[0].RenderTargetWriteMask =
      D3D12_COLOR_WRITE_ENABLE_ALL;
  Desc.InputLayout = {};
  DS.StencilWriteMask = 0;
  DS.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                  D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_EQUAL};
  DS.BackFace = DS.FrontFace;
  if (SUCCEEDED(Result))
    Result = Ctx.shader(L"FullVS", Desc.VS);
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Test);
  Frame F(Ctx, Outputs);
  if (SUCCEEDED(Result))
    Result = F.begin();
  ID3D12Resource *Target = nullptr, *Depth = nullptr;
  if (SUCCEEDED(Result))
    Result = F.target(DXGI_FORMAT_R8G8B8A8_UNORM, 0, Black, Target);
  if (SUCCEEDED(Result))
    Result = F.depth(DXGI_FORMAT_D24_UNORM_S8_UINT, Depth);
  std::vector<ColorVertex> V = {// The mask: a large triangle.
                                {32, 1, 0.5f, rgba(255, 255, 255)},
                                {63, 58, 0.5f, rgba(255, 255, 255)},
                                {1, 50, 0.5f, rgba(255, 255, 255)},
                                // Front-facing (clockwise) counters.
                                {4, 4, 0.5f, rgba(255, 0, 0)},
                                {50, 10, 0.5f, rgba(255, 0, 0)},
                                {20, 44, 0.5f, rgba(255, 0, 0)},
                                {14, 20, 0.5f, rgba(0, 255, 0)},
                                {60, 30, 0.5f, rgba(0, 255, 0)},
                                {30, 62, 0.5f, rgba(0, 255, 0)},
                                // A back-facing (counterclockwise) counter.
                                {10, 30, 0.5f, rgba(255, 255, 0)},
                                {44, 62, 0.5f, rgba(255, 255, 0)},
                                {58, 6, 0.5f, rgba(255, 255, 0)}};
  D3D12_VERTEX_BUFFER_VIEW VB;
  if (SUCCEEDED(Result))
    Result = vertices(F, V, VB);
  if (FAILED(Result))
    return Result;
  D3D12_CPU_DESCRIPTOR_HANDLE RTV = F.rtv(0), DSV = F.dsv();
  F->OMSetRenderTargets(1, &RTV, FALSE, &DSV);
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  F->IASetVertexBuffers(0, 1, &VB);
  F->OMSetStencilRef(1);
  F->SetPipelineState(Mask.Get());
  F->DrawInstanced(3, 1, 0, 0);
  F->SetPipelineState(Count.Get());
  F->DrawInstanced(9, 1, 3, 0);
  F->SetPipelineState(Test.Get());
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
  const std::pair<UINT, std::uint32_t> Passes[] = {
      {2, rgba(0, 0, 255, 128)}, {0, rgba(64, 64, 64)}, {3, rgba(255, 0, 128)}};
  for (auto [Ref, Color] : Passes) {
    F->OMSetStencilRef(Ref);
    F.constants(Color);
    F->DrawInstanced(4, 1, 0, 0);
  }
  Result = F.readTexture(Target, D3D12_RESOURCE_STATE_RENDER_TARGET, "color");
  if (SUCCEEDED(Result))
    Result =
        F.readTexture(Depth, D3D12_RESOURCE_STATE_DEPTH_WRITE, "stencil", 1);
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

// indirect-draw: ExecuteIndirect of root-constant plus DRAW_INDEXED records
// clamped by a count buffer, then plain DRAW records at an argument offset.
HRESULT indirectDraw(Context &Ctx, std::vector<Output> &Outputs) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc = Ctx.baseDesc();
  Desc.InputLayout = {ColorElements, UINT(std::size(ColorElements))};
  HRESULT Result = Ctx.shader(L"ColorVS", Desc.VS);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(L"TintPS", Desc.PS);
  ComPtr<ID3D12PipelineState> Pipeline;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Pipeline);
  D3D12_INDIRECT_ARGUMENT_DESC IndexedArgs[2] = {};
  IndexedArgs[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
  IndexedArgs[0].Constant = {ConstantsParam, 0, 1};
  IndexedArgs[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
  D3D12_COMMAND_SIGNATURE_DESC IndexedDesc{
      4 + sizeof(D3D12_DRAW_INDEXED_ARGUMENTS), 2, IndexedArgs, 0};
  D3D12_INDIRECT_ARGUMENT_DESC DrawArg{};
  DrawArg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
  D3D12_COMMAND_SIGNATURE_DESC DrawDesc{sizeof(D3D12_DRAW_ARGUMENTS), 1,
                                        &DrawArg, 0};
  ComPtr<ID3D12CommandSignature> Indexed, Draw;
  if (SUCCEEDED(Result))
    Result = check("Create indexed signature",
                   Ctx.Device->CreateCommandSignature(
                       &IndexedDesc, Ctx.Root.Get(), IID_PPV_ARGS(&Indexed)));
  if (SUCCEEDED(Result))
    Result = check("Create draw signature",
                   Ctx.Device->CreateCommandSignature(&DrawDesc, nullptr,
                                                      IID_PPV_ARGS(&Draw)));
  Frame F(Ctx, Outputs);
  if (SUCCEEDED(Result))
    Result = F.begin();
  std::vector<ColorVertex> V;
  // Four quads for the indexed records, then two triangles for the draws.
  const float Quads[4][4] = {
      {3, 3, 30, 28}, {34, 2, 61, 25}, {5, 34, 28, 60}, {30, 30, 62, 62}};
  for (const auto &Q : Quads) {
    V.push_back({Q[0], Q[1], 0.5f, rgba(255, 255, 255)});
    V.push_back({Q[2], Q[1] + 3, 0.5f, rgba(255, 128, 128)});
    V.push_back({Q[0] + 2, Q[3], 0.5f, rgba(128, 255, 128)});
    V.push_back({Q[2], Q[3], 0.5f, rgba(128, 128, 255)});
  }
  for (ColorVertex P : {ColorVertex{20, 10, 0.5f, rgba(255, 255, 255)},
                        ColorVertex{50, 50, 0.5f, rgba(255, 255, 0)},
                        ColorVertex{8, 54, 0.5f, rgba(0, 255, 255)},
                        ColorVertex{44, 4, 0.5f, rgba(255, 0, 255)},
                        ColorVertex{62, 40, 0.5f, rgba(255, 255, 255)},
                        ColorVertex{36, 36, 0.5f, rgba(0, 0, 0)}})
    V.push_back(P);
  std::vector<std::uint16_t> I = {0, 1, 2, 2, 1, 3};
  struct IndexedRecord {
    std::uint32_t Color;
    D3D12_DRAW_INDEXED_ARGUMENTS Draw;
  };
  const IndexedRecord Records[4] = {{rgba(255, 64, 64), {6, 1, 0, 0, 0}},
                                    {rgba(64, 255, 64), {6, 1, 0, 4, 0}},
                                    {rgba(64, 64, 255), {6, 1, 0, 8, 0}},
                                    {rgba(255, 255, 255), {6, 1, 0, 12, 0}}};
  const std::uint32_t Count = 3;
  std::uint32_t DrawWords[1 + 8] = {0xdeadbeef, 3, 1, 16, 0, 3, 1, 19, 0};
  ID3D12Resource *Target = nullptr, *Args = nullptr, *Counts = nullptr,
                 *DrawArgs = nullptr;
  D3D12_VERTEX_BUFFER_VIEW VB;
  D3D12_INDEX_BUFFER_VIEW IB;
  if (SUCCEEDED(Result))
    Result = F.target(DXGI_FORMAT_R8G8B8A8_UNORM, 0, Clear, Target);
  if (SUCCEEDED(Result))
    Result = vertices(F, V, VB);
  if (SUCCEEDED(Result))
    Result = indices(F, I, IB);
  if (SUCCEEDED(Result))
    Result = F.initialized(Records, sizeof(Records),
                           D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, Args);
  if (SUCCEEDED(Result))
    Result = F.initialized(&Count, sizeof(Count),
                           D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, Counts);
  if (SUCCEEDED(Result))
    Result = F.initialized(DrawWords, sizeof(DrawWords),
                           D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, DrawArgs);
  if (FAILED(Result))
    return Result;
  D3D12_CPU_DESCRIPTOR_HANDLE RTV = F.rtv(0);
  F->OMSetRenderTargets(1, &RTV, FALSE, nullptr);
  F->SetPipelineState(Pipeline.Get());
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  F->IASetVertexBuffers(0, 1, &VB);
  F->IASetIndexBuffer(&IB);
  F->ExecuteIndirect(Indexed.Get(), 4, Args, 0, Counts, 0);
  F.constants(rgba(255, 200, 100));
  F->ExecuteIndirect(Draw.Get(), 2, DrawArgs, 4, nullptr, 0);
  Result = F.readTexture(Target, D3D12_RESOURCE_STATE_RENDER_TARGET, "color");
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

//===----------------------------------------------------------------------===//
// W4 scenes, built from GraphicsCorpusW4.hlsl with the W4 root.
//===----------------------------------------------------------------------===//

/// A triangle pipeline from \p VS and \p PS over ColorVertex input.
HRESULT w4Desc(Context &Ctx, const wchar_t *VS, const wchar_t *PS,
               D3D12_GRAPHICS_PIPELINE_STATE_DESC &Desc) {
  Desc = Ctx.baseDesc();
  Desc.InputLayout = {ColorElements, UINT(std::size(ColorElements))};
  HRESULT Result = Ctx.shader(VS, Desc.VS);
  if (SUCCEEDED(Result) && PS)
    Result = Ctx.shader(PS, Desc.PS);
  return Result;
}

/// A ColorVertex triangle list, one flat color per triangle.
struct Tri {
  float P[3][2];
  std::uint32_t Color;
  float Z[3] = {0.5f, 0.5f, 0.5f};
};

HRESULT triangles(Frame &F, const std::vector<Tri> &Tris,
                  D3D12_VERTEX_BUFFER_VIEW &View) {
  std::vector<ColorVertex> V;
  for (const Tri &T : Tris)
    for (int I = 0; I < 3; ++I)
      V.push_back({T.P[I][0], T.P[I][1], T.Z[I], T.Color});
  return vertices(F, V, View);
}

/// Begins \p F with an RGBA8 target as RTV 0 and binds it.
HRESULT colorFrame(Frame &F, ID3D12Resource *&Target) {
  HRESULT Result = F.begin();
  if (SUCCEEDED(Result))
    Result = F.target(DXGI_FORMAT_R8G8B8A8_UNORM, 0, Clear, Target);
  if (SUCCEEDED(Result)) {
    D3D12_CPU_DESCRIPTOR_HANDLE RTV = F.rtv(0);
    F->OMSetRenderTargets(1, &RTV, FALSE, nullptr);
  }
  return Result;
}

// mesh-amplification: two amplification groups each launch two mesh groups
// through a payload; every mesh group draws a skewed quad with
// per-primitive colors.
HRESULT meshAmplification(Context &Ctx, std::vector<Output> &Outputs) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc = Ctx.baseDesc();
  D3D12_SHADER_BYTECODE AS{}, MS{};
  HRESULT Result = Ctx.shader(L"CellAS", AS);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(L"CellMS", MS);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(L"CellPS", Desc.PS);
  ComPtr<ID3D12PipelineState> Pipeline;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Pipeline, &AS, &MS);
  Frame F(Ctx, Outputs);
  ID3D12Resource *Target = nullptr;
  ComPtr<ID3D12GraphicsCommandList6> List6;
  if (SUCCEEDED(Result))
    Result = colorFrame(F, Target);
  if (SUCCEEDED(Result))
    Result = F.as(List6);
  if (FAILED(Result))
    return Result;
  F->SetPipelineState(Pipeline.Get());
  List6->DispatchMesh(2, 1, 1);
  Result = F.readTexture(Target, D3D12_RESOURCE_STATE_RENDER_TARGET, "color");
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

/// Draws \p Tris one at a time, setting each draw's shading rate from
/// \p Rates (cycled) through \p List5.
void shadedDraws(Frame &F, ID3D12GraphicsCommandList5 *List5,
                 const std::vector<D3D12_SHADING_RATE> &Rates, UINT Draws,
                 UINT VerticesPerDraw) {
  for (UINT I = 0; I < Draws; ++I) {
    List5->RSSetShadingRate(Rates[I % Rates.size()], nullptr);
    F->DrawInstanced(VerticesPerDraw, 1, I * VerticesPerDraw, 0);
  }
}

// A triangle that crosses the right and top edges of the viewport, which
// stock WARP clips at the viewport into a fan.
const Tri Crossing = {{{30, 34}, {130, 60}, {52, -70}}, rgba(0, 0, 200)};

// vrs-coarse: triangles at 2x2, 4x4, 1x2, 2x1 and 2x4 coarse shading,
// colored by where each coarse pixel was shaded, and one crossing the
// viewport at 2x2.
HRESULT vrsCoarse(Context &Ctx, std::vector<Output> &Outputs) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc;
  HRESULT Result = w4Desc(Ctx, L"FlatVS", L"PlacePS", Desc);
  ComPtr<ID3D12PipelineState> Pipeline;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Pipeline);
  Frame F(Ctx, Outputs);
  ID3D12Resource *Target = nullptr;
  ComPtr<ID3D12GraphicsCommandList5> List5;
  D3D12_VERTEX_BUFFER_VIEW VB;
  std::vector<Tri> Tris = {{{{3, 3}, {40, 6}, {8, 30}}, rgba(0, 0, 40)},
                           {{{4, 36}, {28, 62}, {2, 60}}, rgba(0, 0, 80)},
                           {{{44, 2}, {62, 4}, {50, 26}}, rgba(0, 0, 120)},
                           {{{10, 40}, {26, 34}, {20, 50}}, rgba(0, 0, 160)},
                           {{{36, 44}, {60, 62}, {34, 62}}, rgba(0, 0, 220)},
                           Crossing};
  if (SUCCEEDED(Result))
    Result = colorFrame(F, Target);
  if (SUCCEEDED(Result))
    Result = F.as(List5);
  if (SUCCEEDED(Result))
    Result = triangles(F, Tris, VB);
  if (FAILED(Result))
    return Result;
  F->SetPipelineState(Pipeline.Get());
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  F->IASetVertexBuffers(0, 1, &VB);
  shadedDraws(F, List5.Get(),
              {D3D12_SHADING_RATE_2X2, D3D12_SHADING_RATE_4X4,
               D3D12_SHADING_RATE_1X2, D3D12_SHADING_RATE_2X1,
               D3D12_SHADING_RATE_2X4, D3D12_SHADING_RATE_2X2},
              UINT(Tris.size()), 3);
  Result = F.readTexture(Target, D3D12_RESOURCE_STATE_RENDER_TARGET, "color");
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

// Thin, subpixel and viewport-crossing triangles for conservative
// rasterization.
const std::vector<Tri> ConservativeTris = {
    {{{2, 2}, {60, 5}, {2, 3}}, rgba(255, 64, 64)},
    {{{40.2f, 40.1f}, {40.8f, 40.3f}, {40.4f, 40.9f}}, rgba(64, 255, 64)},
    {{{5, 10}, {30, 20}, {12, 40}}, rgba(64, 64, 255)},
    {{{50.5f, 8.25f}, {51.25f, 30}, {50.75f, 30}}, rgba(255, 255, 64)},
    {{{8.5f, 50.5f}, {24.5f, 44.5f}, {9.5f, 60.5f}}, rgba(255, 64, 255)},
    Crossing};

// conservative: tier 3 conservative rasterization with SV_InnerCoverage.
HRESULT conservative(Context &Ctx, std::vector<Output> &Outputs) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc;
  HRESULT Result = w4Desc(Ctx, L"FlatVS", L"InnerPS", Desc);
  Desc.RasterizerState.ConservativeRaster =
      D3D12_CONSERVATIVE_RASTERIZATION_MODE_ON;
  ComPtr<ID3D12PipelineState> Pipeline;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Pipeline);
  Frame F(Ctx, Outputs);
  ID3D12Resource *Target = nullptr;
  D3D12_VERTEX_BUFFER_VIEW VB;
  if (SUCCEEDED(Result))
    Result = colorFrame(F, Target);
  if (SUCCEEDED(Result))
    Result = triangles(F, ConservativeTris, VB);
  if (FAILED(Result))
    return Result;
  F->SetPipelineState(Pipeline.Get());
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  F->IASetVertexBuffers(0, 1, &VB);
  F->DrawInstanced(UINT(ConservativeTris.size() * 3), 1, 0, 0);
  Result = F.readTexture(Target, D3D12_RESOURCE_STATE_RENDER_TARGET, "color");
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

// view-instancing: two views into the slices of a 2-slice array target,
// each view moving the geometry and swapping its colors.
HRESULT viewInstancing(Context &Ctx, std::vector<Output> &Outputs) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc;
  HRESULT Result = w4Desc(Ctx, L"ViewVS", L"FlatPS", Desc);
  D3D12_VIEW_INSTANCE_LOCATION Locations[2] = {{0, 0}, {0, 1}};
  D3D12_VIEW_INSTANCING_DESC Views{2, Locations,
                                   D3D12_VIEW_INSTANCING_FLAG_NONE};
  ComPtr<ID3D12PipelineState> Pipeline;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Pipeline, nullptr, nullptr, &Views);
  Frame F(Ctx, Outputs);
  ID3D12Resource *Target = nullptr;
  ComPtr<ID3D12GraphicsCommandList1> List1;
  D3D12_VERTEX_BUFFER_VIEW VB;
  if (SUCCEEDED(Result))
    Result = F.begin();
  if (SUCCEEDED(Result))
    Result = F.texture(DXGI_FORMAT_R8G8B8A8_UNORM, Size, Size, 1,
                       D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                       D3D12_RESOURCE_STATE_RENDER_TARGET, Target, 2);
  if (SUCCEEDED(Result))
    Result = F.as(List1);
  if (SUCCEEDED(Result))
    Result = triangles(F,
                       {{{{4, 4}, {40, 10}, {10, 44}}, rgba(255, 128, 0)},
                        {{{30, 30}, {56, 36}, {36, 60}}, rgba(0, 200, 255)},
                        {{{2, 50}, {20, 62}, {2, 62}}, rgba(128, 255, 64)}},
                       VB);
  if (FAILED(Result))
    return Result;
  D3D12_RENDER_TARGET_VIEW_DESC RTVDesc{};
  RTVDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  RTVDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
  RTVDesc.Texture2DArray.ArraySize = 2;
  D3D12_CPU_DESCRIPTOR_HANDLE RTV = F.rtv(0);
  Ctx.Device->CreateRenderTargetView(Target, &RTVDesc, RTV);
  F->ClearRenderTargetView(RTV, Clear, 0, nullptr);
  F->OMSetRenderTargets(1, &RTV, FALSE, nullptr);
  F->SetPipelineState(Pipeline.Get());
  List1->SetViewInstanceMask(3);
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  F->IASetVertexBuffers(0, 1, &VB);
  F->DrawInstanced(9, 1, 0, 0);
  Result = F.readTexture(Target, D3D12_RESOURCE_STATE_RENDER_TARGET, "view0");
  if (SUCCEEDED(Result))
    Result =
        F.readTexture(Target, D3D12_RESOURCE_STATE_RENDER_TARGET, "view1", 1);
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

// rov-order: overlapping triangles, in one draw and across draws, fold
// their ids into a rasterizer-ordered texture with a non-commutative hash.
HRESULT rovOrder(Context &Ctx, std::vector<Output> &Outputs) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc;
  HRESULT Result = w4Desc(Ctx, L"FlatVS", L"RovPS", Desc);
  Desc.NumRenderTargets = 0;
  Desc.RTVFormats[0] = DXGI_FORMAT_UNKNOWN;
  ComPtr<ID3D12PipelineState> Pipeline;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Pipeline);
  Frame F(Ctx, Outputs);
  ID3D12Resource *Order = nullptr;
  D3D12_VERTEX_BUFFER_VIEW VB;
  std::vector<Tri> Tris;
  for (std::uint32_t I = 0; I < 8; ++I) {
    float X = 4.0f + I * 5, Y = 2.0f + I * 3;
    Tris.push_back(
        {{{X, Y}, {X + 30, Y + 8}, {X + 6, Y + 34}}, rgba(I + 1, 0, 0)});
  }
  std::vector<std::uint32_t> Zero(Size * Size, 0);
  if (SUCCEEDED(Result))
    Result = F.begin();
  if (SUCCEEDED(Result))
    Result = F.texture(DXGI_FORMAT_R32_UINT, Size, Size, 1,
                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                       D3D12_RESOURCE_STATE_COPY_DEST, Order);
  if (SUCCEEDED(Result))
    Result =
        F.fill(Order, Zero.data(), 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  if (SUCCEEDED(Result))
    Result = triangles(F, Tris, VB);
  if (FAILED(Result))
    return Result;
  F.uav(Order, DXGI_FORMAT_R32_UINT);
  F->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
  F->SetPipelineState(Pipeline.Get());
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  F->IASetVertexBuffers(0, 1, &VB);
  F->DrawInstanced(15, 1, 0, 0);
  F->DrawInstanced(9, 1, 15, 0);
  Result = F.readTexture(Order, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "order");
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

// depth-bounds: triangles with sloped depth, then a full-target quad that
// only lands where the stored depth lies within [0.25, 0.6].
HRESULT depthBounds(Context &Ctx, std::vector<Output> &Outputs) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc, Quad;
  HRESULT Result = w4Desc(Ctx, L"FlatVS", L"FlatPS", Desc);
  if (SUCCEEDED(Result))
    Result = w4Desc(Ctx, L"FullVS", L"FlatPS", Quad);
  Desc.DSVFormat = Quad.DSVFormat = DXGI_FORMAT_D32_FLOAT;
  Desc.DepthStencilState.DepthEnable = TRUE;
  Quad.InputLayout = {};
  Quad.DepthStencilState.DepthEnable = TRUE;
  Quad.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
  Quad.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
  ComPtr<ID3D12PipelineState> Pipeline, QuadPipeline;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Pipeline);
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Quad, QuadPipeline, nullptr, nullptr, nullptr, true);
  Frame F(Ctx, Outputs);
  ID3D12Resource *Target = nullptr, *Depth = nullptr;
  ComPtr<ID3D12GraphicsCommandList1> List1;
  D3D12_VERTEX_BUFFER_VIEW VB;
  std::vector<Tri> Tris = {
      {{{2, 2}, {62, 2}, {2, 62}}, rgba(200, 0, 0), {0.0f, 0.5f, 1.0f}},
      {{{62, 8}, {62, 62}, {8, 62}}, rgba(0, 200, 0), {0.1f, 0.9f, 0.4f}},
      {{{20, 20}, {44, 24}, {28, 44}}, rgba(0, 0, 200), {0.3f, 0.3f, 0.3f}}};
  if (SUCCEEDED(Result))
    Result = colorFrame(F, Target);
  if (SUCCEEDED(Result))
    Result = F.depth(DXGI_FORMAT_D32_FLOAT, Depth);
  if (SUCCEEDED(Result))
    Result = F.as(List1);
  if (SUCCEEDED(Result))
    Result = triangles(F, Tris, VB);
  if (FAILED(Result))
    return Result;
  D3D12_CPU_DESCRIPTOR_HANDLE RTV = F.rtv(0), DSV = F.dsv();
  F->OMSetRenderTargets(1, &RTV, FALSE, &DSV);
  F->SetPipelineState(Pipeline.Get());
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  F->IASetVertexBuffers(0, 1, &VB);
  F->DrawInstanced(9, 1, 0, 0);
  F->SetPipelineState(QuadPipeline.Get());
  List1->OMSetDepthBounds(0.25f, 0.6f);
  F.constants(rgba(255, 255, 0));
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
  F->DrawInstanced(4, 1, 0, 0);
  Result = F.readTexture(Target, D3D12_RESOURCE_STATE_RENDER_TARGET, "color");
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

// tiled-null-tiles: a reserved 256x128 texture with only its first 64 KiB
// tile mapped, filled through a copy that also covers the unmapped tile,
// then sampled across both tiles.
HRESULT tiledNullTiles(Context &Ctx, std::vector<Output> &Outputs) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc;
  HRESULT Result = w4Desc(Ctx, L"FullVS", L"TiledPS", Desc);
  Desc.InputLayout = {};
  ComPtr<ID3D12PipelineState> Pipeline;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Pipeline);
  D3D12_RESOURCE_DESC TexDesc{};
  TexDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  TexDesc.Width = 256;
  TexDesc.Height = 128;
  TexDesc.DepthOrArraySize = 1;
  TexDesc.MipLevels = 1;
  TexDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  TexDesc.SampleDesc.Count = 1;
  TexDesc.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
  ComPtr<ID3D12Resource> Tiled;
  ComPtr<ID3D12Heap> Heap;
  D3D12_HEAP_DESC HeapDesc{D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES,
                           {D3D12_HEAP_TYPE_DEFAULT},
                           D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT,
                           D3D12_HEAP_FLAG_DENY_BUFFERS |
                               D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES};
  if (SUCCEEDED(Result))
    Result = check("Create reserved texture",
                   Ctx.Device->CreateReservedResource(
                       &TexDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                       IID_PPV_ARGS(&Tiled)));
  if (SUCCEEDED(Result))
    Result = check("Create tile heap",
                   Ctx.Device->CreateHeap(&HeapDesc, IID_PPV_ARGS(&Heap)));
  if (FAILED(Result))
    return Result;
  D3D12_TILED_RESOURCE_COORDINATE Coord{0, 0, 0, 0};
  D3D12_TILE_REGION_SIZE Region{1, FALSE, 0, 0, 0};
  UINT Offset = 0, Count = 1;
  D3D12_TILE_RANGE_FLAGS Flags = D3D12_TILE_RANGE_FLAG_NONE;
  Ctx.Queue->UpdateTileMappings(Tiled.Get(), 1, &Coord, &Region, Heap.Get(), 1,
                                &Flags, &Offset, &Count,
                                D3D12_TILE_MAPPING_FLAG_NONE);
  std::vector<std::uint32_t> Texels(256 * 128);
  for (UINT Y = 0; Y < 128; ++Y)
    for (UINT X = 0; X < 256; ++X)
      Texels[Y * 256 + X] = rgba((X * 7) & 255, (Y * 13) & 255, (X ^ Y) & 255);
  Frame F(Ctx, Outputs);
  ID3D12Resource *Target = nullptr;
  Result = colorFrame(F, Target);
  if (SUCCEEDED(Result))
    Result = F.fill(Tiled.Get(), Texels.data(), 4,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  if (FAILED(Result))
    return Result;
  F.srv(0, Tiled.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
  F->SetPipelineState(Pipeline.Get());
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
  F->DrawInstanced(4, 1, 0, 0);
  Result = F.readTexture(Target, D3D12_RESOURCE_STATE_RENDER_TARGET, "color");
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

// conservative-vrs: the conservative triangles shaded at 2x2 and 4x4.
HRESULT conservativeVrs(Context &Ctx, std::vector<Output> &Outputs) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc;
  HRESULT Result = w4Desc(Ctx, L"FlatVS", L"PlacePS", Desc);
  Desc.RasterizerState.ConservativeRaster =
      D3D12_CONSERVATIVE_RASTERIZATION_MODE_ON;
  ComPtr<ID3D12PipelineState> Pipeline;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Pipeline);
  Frame F(Ctx, Outputs);
  ID3D12Resource *Target = nullptr;
  ComPtr<ID3D12GraphicsCommandList5> List5;
  D3D12_VERTEX_BUFFER_VIEW VB;
  if (SUCCEEDED(Result))
    Result = colorFrame(F, Target);
  if (SUCCEEDED(Result))
    Result = F.as(List5);
  if (SUCCEEDED(Result))
    Result = triangles(F, ConservativeTris, VB);
  if (FAILED(Result))
    return Result;
  F->SetPipelineState(Pipeline.Get());
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  F->IASetVertexBuffers(0, 1, &VB);
  shadedDraws(F, List5.Get(), {D3D12_SHADING_RATE_2X2, D3D12_SHADING_RATE_4X4},
              UINT(ConservativeTris.size()), 3);
  Result = F.readTexture(Target, D3D12_RESOURCE_STATE_RENDER_TARGET, "color");
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

// conservative-msaa-depth: overlapping conservative triangles, each at its
// own depth, into a 4x depth buffer, whose samples a second pass reads into
// a float target. The depths are flat because FeMe interpolates sloped
// depth barycentrically where stock evaluates a plane equation, so sloped
// sample depths differ in their last bits (deferred to W7).
HRESULT conservativeMsaaDepth(Context &Ctx, std::vector<Output> &Outputs) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc, Read;
  HRESULT Result = w4Desc(Ctx, L"FlatVS", nullptr, Desc);
  if (SUCCEEDED(Result))
    Result = w4Desc(Ctx, L"FullVS", L"SamplesPS", Read);
  Desc.RasterizerState.ConservativeRaster =
      D3D12_CONSERVATIVE_RASTERIZATION_MODE_ON;
  Desc.NumRenderTargets = 0;
  Desc.RTVFormats[0] = DXGI_FORMAT_UNKNOWN;
  Desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
  Desc.DepthStencilState.DepthEnable = TRUE;
  Desc.SampleDesc.Count = 4;
  Read.InputLayout = {};
  Read.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
  ComPtr<ID3D12PipelineState> Pipeline, ReadPipeline;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Pipeline);
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Read, ReadPipeline);
  Frame F(Ctx, Outputs);
  ID3D12Resource *Target = nullptr, *Depth = nullptr;
  D3D12_VERTEX_BUFFER_VIEW VB;
  std::vector<Tri> Tris = ConservativeTris;
  for (size_t I = 0; I < Tris.size(); ++I)
    for (float &Z : Tris[I].Z)
      Z = 0.7f - 0.1f * float(I);
  if (SUCCEEDED(Result))
    Result = F.begin();
  if (SUCCEEDED(Result))
    Result = F.target(DXGI_FORMAT_R32G32B32A32_FLOAT, 0, Black, Target);
  if (SUCCEEDED(Result))
    Result =
        F.depth(DXGI_FORMAT_R32_TYPELESS, Depth, 4, 0, DXGI_FORMAT_D32_FLOAT);
  if (SUCCEEDED(Result))
    Result = triangles(F, Tris, VB);
  if (FAILED(Result))
    return Result;
  D3D12_CPU_DESCRIPTOR_HANDLE RTV = F.rtv(0), DSV = F.dsv();
  F->OMSetRenderTargets(0, nullptr, FALSE, &DSV);
  F->SetPipelineState(Pipeline.Get());
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  F->IASetVertexBuffers(0, 1, &VB);
  F->DrawInstanced(UINT(Tris.size() * 3), 1, 0, 0);
  F.transition(Depth, D3D12_RESOURCE_STATE_DEPTH_WRITE,
               D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  F.srv(1, Depth, DXGI_FORMAT_R32_FLOAT, true);
  F->OMSetRenderTargets(1, &RTV, FALSE, nullptr);
  F->SetPipelineState(ReadPipeline.Get());
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
  F->DrawInstanced(4, 1, 0, 0);
  Result = F.readTexture(Target, D3D12_RESOURCE_STATE_RENDER_TARGET, "samples");
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

// lines-vrs: lines at several angles, one leaving the viewport, shaded at
// 2x2 and 4x4.
HRESULT linesVrs(Context &Ctx, std::vector<Output> &Outputs) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc;
  HRESULT Result = w4Desc(Ctx, L"FlatVS", L"PlacePS", Desc);
  Desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
  ComPtr<ID3D12PipelineState> Pipeline;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Pipeline);
  Frame F(Ctx, Outputs);
  ID3D12Resource *Target = nullptr;
  ComPtr<ID3D12GraphicsCommandList5> List5;
  D3D12_VERTEX_BUFFER_VIEW VB;
  const float Lines[][4] = {
      {2.5f, 3.5f, 60.5f, 9.5f},      {4.5f, 6.5f, 12.5f, 60.5f},
      {8.25f, 30.75f, 55.5f, 52.25f}, {60, 40, 20, 62},
      {32.5f, 2.5f, 32.5f, 28.5f},    {40, 30, 120, -20}};
  std::vector<ColorVertex> V;
  std::uint32_t Blue = 30;
  for (const auto &L : Lines) {
    V.push_back({L[0], L[1], 0.5f, rgba(0, 0, Blue)});
    V.push_back({L[2], L[3], 0.5f, rgba(0, 0, Blue)});
    Blue += 35;
  }
  if (SUCCEEDED(Result))
    Result = colorFrame(F, Target);
  if (SUCCEEDED(Result))
    Result = F.as(List5);
  if (SUCCEEDED(Result))
    Result = vertices(F, V, VB);
  if (FAILED(Result))
    return Result;
  F->SetPipelineState(Pipeline.Get());
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_LINELIST);
  F->IASetVertexBuffers(0, 1, &VB);
  shadedDraws(F, List5.Get(), {D3D12_SHADING_RATE_2X2, D3D12_SHADING_RATE_4X4},
              UINT(std::size(Lines)), 2);
  Result = F.readTexture(Target, D3D12_RESOURCE_STATE_RENDER_TARGET, "color");
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

// stencil-coarse: over a stencil cleared to 1, overlapping triangles
// increment the stencil, two at full rate and two under 2x2 coarse
// shading. Full-target quads at full rate then test for stencils of 3 and
// 0, and a last quad at 2x2, scissored to the right quarter, for 2.
HRESULT stencilCoarse(Context &Ctx, std::vector<Output> &Outputs) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc, Quad;
  HRESULT Result = w4Desc(Ctx, L"FlatVS", L"PlacePS", Desc);
  if (SUCCEEDED(Result))
    Result = w4Desc(Ctx, L"FullVS", L"FlatPS", Quad);
  Desc.DSVFormat = Quad.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
  D3D12_DEPTH_STENCIL_DESC &S = Desc.DepthStencilState;
  S.StencilEnable = TRUE;
  S.StencilReadMask = S.StencilWriteMask = 0xff;
  S.FrontFace =
      S.BackFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                    D3D12_STENCIL_OP_INCR_SAT, D3D12_COMPARISON_FUNC_ALWAYS};
  Quad.InputLayout = {};
  Quad.DepthStencilState = S;
  Quad.DepthStencilState.FrontFace = Quad.DepthStencilState.BackFace = {
      D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
      D3D12_COMPARISON_FUNC_EQUAL};
  ComPtr<ID3D12PipelineState> Pipeline, QuadPipeline;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Pipeline);
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Quad, QuadPipeline);
  Frame F(Ctx, Outputs);
  ID3D12Resource *Target = nullptr, *Depth = nullptr;
  ComPtr<ID3D12GraphicsCommandList5> List5;
  D3D12_VERTEX_BUFFER_VIEW VB;
  std::vector<Tri> Tris = {
      {{{3, 3}, {50, 9}, {9, 50}}, rgba(0, 0, 60)},
      {{{60, 5}, {57, 61}, {13, 21}}, rgba(0, 0, 120)},
      {{{5, 61}, {33, 7}, {61, 57}}, rgba(0, 0, 180)},
      {{{20.5f, 20.5f}, {43.5f, 22.5f}, {30.5f, 45.5f}}, rgba(0, 0, 240)}};
  if (SUCCEEDED(Result))
    Result = colorFrame(F, Target);
  if (SUCCEEDED(Result))
    Result = F.depth(DXGI_FORMAT_D24_UNORM_S8_UINT, Depth, 1, 1);
  if (SUCCEEDED(Result))
    Result = F.as(List5);
  if (SUCCEEDED(Result))
    Result = triangles(F, Tris, VB);
  if (FAILED(Result))
    return Result;
  D3D12_CPU_DESCRIPTOR_HANDLE RTV = F.rtv(0), DSV = F.dsv();
  F->OMSetRenderTargets(1, &RTV, FALSE, &DSV);
  F->SetPipelineState(Pipeline.Get());
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  F->IASetVertexBuffers(0, 1, &VB);
  shadedDraws(F, List5.Get(), {D3D12_SHADING_RATE_1X1}, 1, 6);
  List5->RSSetShadingRate(D3D12_SHADING_RATE_2X2, nullptr);
  F->DrawInstanced(6, 1, 6, 0);
  F->SetPipelineState(QuadPipeline.Get());
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
  List5->RSSetShadingRate(D3D12_SHADING_RATE_1X1, nullptr);
  const std::pair<UINT, std::uint32_t> Passes[] = {{3, rgba(200, 0, 255)},
                                                   {0, rgba(0, 255, 160)}};
  for (auto [Ref, Color] : Passes) {
    F->OMSetStencilRef(Ref);
    F.constants(Color);
    F->DrawInstanced(4, 1, 0, 0);
  }
  D3D12_RECT Right{48, 0, LONG(Size), LONG(Size)};
  F->RSSetScissorRects(1, &Right);
  List5->RSSetShadingRate(D3D12_SHADING_RATE_2X2, nullptr);
  F->OMSetStencilRef(2);
  F.constants(rgba(255, 220, 0));
  F->DrawInstanced(4, 1, 0, 0);
  Result = F.readTexture(Target, D3D12_RESOURCE_STATE_RENDER_TARGET, "color");
  if (SUCCEEDED(Result))
    Result =
        F.readTexture(Depth, D3D12_RESOURCE_STATE_DEPTH_WRITE, "stencil", 1);
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

//===----------------------------------------------------------------------===//
// W6 scenes, built from GraphicsCorpusW6.hlsl with the W6 root.
//===----------------------------------------------------------------------===//

enum : UINT { AlbedoSlot, IdsSlot, ShadowSlot, MipsSlot };
enum : UINT { FilteredSlot = W6SRVs, VisibilitySlot, CountsSlot, SamplesSlot };

void draw(Frame &F, ID3D12PipelineState *Pipeline,
          const D3D12_VERTEX_BUFFER_VIEW &VB, UINT Vertices) {
  F->SetPipelineState(Pipeline);
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  F->IASetVertexBuffers(0, 1, &VB);
  F->DrawInstanced(Vertices, 1, 0, 0);
}

void uavAt(Frame &F, Context &Ctx, UINT Slot, ID3D12Resource *Resource,
           const D3D12_UNORDERED_ACCESS_VIEW_DESC &View) {
  Ctx.Device->CreateUnorderedAccessView(Resource, nullptr, &View, F.view(Slot));
}

D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc(DXGI_FORMAT Format,
                                         D3D12_UAV_DIMENSION Dimension) {
  D3D12_UNORDERED_ACCESS_VIEW_DESC View{};
  View.Format = Format;
  View.ViewDimension = Dimension;
  return View;
}

// display-formats: the display formats stock reports for swap chains (W6
// row A5) as off-screen targets of one draw: an SRGB view of an RGBA8
// target, BGRA8, RGB10A2 and RGBA16F with values outside [0, 1].
HRESULT displayFormats(Context &Ctx, std::vector<Output> &Outputs) {
  const DXGI_FORMAT Resources[] = {
      DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM,
      DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT};
  const DXGI_FORMAT Views[] = {
      DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM,
      DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT};
  const char *Names[] = {"srgb", "bgra", "rgb10a2", "rgba16f"};
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc;
  HRESULT Result = w4Desc(Ctx, L"FlatVS", L"DisplayPS", Desc);
  Desc.NumRenderTargets = 4;
  std::copy(std::begin(Views), std::end(Views), Desc.RTVFormats);
  ComPtr<ID3D12PipelineState> Pipeline;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Pipeline);
  Frame F(Ctx, Outputs);
  if (SUCCEEDED(Result))
    Result = F.begin();
  ID3D12Resource *Targets[4] = {};
  for (UINT I = 0; I < 4 && SUCCEEDED(Result); ++I) {
    Result = F.texture(Resources[I], Size, Size, 1,
                       D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                       D3D12_RESOURCE_STATE_RENDER_TARGET, Targets[I]);
    if (SUCCEEDED(Result))
      F.targetView(I, Targets[I], Views[I], Clear);
  }
  const std::vector<Tri> Tris = {
      {{{2, 2}, {62, 8}, {10, 60}}, rgba(255, 64, 16)},
      {{{60, 4}, {58, 62}, {6, 40}}, rgba(16, 200, 120, 128)},
      {{{20, 20}, {44, 24}, {30, 50}}, rgba(90, 30, 250, 40)},
      {{{0, 64}, {64, 64}, {32, 34}}, rgba(240, 240, 10, 200)}};
  D3D12_VERTEX_BUFFER_VIEW VB;
  if (SUCCEEDED(Result))
    Result = triangles(F, Tris, VB);
  if (FAILED(Result))
    return Result;
  D3D12_CPU_DESCRIPTOR_HANDLE RTV = F.rtv(0);
  F->OMSetRenderTargets(4, &RTV, TRUE, nullptr);
  draw(F, Pipeline.Get(), VB, UINT(3 * Tris.size()));
  for (UINT I = 0; I < 4 && SUCCEEDED(Result); ++I)
    Result =
        F.readTexture(Targets[I], D3D12_RESOURCE_STATE_RENDER_TARGET, Names[I]);
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

// layout-deferred: a G-buffer pass into targets created in their layouts
// (an albedo castable to SRGB and R32_UINT, and an R32_UINT id target),
// enhanced barriers to the shader-resource layout, then a wave-size-range
// compute filter that reads the albedo through a relaxed-cast R32_UINT view,
// packs and unpacks bytes, synchronizes through groupshared memory and the
// UAV with SM 6.8 barriers, and writes an RGBA8 texture through an R32_UINT
// UAV. Every output is read back from the copy-source layout.
HRESULT layoutDeferred(Context &Ctx, std::vector<Output> &Outputs) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc;
  HRESULT Result = w4Desc(Ctx, L"FlatVS", L"GBufferPS", Desc);
  Desc.NumRenderTargets = 2;
  Desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
  Desc.RTVFormats[1] = DXGI_FORMAT_R32_UINT;
  ComPtr<ID3D12PipelineState> Pipeline, Filter;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Pipeline);
  if (SUCCEEDED(Result))
    Result = Ctx.compute(L"FilterCS", Filter);
  Frame F(Ctx, Outputs);
  if (SUCCEEDED(Result))
    Result = F.begin();
  ID3D12Resource *Albedo = nullptr, *Ids = nullptr, *Filtered = nullptr;
  if (SUCCEEDED(Result))
    Result = F.layoutTexture(
        DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
        D3D12_BARRIER_LAYOUT_RENDER_TARGET,
        {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R32_UINT}, Albedo);
  if (SUCCEEDED(Result))
    Result = F.layoutTexture(DXGI_FORMAT_R32_UINT,
                             D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                             D3D12_BARRIER_LAYOUT_RENDER_TARGET, {}, Ids);
  if (SUCCEEDED(Result))
    Result = F.layoutTexture(DXGI_FORMAT_R8G8B8A8_UNORM,
                             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                             D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS,
                             {DXGI_FORMAT_R32_UINT}, Filtered);
  const std::vector<Tri> Tris = {
      {{{0, 0}, {64, 0}, {0, 64}}, rgba(200, 40, 90), {0.705f, 0.705f, 0.705f}},
      {{{64, 4}, {60, 64}, {8, 52}},
       rgba(30, 220, 150),
       {0.915f, 0.915f, 0.915f}},
      {{{16, 10}, {50, 30}, {22, 58}},
       rgba(250, 250, 20),
       {0.625f, 0.625f, 0.625f}}};
  D3D12_VERTEX_BUFFER_VIEW VB;
  if (SUCCEEDED(Result))
    Result = triangles(F, Tris, VB);
  if (FAILED(Result))
    return Result;
  const float Seven[4] = {7, 0, 0, 0};
  F.targetView(0, Albedo, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, Clear);
  F.targetView(1, Ids, DXGI_FORMAT_UNKNOWN, Seven);
  D3D12_CPU_DESCRIPTOR_HANDLE RTV = F.rtv(0);
  F->OMSetRenderTargets(2, &RTV, TRUE, nullptr);
  draw(F, Pipeline.Get(), VB, UINT(3 * Tris.size()));
  for (ID3D12Resource *Target : {Albedo, Ids})
    F.barrier(Target, D3D12_BARRIER_SYNC_RENDER_TARGET,
              D3D12_BARRIER_SYNC_COMPUTE_SHADING,
              D3D12_BARRIER_ACCESS_RENDER_TARGET,
              D3D12_BARRIER_ACCESS_SHADER_RESOURCE,
              D3D12_BARRIER_LAYOUT_RENDER_TARGET,
              D3D12_BARRIER_LAYOUT_SHADER_RESOURCE);
  F.srv(AlbedoSlot, Albedo, DXGI_FORMAT_R32_UINT);
  F.srv(IdsSlot, Ids, DXGI_FORMAT_R32_UINT);
  uavAt(F, Ctx, FilteredSlot, Filtered,
        uavDesc(DXGI_FORMAT_R32_UINT, D3D12_UAV_DIMENSION_TEXTURE2D));
  F->SetPipelineState(Filter.Get());
  F->Dispatch(Size / 8, Size / 8, 1);
  F.barrier(
      Filtered, D3D12_BARRIER_SYNC_COMPUTE_SHADING, D3D12_BARRIER_SYNC_COPY,
      D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, D3D12_BARRIER_ACCESS_COPY_SOURCE,
      D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS, D3D12_BARRIER_LAYOUT_COPY_SOURCE);
  for (ID3D12Resource *Target : {Albedo, Ids})
    F.barrier(
        Target, D3D12_BARRIER_SYNC_COMPUTE_SHADING, D3D12_BARRIER_SYNC_COPY,
        D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_ACCESS_COPY_SOURCE,
        D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, D3D12_BARRIER_LAYOUT_COPY_SOURCE);
  Result = F.readTexture(Albedo, D3D12_RESOURCE_STATE_COPY_SOURCE, "albedo");
  if (SUCCEEDED(Result))
    Result = F.readTexture(Ids, D3D12_RESOURCE_STATE_COPY_SOURCE, "ids");
  if (SUCCEEDED(Result))
    Result =
        F.readTexture(Filtered, D3D12_RESOURCE_STATE_COPY_SOURCE, "filtered");
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

// heap-materials: each triangle's material picks a texture and a sampler
// (wrap or mirror) from the descriptor heaps by a non-uniform index, raw
// gathers use dynamic offsets outside [-8, 7], and quad votes mark texture
// edges and quads with helper lanes.
HRESULT heapMaterials(Context &Ctx, std::vector<Output> &Outputs) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc;
  HRESULT Result = w4Desc(Ctx, L"FlatVS", L"MaterialPS", Desc);
  ComPtr<ID3D12PipelineState> Pipeline;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Pipeline);
  Frame F(Ctx, Outputs);
  ID3D12Resource *Target = nullptr;
  if (SUCCEEDED(Result))
    Result = colorFrame(F, Target);
  constexpr UINT Side = 16;
  for (UINT M = 0; M < 5 && SUCCEEDED(Result); ++M) {
    std::vector<std::uint32_t> Texels(Side * Side);
    for (UINT Y = 0; Y < Side; ++Y)
      for (UINT X = 0; X < Side; ++X)
        Texels[Y * Side + X] =
            M == 4 ? X * 2654435761u ^ Y * 40503u
                   : rgba(X * 16 + M * 3,
                          (((X >> (M & 1)) ^ (Y >> (M >> 1))) & 1) ? 230 : 20,
                          Y * 16 + M * 4);
    DXGI_FORMAT Format =
        M == 4 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R8G8B8A8_UNORM;
    ID3D12Resource *Texture = nullptr;
    Result = F.texture(Format, Side, Side, 1, D3D12_RESOURCE_FLAG_NONE,
                       D3D12_RESOURCE_STATE_COPY_DEST, Texture);
    if (SUCCEEDED(Result))
      Result = F.fill(Texture, Texels.data(), 4,
                      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (SUCCEEDED(Result))
      F.srv(W6Indexed + M, Texture, Format);
  }
  const std::vector<Tri> Tris = {
      {{{0, 0}, {64, 0}, {0, 64}}, rgba(255, 0, 0, 0)},
      {{{64, 0}, {64, 64}, {0, 64}}, rgba(0, 0, 255, 1)},
      {{{10, 30}, {40, 6}, {58, 44}}, rgba(0, 255, 0, 2)},
      {{{4, 62}, {28, 20}, {36, 63}}, rgba(255, 255, 0, 3)}};
  D3D12_VERTEX_BUFFER_VIEW VB;
  if (SUCCEEDED(Result))
    Result = triangles(F, Tris, VB);
  if (FAILED(Result))
    return Result;
  draw(F, Pipeline.Get(), VB, UINT(3 * Tris.size()));
  Result = F.readTexture(Target, D3D12_RESOURCE_STATE_RENDER_TARGET, "color");
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

// visibility-atomics: overlapping flat-depth triangles build a 64-bit
// visibility buffer in a typed R32G32_UINT UAV with InterlockedMin, count
// their pixels with 64-bit raw atomics, and record themselves with a float
// bitwise compare-store.
HRESULT visibilityAtomics(Context &Ctx, std::vector<Output> &Outputs) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc;
  HRESULT Result = w4Desc(Ctx, L"FlatVS", L"VisibilityPS", Desc);
  ComPtr<ID3D12PipelineState> Pipeline;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Pipeline);
  Frame F(Ctx, Outputs);
  ID3D12Resource *Target = nullptr, *Visibility = nullptr, *Counts = nullptr;
  if (SUCCEEDED(Result))
    Result = colorFrame(F, Target);
  if (SUCCEEDED(Result))
    Result = F.texture(DXGI_FORMAT_R32G32_UINT, Size, Size, 1,
                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                       D3D12_RESOURCE_STATE_COPY_DEST, Visibility);
  std::vector<std::uint64_t> Far(Size * Size, ~std::uint64_t(0));
  if (SUCCEEDED(Result))
    Result = F.fill(Visibility, Far.data(), 8,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  constexpr UINT CountBytes = 320;
  if (SUCCEEDED(Result))
    Result = F.buffer(CountBytes, D3D12_HEAP_TYPE_DEFAULT,
                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS, Counts,
                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  const std::vector<Tri> Tris = {
      {{{0, 0}, {60, 4}, {6, 58}}, rgba(220, 30, 30, 0), {0.6f, 0.6f, 0.6f}},
      {{{64, 0}, {62, 62}, {4, 30}}, rgba(30, 220, 30, 1), {0.3f, 0.3f, 0.3f}},
      {{{2, 64}, {40, 10}, {64, 56}},
       rgba(30, 30, 220, 2),
       {0.45f, 0.45f, 0.45f}},
      {{{20, 20}, {44, 22}, {30, 46}},
       rgba(200, 200, 40, 3),
       {0.8f, 0.8f, 0.8f}},
      {{{8, 40}, {24, 34}, {14, 62}},
       rgba(40, 200, 200, 4),
       {0.2f, 0.2f, 0.2f}}};
  D3D12_VERTEX_BUFFER_VIEW VB;
  if (SUCCEEDED(Result))
    Result = triangles(F, Tris, VB);
  if (FAILED(Result))
    return Result;
  uavAt(F, Ctx, VisibilitySlot, Visibility,
        uavDesc(DXGI_FORMAT_R32G32_UINT, D3D12_UAV_DIMENSION_TEXTURE2D));
  D3D12_UNORDERED_ACCESS_VIEW_DESC Raw =
      uavDesc(DXGI_FORMAT_R32_TYPELESS, D3D12_UAV_DIMENSION_BUFFER);
  Raw.Buffer.NumElements = CountBytes / 4;
  Raw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
  uavAt(F, Ctx, CountsSlot, Counts, Raw);
  draw(F, Pipeline.Get(), VB, UINT(3 * Tris.size()));
  Result = F.readTexture(Target, D3D12_RESOURCE_STATE_RENDER_TARGET, "color");
  if (SUCCEEDED(Result))
    Result = F.readTexture(Visibility, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                           "visibility");
  if (SUCCEEDED(Result))
    Result = F.readBuffer(Counts, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                          CountBytes, "counts");
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

// msaa-uav: angled triangles into a 4x target that is also a UAV; a compute
// pass rewrites every sample through RWTexture2DMS before the resolve.
HRESULT msaaUav(Context &Ctx, std::vector<Output> &Outputs) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc;
  HRESULT Result = w4Desc(Ctx, L"FlatVS", L"FlatPS", Desc);
  Desc.SampleDesc.Count = 4;
  Desc.RasterizerState.MultisampleEnable = TRUE;
  ComPtr<ID3D12PipelineState> Pipeline, Tint;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Pipeline);
  if (SUCCEEDED(Result))
    Result = Ctx.compute(L"SampleTintCS", Tint);
  Frame F(Ctx, Outputs);
  if (SUCCEEDED(Result))
    Result = F.begin();
  ID3D12Resource *Target = nullptr, *Resolved = nullptr;
  if (SUCCEEDED(Result))
    Result = F.texture(DXGI_FORMAT_R8G8B8A8_UNORM, Size, Size, 4,
                       D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                       D3D12_RESOURCE_STATE_RENDER_TARGET, Target);
  if (SUCCEEDED(Result))
    Result = F.texture(DXGI_FORMAT_R8G8B8A8_UNORM, Size, Size, 1,
                       D3D12_RESOURCE_FLAG_NONE,
                       D3D12_RESOURCE_STATE_RESOLVE_DEST, Resolved);
  const std::vector<Tri> Tris = {
      {{{2, 3}, {61, 13}, {9, 59}}, rgba(255, 60, 0)},
      {{{32, 1}, {63, 50}, {20, 62}}, rgba(0, 200, 90)},
      {{{63, 33}, {1, 29}, {1, 37}}, rgba(40, 80, 255)},
      {{{12, 12}, {20, 13}, {14, 21}}, rgba(255, 255, 255)}};
  D3D12_VERTEX_BUFFER_VIEW VB;
  if (SUCCEEDED(Result))
    Result = triangles(F, Tris, VB);
  if (FAILED(Result))
    return Result;
  F.targetView(0, Target, DXGI_FORMAT_UNKNOWN, Black);
  D3D12_CPU_DESCRIPTOR_HANDLE RTV = F.rtv(0);
  F->OMSetRenderTargets(1, &RTV, FALSE, nullptr);
  draw(F, Pipeline.Get(), VB, UINT(3 * Tris.size()));
  F.transition(Target, D3D12_RESOURCE_STATE_RENDER_TARGET,
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  uavAt(F, Ctx, SamplesSlot, Target,
        uavDesc(DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_UAV_DIMENSION_TEXTURE2DMS));
  F->SetPipelineState(Tint.Get());
  F->Dispatch(Size / 8, Size / 8, 1);
  F.transition(Target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
               D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
  F->ResolveSubresource(Resolved, 0, Target, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
  Result =
      F.readTexture(Resolved, D3D12_RESOURCE_STATE_RESOLVE_DEST, "resolved");
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

// shadow-start: occluders render a shadow map created in the depth-write
// layout; an enhanced barrier moves it to the shader-resource layout, where
// indexed instanced receiver quads, placed by SV_StartVertexLocation and
// SV_StartInstanceLocation, compare against it with SampleCmpBias,
// SampleCmpLevel at a dynamic offset and SampleCmpGrad.
HRESULT shadowStart(Context &Ctx, std::vector<Output> &Outputs) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Occluder, Receiver;
  HRESULT Result = w4Desc(Ctx, L"FlatVS", nullptr, Occluder);
  Occluder.NumRenderTargets = 0;
  Occluder.RTVFormats[0] = DXGI_FORMAT_UNKNOWN;
  Occluder.DSVFormat = DXGI_FORMAT_D32_FLOAT;
  Occluder.DepthStencilState.DepthEnable = TRUE;
  if (SUCCEEDED(Result))
    Result = w4Desc(Ctx, L"ReceiverVS", L"ReceiverPS", Receiver);
  ComPtr<ID3D12PipelineState> OccluderPipeline, ReceiverPipeline;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Occluder, OccluderPipeline);
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Receiver, ReceiverPipeline);
  Frame F(Ctx, Outputs);
  ID3D12Resource *Target = nullptr, *Shadow = nullptr;
  if (SUCCEEDED(Result))
    Result = colorFrame(F, Target);
  D3D12_CLEAR_VALUE Far{DXGI_FORMAT_D32_FLOAT};
  Far.DepthStencil.Depth = 1.0f;
  if (SUCCEEDED(Result))
    Result = F.layoutTexture(
        DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
        D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE, {}, Shadow, &Far);
  const std::vector<Tri> Occluders = {
      {{{0, 0}, {48, 0}, {0, 40}}, rgba(0, 0, 0), {0.4f, 0.4f, 0.4f}},
      {{{64, 10}, {64, 64}, {14, 64}}, rgba(0, 0, 0), {0.6f, 0.6f, 0.6f}},
      {{{20, 24}, {44, 30}, {26, 48}}, rgba(0, 0, 0), {0.8f, 0.8f, 0.8f}}};
  D3D12_VERTEX_BUFFER_VIEW OccluderVB, ReceiverVB;
  D3D12_INDEX_BUFFER_VIEW IB;
  if (SUCCEEDED(Result))
    Result = triangles(F, Occluders, OccluderVB);
  // Four receiver quads of 16x16 pixels, each with its own color and
  // reference depth, selected by the base vertex.
  std::vector<ColorVertex> Quads;
  const float Refs[] = {0.3f, 0.5f, 0.7f, 0.9f};
  for (UINT Q = 0; Q < 4; ++Q)
    for (UINT V = 0; V < 4; ++V)
      Quads.push_back({float(V & 1) * 16, float(V >> 1) * 16, Refs[Q],
                       rgba(255 - Q * 60, 40 + Q * 50, 100)});
  if (SUCCEEDED(Result))
    Result = vertices(F, Quads, ReceiverVB);
  if (SUCCEEDED(Result))
    Result = indices(F, {0, 1, 2, 1, 3, 2}, IB);
  if (FAILED(Result))
    return Result;
  D3D12_DEPTH_STENCIL_VIEW_DESC DSV{DXGI_FORMAT_D32_FLOAT,
                                    D3D12_DSV_DIMENSION_TEXTURE2D};
  Ctx.Device->CreateDepthStencilView(Shadow, &DSV, F.dsv());
  D3D12_CPU_DESCRIPTOR_HANDLE DSVHandle = F.dsv();
  F->ClearDepthStencilView(DSVHandle, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0,
                           nullptr);
  F->OMSetRenderTargets(0, nullptr, FALSE, &DSVHandle);
  draw(F, OccluderPipeline.Get(), OccluderVB, UINT(3 * Occluders.size()));
  F.barrier(Shadow, D3D12_BARRIER_SYNC_DEPTH_STENCIL,
            D3D12_BARRIER_SYNC_PIXEL_SHADING,
            D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE,
            D3D12_BARRIER_ACCESS_SHADER_RESOURCE,
            D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE,
            D3D12_BARRIER_LAYOUT_SHADER_RESOURCE);
  F.srv(ShadowSlot, Shadow, DXGI_FORMAT_R32_FLOAT);
  D3D12_CPU_DESCRIPTOR_HANDLE RTV = F.rtv(0);
  F->OMSetRenderTargets(1, &RTV, FALSE, nullptr);
  F.constants(11, std::uint32_t(-13));
  F->SetPipelineState(ReceiverPipeline.Get());
  F->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  F->IASetVertexBuffers(0, 1, &ReceiverVB);
  F->IASetIndexBuffer(&IB);
  F->DrawIndexedInstanced(6, 2, 0, 0, 0);
  F->DrawIndexedInstanced(6, 2, 0, 4, 2);
  F->DrawIndexedInstanced(6, 3, 0, 8, 1);
  F->DrawIndexedInstanced(6, 1, 0, 12, 0);
  F.barrier(
      Shadow, D3D12_BARRIER_SYNC_PIXEL_SHADING, D3D12_BARRIER_SYNC_COPY,
      D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_ACCESS_COPY_SOURCE,
      D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, D3D12_BARRIER_LAYOUT_COPY_SOURCE);
  Result = F.readTexture(Target, D3D12_RESOURCE_STATE_RENDER_TARGET, "color");
  if (SUCCEEDED(Result))
    Result = F.readTexture(Shadow, D3D12_RESOURCE_STATE_COPY_SOURCE, "shadow");
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}

// mesh-derivatives: an amplification group and a mesh group of 4x4 threads
// take fine and coarse derivatives, implicit-LOD samples and
// CalculateLevelOfDetail of a mipped texture at one, two and four texels per
// thread, and draw a cell colored by them per mesh thread.
HRESULT meshDerivatives(Context &Ctx, std::vector<Output> &Outputs) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC Desc = Ctx.baseDesc();
  D3D12_SHADER_BYTECODE AS{}, MS{};
  HRESULT Result = Ctx.shader(L"DerivAS", AS);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(L"DerivMS", MS);
  if (SUCCEEDED(Result))
    Result = Ctx.shader(L"FlatPS", Desc.PS);
  ComPtr<ID3D12PipelineState> Pipeline;
  if (SUCCEEDED(Result))
    Result = Ctx.pipeline(Desc, Pipeline, &AS, &MS);
  Frame F(Ctx, Outputs);
  ID3D12Resource *Target = nullptr, *Mips = nullptr;
  ComPtr<ID3D12GraphicsCommandList6> List6;
  if (SUCCEEDED(Result))
    Result = colorFrame(F, Target);
  if (SUCCEEDED(Result))
    Result = F.as(List6);
  constexpr UINT16 Levels = 5;
  if (SUCCEEDED(Result))
    Result = F.texture(DXGI_FORMAT_R8G8B8A8_UNORM, 16, 16, 1,
                       D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST,
                       Mips, 1, Levels);
  for (UINT M = 0; M < Levels && SUCCEEDED(Result); ++M) {
    UINT Side = 16 >> M;
    std::vector<std::uint32_t> Texels(Side * Side);
    for (UINT Y = 0; Y < Side; ++Y)
      for (UINT X = 0; X < Side; ++X)
        Texels[Y * Side + X] =
            rgba(M * 50 + X * 3, (X + Y) * 7 + M * 20, M * 60 + Y);
    Result =
        F.fill(Mips, Texels.data(), 4,
               M + 1 < Levels ? D3D12_RESOURCE_STATE_COPY_DEST
                              : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
               M);
  }
  if (FAILED(Result))
    return Result;
  D3D12_SHADER_RESOURCE_VIEW_DESC View{};
  View.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  View.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  View.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  View.Texture2D.MipLevels = Levels;
  Ctx.Device->CreateShaderResourceView(Mips, &View, F.view(MipsSlot));
  F->SetPipelineState(Pipeline.Get());
  List6->DispatchMesh(1, 1, 1);
  Result = F.readTexture(Target, D3D12_RESOURCE_STATE_RENDER_TARGET, "color");
  if (SUCCEEDED(Result))
    Result = F.submit();
  return Result;
}
std::uint64_t fnv1a(const std::vector<std::uint8_t> &Bytes) {
  std::uint64_t Hash = 0xcbf29ce484222325ull;
  for (std::uint8_t B : Bytes)
    Hash = (Hash ^ B) * 0x100000001b3ull;
  return Hash;
}

struct Scene {
  const char *Name;
  HRESULT (*Render)(Context &, std::vector<Output> &);
  // The smallest number of distinct texels (or words) each image output
  // must hold, so a blank or uniform render cannot become a golden.
  size_t MinDistinct;
};

const Scene Scenes[] = {{"textured-mesh", texturedMesh, 64},
                        {"msaa-resolve", msaaResolve, 32},
                        {"gs-stream-output", gsStreamOutput, 2},
                        {"tessellation", tessellation, 32},
                        {"instancing", instancing, 8},
                        {"deferred", deferred, 3},
                        {"stencil-mask", stencilMask, 3},
                        {"indirect-draw", indirectDraw, 16}};

struct Golden {
  const char *Scene;
  const char *Output;
  std::uint64_t Hash;
};

// Hashes captured from stock WARP with --reference-graphics-corpus.
const Golden Goldens[] = {
    {"textured-mesh", "color", 0xb419d930a92e854cull},
    {"msaa-resolve", "resolved", 0xd8b14289d16239d3ull},
    {"gs-stream-output", "color", 0x33e067d8ec446ed0ull},
    {"gs-stream-output", "stream", 0xe3ff26204ed95f65ull},
    {"gs-stream-output", "filled", 0x1fd6929fd96cd0feull},
    {"tessellation", "color", 0x16d3b135b88ff571ull},
    {"instancing", "color", 0x47204efb9f059447ull},
    {"deferred", "albedo", 0x4c8d96032bf5e50eull},
    {"deferred", "normal", 0x17d628e4021ed379ull},
    {"deferred", "material", 0x87f2496aa8931738ull},
    {"deferred", "lit", 0xfa9db1a559e33171ull},
    {"stencil-mask", "color", 0x1689cdbca264c392ull},
    {"stencil-mask", "stencil", 0x8f0a0f9b47ff982cull},
    {"indirect-draw", "color", 0x59552d082eb506cdull},
};

// The W4 scenes (corpus-w4), each combining W4 features with the W3 ones.
// view-instancing runs last: after a pipeline with view instancing, stock
// WARP keeps replaying every later draw on the device once per view, even
// in new command lists whose pipelines have no view instancing, which
// would double the ROV and stencil updates of the scenes after it.
const Scene W4Scenes[] = {{"mesh-amplification", meshAmplification, 8},
                          {"vrs-coarse", vrsCoarse, 8},
                          {"conservative", conservative, 8},
                          {"rov-order", rovOrder, 8},
                          {"depth-bounds", depthBounds, 4},
                          {"tiled-null-tiles", tiledNullTiles, 64},
                          {"conservative-vrs", conservativeVrs, 8},
                          {"conservative-msaa-depth", conservativeMsaaDepth, 6},
                          {"lines-vrs", linesVrs, 8},
                          {"stencil-coarse", stencilCoarse, 3},
                          {"view-instancing", viewInstancing, 4}};

// Hashes captured from stock WARP with --reference-graphics-corpus.
const Golden W4Goldens[] = {
    {"mesh-amplification", "color", 0x536cdfab6605d42eull},
    {"vrs-coarse", "color", 0x49298a7c82e85c14ull},
    {"conservative", "color", 0xe94d7be50ce0656eull},
    {"rov-order", "order", 0x6bbb19195ade1ca4ull},
    {"depth-bounds", "color", 0xcab8b853221b8d26ull},
    {"tiled-null-tiles", "color", 0xe9edac69d2a52e25ull},
    {"conservative-vrs", "color", 0xe170770a83436a0dull},
    {"conservative-msaa-depth", "samples", 0xf2a295fb4ea08c75ull},
    {"lines-vrs", "color", 0xe5e8aa19c1f5b5c6ull},
    {"stencil-coarse", "color", 0x41b709e3710d73c3ull},
    {"stencil-coarse", "stencil", 0x44c9efa9a1525b17ull},
    {"view-instancing", "view0", 0x60e99cb52a1e9725ull},
    {"view-instancing", "view1", 0xbfea47f455174993ull},
};

// The W6 scenes (corpus-w6), each combining W6 features with earlier ones.
const Scene W6Scenes[] = {{"display-formats", displayFormats, 8},
                          {"layout-deferred", layoutDeferred, 4},
                          {"heap-materials", heapMaterials, 64},
                          {"visibility-atomics", visibilityAtomics, 6},
                          {"msaa-uav", msaaUav, 16},
                          {"shadow-start", shadowStart, 4},
                          {"mesh-derivatives", meshDerivatives, 8}};

// Hashes captured from stock WARP with --reference-graphics-corpus.
const Golden W6Goldens[] = {
    {"display-formats", "srgb", 0xe655639613b285ffull},
    {"display-formats", "bgra", 0x221087b701b0ce20ull},
    {"display-formats", "rgb10a2", 0x2de18cd478b0f788ull},
    {"display-formats", "rgba16f", 0x138b8484fa42d1edull},
    {"layout-deferred", "albedo", 0xadd10c1c1dfe3aceull},
    {"layout-deferred", "ids", 0xfead64f53a9858cfull},
    {"layout-deferred", "filtered", 0xc33e40d4a240d8b5ull},
    {"heap-materials", "color", 0xf7d00a00c120bc4eull},
    {"visibility-atomics", "color", 0x0b9569ca35a56489ull},
    {"visibility-atomics", "visibility", 0x8cde48fa0a8acbcfull},
    {"visibility-atomics", "counts", 0x3bedc27e9398a305ull},
    {"msaa-uav", "resolved", 0x0d32c61a87bf1595ull},
    {"shadow-start", "color", 0x0bdccdf770b8609full},
    {"shadow-start", "shadow", 0x898eae0af66d9f58ull},
    {"mesh-derivatives", "color", 0x888ff360d3466a0dull},
};

size_t distinctWords(const std::vector<std::uint8_t> &Bytes) {
  std::set<std::uint32_t> Words;
  for (size_t I = 0; I + 4 <= Bytes.size(); I += 4) {
    std::uint32_t W;
    std::memcpy(&W, Bytes.data() + I, 4);
    Words.insert(W);
  }
  return Words.size();
}

void dump(const char *Scene, const Output &Out) {
  wchar_t Dir[MAX_PATH];
  DWORD Length =
      GetEnvironmentVariableW(L"FEME_GRAPHICS_CORPUS_DUMP", Dir, MAX_PATH);
  if (!Length || Length >= MAX_PATH)
    return;
  std::wstring Path = std::wstring(Dir) + L"\\";
  for (const char *C = Scene; *C; ++C)
    Path += wchar_t(*C);
  Path += L"-";
  for (char C : Out.Name)
    Path += wchar_t(C);
  Path += L".bin";
  FILE *File = nullptr;
  if (_wfopen_s(&File, Path.c_str(), L"wb") || !File)
    return;
  std::fwrite(Out.Bytes.data(), 1, Out.Bytes.size(), File);
  std::fclose(File);
}

template <typename T, size_t N>
std::pair<const T *, const T *> range(const T (&Array)[N]) {
  return {Array, Array + N};
}

HRESULT exerciseCorpus(Context &Ctx) {
  HRESULT Result = Ctx.init();
  if (FAILED(Result))
    return Result;
  auto [SceneBegin, SceneEnd] = Ctx.W6   ? range(W6Scenes)
                                : Ctx.W4 ? range(W4Scenes)
                                         : range(Scenes);
  auto [GoldenBegin, GoldenEnd] = Ctx.W6   ? range(W6Goldens)
                                  : Ctx.W4 ? range(W4Goldens)
                                           : range(Goldens);
  UINT Passed = 0, Compared = 0;
  for (const Scene &S : std::vector<Scene>(SceneBegin, SceneEnd)) {
    std::vector<Output> Outputs;

    HRESULT SceneResult = S.Render(Ctx, Outputs);
    if (SUCCEEDED(SceneResult))
      SceneResult =
          check("Device health", Ctx.Device->GetDeviceRemovedReason());
    // Compare every output of a rendered scene so one capture shows them all.
    bool Rendered = SUCCEEDED(SceneResult);
    for (const Output &Out : Outputs) {
      if (!Rendered)
        break;
      dump(S.Name, Out);
      std::uint64_t Hash = fnv1a(Out.Bytes);
      const Golden *Want = nullptr;
      for (const Golden *G = GoldenBegin; G != GoldenEnd; ++G)
        if (std::strcmp(G->Scene, S.Name) == 0 && Out.Name == G->Output)
          Want = G;
      bool Image =
          Out.Name != "stream" && Out.Name != "filled" && Out.Name != "counts";
      size_t Distinct = distinctWords(Out.Bytes);
      if (Image && Distinct < S.MinDistinct) {
        std::fprintf(stderr,
                     "Corpus %s %s: %zu distinct texels, expected at "
                     "least %zu\n",
                     S.Name, Out.Name.c_str(), Distinct, S.MinDistinct);
        SceneResult = E_FAIL;
      }
      if (!Want || Want->Hash != Hash) {
        std::fprintf(
            stderr, "Corpus %s %s: hash 0x%016llx, expected 0x%016llx\n",
            S.Name, Out.Name.c_str(), static_cast<unsigned long long>(Hash),
            static_cast<unsigned long long>(Want ? Want->Hash : 0));
        std::printf("    {\"%s\", \"%s\", 0x%016llxull},\n", S.Name,
                    Out.Name.c_str(), static_cast<unsigned long long>(Hash));
        SceneResult = E_FAIL;
      }
      ++Compared;
    }
    if (Outputs.empty() && SUCCEEDED(SceneResult))
      SceneResult = E_FAIL;
    if (SUCCEEDED(SceneResult)) {
      ++Passed;
      std::printf("Graphics corpus %s PASS\n", S.Name);
    } else {
      std::fprintf(stderr, "Graphics corpus %s FAIL\n", S.Name);
      Result = E_FAIL;
    }
  }
  if (FAILED(Result))
    return check("Graphics corpus", Result);
  std::printf("Graphics corpus: %u scenes and %u outputs match stock WARP\n",
              Passed, Compared);
  return S_OK;
}
} // namespace

bool isGraphicsCorpusMode(const wchar_t *Mode) {
  return std::wcscmp(Mode, L"caps") == 0 ||
         std::wcscmp(Mode, L"ddi-caps") == 0 ||
         std::wcscmp(Mode, L"gap-report") == 0 ||
         std::wcscmp(Mode, L"gap-report-w5") == 0 ||
         std::wcscmp(Mode, L"gap-report-w6") == 0 ||
         std::wcscmp(Mode, L"corpus") == 0;
}

HRESULT exerciseGraphicsCorpus(ID3D12Device *Device, ID3D12CommandQueue *Queue,
                               const wchar_t *Mode, const wchar_t *Prefix) {
  if (std::wcscmp(Mode, L"caps") == 0)
    return exerciseCaps(Device);
  if (std::wcscmp(Mode, L"ddi-caps") == 0)
    return exerciseDDICaps(Device);
  if (std::wcscmp(Mode, L"gap-report") == 0)
    return exerciseGapReport(Device, Prefix);
  if (std::wcscmp(Mode, L"gap-report-w5") == 0)
    return exerciseW5GapReport(Device, Prefix);
  if (std::wcscmp(Mode, L"gap-report-w6") == 0)
    return exerciseW6GapReport(Device, Prefix);
  Context Ctx;
  Ctx.Device = Device;
  Ctx.Queue = Queue;
  Ctx.Prefix = Prefix;
  std::wstring_view Name(Prefix);
  Ctx.W4 = Name.size() >= 9 && Name.substr(Name.size() - 9) == L"corpus-w4";
  Ctx.W6 = Name.size() >= 9 && Name.substr(Name.size() - 9) == L"corpus-w6";
  return exerciseCorpus(Ctx);
}
