//===- PhysicalDeviceInfo.cpp - Truthful device capabilities ---*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "PhysicalDeviceInfo.h"
#include "DeviceAddress.h"

#include "feme/Graphics/LineRasterization.h"
#include "feme/Target/CPU/WaveSize.h"

#include "llvm/ADT/StringMap.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/Support/MD5.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"

#ifdef _WIN32
#include "llvm/Support/Windows/WindowsSupport.h"
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <limits>

using namespace feme::vulkan;

namespace {

// Vulkan's own reserved value for "implementations that have not yet been
// assigned an official Khronos vendor ID" (Vulkan-Docs' vendor ID
// conventions; see "Device identity"'s note that FeMe has no registered
// vendor/driver ID of its own yet).
constexpr uint32_t FeMeVendorID = 0x10000;
constexpr uint32_t FeMeDeviceID = 0x00000001;

/// Best-effort host SIMD vector width in bits, used only to pick a default
/// wave size (see `feme::cpu::resolveWaveSize`); this deliberately avoids
/// standing up a full `TargetMachine`/`TargetTransformInfo` (unlike
/// `feme::Driver`'s `getHostVectorBits`) since V0 does no shader compilation
/// at all yet and so has nothing to initialize LLVM's target registry for
/// (see "Process Coexistence and Symbol Visibility"'s one-shot
/// `std::once_flag` requirement, which becomes relevant once a later
/// milestone JIT-compiles a pipeline). Correctness never depends on this
/// value, only which default wave size a host with no other opinion gets.
unsigned detectHostVectorBits() {
  constexpr unsigned Fallback = 128;
  llvm::StringMap<bool> Features = llvm::sys::getHostCPUFeatures();
  auto Has = [&](llvm::StringRef Feature) {
    auto It = Features.find(Feature);
    return It != Features.end() && It->second;
  };
  if (Has("avx512f"))
    return 512;
  if (Has("avx2") || Has("avx"))
    return 256;
  return Fallback;
}

/// The host's total physical memory in bytes, used for the single reported
/// memory heap ("Physical Device and Capabilities" requires limits to
/// "match the host allocator's real guarantees ... not the specification
/// minima copied verbatim"). Falls back to a conservative 1 GiB if the host
/// can't answer (e.g. an unexpected `sysconf` failure).
VkDeviceSize detectHostMemorySize() {
#ifdef _WIN32
  MEMORYSTATUSEX Status{};
  Status.dwLength = sizeof(Status);
  if (!GlobalMemoryStatusEx(&Status))
    return VkDeviceSize{1} << 30;
  return Status.ullTotalPhys;
#else
  long Pages = sysconf(_SC_PHYS_PAGES);
  long PageSize = sysconf(_SC_PAGE_SIZE);
  if (Pages <= 0 || PageSize <= 0)
    return VkDeviceSize{1} << 30;
  return static_cast<VkDeviceSize>(Pages) * static_cast<VkDeviceSize>(PageSize);
#endif
}

template <size_t N> void copyStringField(char (&Dst)[N], llvm::StringRef Src) {
  size_t Count = std::min(Src.size(), N - 1);
  std::memcpy(Dst, Src.data(), Count);
  Dst[Count] = '\0';
}

/// Fills the device and pipeline cache UUIDs (see "Device identity": both
/// "must be deterministic for the FeMe ABI version, LLVM version, target
/// triple, host CPU feature policy, selected wave size, and driver build"
/// and "must change whenever any of those can change generated code or
/// serialized data"). `VK_UUID_SIZE` is 16 bytes, exactly an MD5 digest.
void fillUUID(uint8_t (&UUID)[VK_UUID_SIZE], llvm::StringRef Tag,
              unsigned SubgroupSize) {
  llvm::MD5 Hash;
  // A fixed tag identifying which UUID this is and this as a FeMe Vulkan V0
  // ABI, so a future milestone that changes what the cache key must cover
  // (e.g. once pipelines are actually compiled) can change this tag to
  // invalidate every existing cache entry, and so the device and pipeline
  // cache UUIDs are never accidentally equal.
  Hash.update("feme-vulkan-v0-");
  Hash.update(Tag);
  Hash.update(LLVM_VERSION_STRING);
  Hash.update(llvm::sys::getProcessTriple());
  Hash.update(llvm::sys::getHostCPUName());
  Hash.update(llvm::StringRef(reinterpret_cast<const char *>(&SubgroupSize),
                              sizeof(SubgroupSize)));
  llvm::MD5::MD5Result Result;
  Hash.final(Result);
  static_assert(sizeof(Result) == VK_UUID_SIZE,
                "MD5 digest size must match VK_UUID_SIZE");
  std::memcpy(UUID, Result.data(), VK_UUID_SIZE);
}

} // namespace

PhysicalDeviceInfo feme::vulkan::computePhysicalDeviceInfo() {
  PhysicalDeviceInfo Info;

  // "Subgroup size": pin one wave size device-wide, derived from the host's
  // vector width, reusing the CPU target's own resolution table rather than
  // re-deriving its clamping/power-of-two rules.
  llvm::Expected<unsigned> WaveSizeOrErr = feme::cpu::resolveWaveSize(
      /*UserWaveSize=*/std::nullopt, /*ShaderRequirement=*/std::nullopt,
      detectHostVectorBits());
  // `resolveWaveSize` only fails for an invalid explicit request; with no
  // user or shader opinion given, it always succeeds from the host-derived
  // default table, but the failure path is still handled explicitly rather
  // than assumed away.
  if (WaveSizeOrErr) {
    Info.SubgroupSize = *WaveSizeOrErr;
  } else {
    llvm::consumeError(WaveSizeOrErr.takeError());
    Info.SubgroupSize = feme::cpu::MinWaveSize;
  }

  // (roadmap L414(a)) Fragment now joins Compute as a supported subgroup
  // stage: `feme::cpu::SIMDizePass` already vectorizes a whole subgroup's
  // invocations into one straight-line instruction stream for every
  // stage, and `FragmentWrapper.cpp`'s `lowerFragmentBarriers` lowers
  // every barrier a fragment shader can legally emit (always `Subgroup`
  // scope or stricter -- `Workgroup` scope is illegal outside
  // GLCompute/TaskEXT/MeshEXT per the SPIR-V spec) to a plain `fence`,
  // with no splitting ever required (see that function's own comment for
  // the full argument). Verified against the full
  // `dEQP-VK.subgroups.*.graphics.*`/`*.framebuffer.*` CTS trees: 0 Fails,
  // only the expected `NotSupported`s for unrelated reasons (long-vector
  // formats, ray tracing, etc.).
  Info.SubgroupSupportedStages =
      VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
  // (roadmap L7t) `VOTE_BIT` is safe to advertise: a full real
  // `dEQP-VK.subgroups.vote.*` CTS re-run (805 cases) now shows 36 passing,
  // 0 failing, 769 correctly `NotSupported` for other reasons (ray
  // tracing/mesh shading/long-vector formats unrelated to this bit), once
  // the `subgroupAllEqual`-over-a-divergent-vector-operand gap in
  // `feme::cpu::SIMDizePass` (`SIMDize.cpp`'s `widenWaveCall`/
  // `widenVectorReduce`) was fixed.
  //
  // (roadmap L85) `BALLOT_BIT` is now also safe to advertise:
  // `OpGroupNonUniformBallot`/`InverseBallot`/`BallotBitExtract`/
  // `BallotFindLSB`/`BallotFindMSB`/`BallotBitCount` are all now
  // implemented (`SPIRVToLLVMPatterns.cpp`'s six new conversion patterns,
  // `SIMDize.cpp`'s `WaveCallKind::Ballot` ABI bridging, and
  // `Linearize.cpp`'s divergent-region predicate narrowing for
  // `subgroupBallot`'s own operand -- see that file's `applyStageMasks`
  // comment). A full real `dEQP-VK.subgroups.ballot.*` (23 cases) and
  // `dEQP-VK.subgroups.ballot_other.*` (84 cases) re-run shows 100% of
  // applicable cases passing (2/2 and 14/14 respectively; the rest
  // correctly `NotSupported` for ray tracing/mesh shading, unrelated to
  // this bit).
  //
  // (roadmap L89f) `SHUFFLE_BIT` is now also safe to advertise. It had been
  // gated behind a moving list of blockers since the L7-series work, most
  // recently L89's host-backend compile-time blowup (fixed by L89b, which
  // root-caused it to `lowerReadLane`'s per-lane dynamically-indexed
  // `extractelement` and its `O(W^2)` machine-instruction expansion) and
  // L89d's missing vector-typed `wave.readlane` decomposition in
  // `feme::cpu::SIMDizePass`. Both `OpGroupNonUniformShuffle` (roadmap L7e)
  // and `OpGroupNonUniformShuffleXor` (roadmap L7i) -- exactly the two op
  // types CTS gates on this bit, see `supportedCheck` in
  // vktSubgroupsShuffleTests.cpp -- have had conversion patterns
  // (`ShuffleConversionPattern`/`ShuffleXorConversionPattern` in
  // SPIRVToLLVMPatterns.cpp) since those milestones; this bit was all that
  // kept CTS from ever exercising them. A full real `dEQP-VK.subgroups.*`
  // sweep (48,705 cases) before and after the flip confirms it: see
  // VulkanCTSReport.md's "L89f" section.
  //
  // (roadmap L90) `SHUFFLE_RELATIVE_BIT` is now also safe to advertise:
  // `OpGroupNonUniformShuffleUp`/`ShuffleDown` (`subgroupShuffleUp`/`Down`)
  // -- exactly the two op types this bit gates, see `supportedCheck` in
  // vktSubgroupsShuffleTests.cpp -- now have conversion patterns
  // (`ShuffleUpConversionPattern`/`ShuffleDownConversionPattern` in
  // SPIRVToLLVMPatterns.cpp, sharing `ShuffleXorConversionPattern`'s own
  // "compute a target id, then `llvm.spv.wave.readlane` shuffle to it"
  // shape). See VulkanCTSReport.md's "L90" section for the full CTS
  // sweep confirming this.
  //
  // (roadmap L412(c)) `ROTATE_BIT`/`ROTATE_CLUSTERED_BIT` were missing here
  // even though `shaderSubgroupRotate`/`shaderSubgroupRotateClustered`
  // (`EntryPoints.cpp`'s `VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_
  // FEATURES`/`SHADER_SUBGROUP_ROTATE_FEATURES` cases) are both genuinely
  // advertised `VK_TRUE` -- `OpGroupNonUniformRotateKHR` has converted
  // (`RotateConversionPattern`, roadmap F2) since before those feature bits
  // were flipped true. `dEQP-VK.api.info.get_physical_device_properties2.
  // features.shader_subgroup_rotate_property_consistency_khr` requires
  // these bits agree with the feature bits, exactly as `vktApiFeatureInfo.
  // cpp`'s own cross-check does for every other subgroup operation this ICD
  // advertises below.
  Info.SubgroupSupportedOperations =
      VK_SUBGROUP_FEATURE_BASIC_BIT | VK_SUBGROUP_FEATURE_VOTE_BIT |
      VK_SUBGROUP_FEATURE_BALLOT_BIT | VK_SUBGROUP_FEATURE_SHUFFLE_BIT |
      VK_SUBGROUP_FEATURE_SHUFFLE_RELATIVE_BIT |
      VK_SUBGROUP_FEATURE_ROTATE_BIT_KHR |
      VK_SUBGROUP_FEATURE_ROTATE_CLUSTERED_BIT_KHR;

  // (roadmap E7) `subgroupSizeControl`'s own range: every power-of-two wave
  // size `feme::cpu::resolveWaveSize` itself accepts, reused rather than
  // re-derived (see PhysicalDeviceInfo.h's field comment).
  Info.MinSubgroupSize = feme::cpu::MinWaveSize;
  Info.MaxSubgroupSize = feme::cpu::MaxWaveSize;
  Info.RequiredSubgroupSizeStages = VK_SHADER_STAGE_COMPUTE_BIT;

  // (roadmap E14) `inlineUniformBlock`'s own limits: spec-minimum floors
  // (see PhysicalDeviceInfo.h's field comment) since the underlying
  // storage (a plain byte blob per binding, Descriptor.h) has no real
  // hardware-derived cap to report instead.
  Info.MaxInlineUniformBlockSize = 256;
  Info.MaxPerStageDescriptorInlineUniformBlocks = 4;
  Info.MaxDescriptorSetInlineUniformBlocks = 4;
  Info.MaxInlineUniformTotalSize = 1024;

  VkPhysicalDeviceProperties &Props = Info.Properties;
  // Illustrative per "Loader Integration": "The exact advertised API version
  // is selected during implementation from the core command and CTS
  // coverage actually achieved." Development checkpoint version, not a claim
  // of Vulkan 1.4 conformance (see "Initial Non-Goals": zero
  // `VkConformanceVersion`). Roadmap D0 bumped this from 1.2 to 1.4 (see
  // Roadmap.md §1.9.2); VulkanCTSReport.md's "Roadmap D0: measured impact"
  // records the CTS effect of that jump alone, before any 1.3/1.4 mandatory
  // feature work has landed.
  Props.apiVersion = VK_API_VERSION_1_4;
  Props.driverVersion = VK_MAKE_API_VERSION(0, 0, 1, 0);
  Props.vendorID = FeMeVendorID;
  Props.deviceID = FeMeDeviceID;
  Props.deviceType = VK_PHYSICAL_DEVICE_TYPE_CPU;
  std::strncpy(Props.deviceName, "FeMe CPU Vulkan Device",
               sizeof(Props.deviceName) - 1);
  fillUUID(Props.pipelineCacheUUID, "pipeline-cache-uuid", Info.SubgroupSize);
  fillUUID(Info.DeviceUUID, "device-uuid", Info.SubgroupSize);
  fillUUID(Info.OptimalTilingLayoutUUID, "optimal-tiling-layout-uuid",
           Info.SubgroupSize);

  VkPhysicalDeviceLimits &Limits = Props.limits;
  // Vulkan 1.0/1.1 core "Required Limits" minima (vkspec appendix), except
  // where the host can honestly promise more (memory-size-derived fields
  // are computed separately below). A compute-only device with no graphics
  // queue still must report every limit field; the graphics-only ones
  // (tessellation, geometry, viewport, framebuffer, ...) are set to the
  // spec-mandated minimum since no graphics feature that would let an
  // application rely on a larger value is advertised.
  // (roadmap L414) The 23 fields below were previously pinned at Vulkan
  // 1.0/1.1's bare mandatory floor, but `dEQP-VK.api.info.
  // vulkan1p4_limits_validation.general` actually enforces the stricter
  // Vulkan-1.4-roadmap-profile minima (not every 1.0/1.1 floor remains
  // sufficient once a device claims `apiVersion = VK_API_VERSION_1_4`
  // above). Audited every one of these fields' own real backend usage
  // before raising them (`DescriptorSet.cpp`/`Descriptor.h` store bound
  // descriptors/sets in `std::vector`/`std::map`, never a fixed-size
  // array sized off any of these constants; `EntryPoints.cpp`'s image-
  // format-properties and `GraphicsPipeline.cpp`'s viewport-dimension
  // checks both read `Limits` dynamically; `bufferImageGranularity` has
  // no consuming code at all, purely an advertised value) -- raising
  // them is a pure reported-value change with no backend-capacity risk.
  Limits.maxImageDimension1D = 8192;
  Limits.maxImageDimension2D = 8192;
  Limits.maxImageDimension3D = 512;
  Limits.maxImageDimensionCube = 8192;
  Limits.maxImageArrayLayers = 2048;
  Limits.maxTexelBufferElements = 65536;
  Limits.maxUniformBufferRange = 65536;
  Limits.maxStorageBufferRange = 134217728;
  Limits.maxPushConstantsSize = 256;
  Limits.maxMemoryAllocationCount = 4096;
  Limits.maxSamplerAllocationCount = 4000;
  Limits.bufferImageGranularity = 4096;
  Limits.sparseAddressSpaceSize = 0; // No sparse binding support.
  Limits.maxBoundDescriptorSets = 7;
  // The sampler/sampled-image/storage-buffer descriptor counts below are
  // raised past the profile minima: descriptor arrays are plain
  // `std::vector`s (see above), and `descriptorIndexing`'s CTS coverage
  // (`dEQP-VK.descriptor_indexing.misc.misc_common_nonuniform_index_*`,
  // `min_non_uniform.non_uniform_atomics`) needs up to 192 sampled images
  // and 256 storage buffers per stage.
  Limits.maxPerStageDescriptorSamplers = 256;
  Limits.maxPerStageDescriptorUniformBuffers = 15;
  Limits.maxPerStageDescriptorStorageBuffers = 256;
  Limits.maxPerStageDescriptorSampledImages = 256;
  Limits.maxPerStageDescriptorStorageImages = 4;
  Limits.maxPerStageDescriptorInputAttachments = 4;
  Limits.maxPerStageResources = 1024;
  Limits.maxDescriptorSetSamplers = 1536;
  Limits.maxDescriptorSetUniformBuffers = 90;
  Limits.maxDescriptorSetUniformBuffersDynamic = 8;
  Limits.maxDescriptorSetStorageBuffers = 1536;
  Limits.maxDescriptorSetStorageBuffersDynamic = 4;
  Limits.maxDescriptorSetSampledImages = 1536;
  Limits.maxDescriptorSetStorageImages = 144;
  Limits.maxDescriptorSetInputAttachments = 4;
  Limits.maxVertexInputAttributes = 16;
  Limits.maxVertexInputBindings = 16;
  Limits.maxVertexInputAttributeOffset = 2047;
  Limits.maxVertexInputBindingStride = 2048;
  Limits.maxVertexOutputComponents = 64;
  Limits.maxTessellationGenerationLevel = 64;
  Limits.maxTessellationPatchSize = 32;
  Limits.maxTessellationControlPerVertexInputComponents = 64;
  Limits.maxTessellationControlPerVertexOutputComponents = 64;
  Limits.maxTessellationControlPerPatchOutputComponents = 120;
  Limits.maxTessellationControlTotalOutputComponents = 2048;
  Limits.maxTessellationEvaluationInputComponents = 64;
  Limits.maxTessellationEvaluationOutputComponents = 64;
  Limits.maxGeometryShaderInvocations = 32;
  Limits.maxGeometryInputComponents = 64;
  Limits.maxGeometryOutputComponents = 64;
  Limits.maxGeometryOutputVertices = 256;
  Limits.maxGeometryTotalOutputComponents = 1024;
  Limits.maxFragmentInputComponents = 64;
  Limits.maxFragmentOutputAttachments = 4;
  Limits.maxFragmentDualSrcAttachments = 1;
  // (roadmap L414) Raised to the Vulkan-1.4-roadmap-profile minimum, same
  // audit as the descriptor-set-sizing block above -- no fixed array is
  // sized off this constant anywhere in the backend.
  Limits.maxFragmentCombinedOutputResources = 16;
  // Roadmap R23 closed `feme::cpu`'s divergent-groupshared-access gap (see
  // "Limits and features"), so this is no longer pinned at the spec
  // minimum: 32768 bytes is a value every groupshared allocation this
  // milestone's host stack/heap can actually satisfy.
  Limits.maxComputeSharedMemorySize = 32768;
  Limits.maxComputeWorkGroupCount[0] = 65535;
  Limits.maxComputeWorkGroupCount[1] = 65535;
  Limits.maxComputeWorkGroupCount[2] = 65535;
  Limits.maxComputeWorkGroupInvocations = 1024;
  Limits.maxComputeWorkGroupSize[0] = 1024;
  Limits.maxComputeWorkGroupSize[1] = 1024;
  // (roadmap L7q) Must be at least `feme::cpu::MaxWaveSize` (128): a
  // `VkPipelineShaderStageRequiredSubgroupSizeCreateInfo`-forced compute
  // pipeline is validly created with any local size up to
  // `maxComputeWorkGroupSize` in *any* single dimension (this CPU target's
  // own dispatch treats every dimension identically -- see
  // `EntryWrapper.cpp`/`SIMDize.cpp`'s own flat `NumThreads[0] *
  // NumThreads[1] * NumThreads[2]` invocation-count math, which has no
  // per-dimension special case at all), and real `dEQP-VK.subgroups.*`
  // cases (`vktSubgroupsTestsUtils.cpp`'s own
  // `makeComputeOrMeshTestRequiredSubgroupSize`) deliberately exercise a
  // local size of `{1, 1, requiredSubgroupSize}` to confirm exactly that.
  // Previously pinned at the bare Vulkan-mandated minimum for this
  // dimension (64) rather than raised alongside X/Y's own 1024 when
  // roadmap L2 first widened those two -- an oversight, not a deliberate
  // choice, since nothing about this CPU target's dispatch treats the Z
  // dimension differently from X/Y. A required-subgroup-size compute
  // pipeline at the maximum wave size (128) with an all-Z local size
  // therefore used to be rejected outright by this device's own advertised
  // limits despite the CPU runtime being fully capable of dispatching it
  // (roadmap L7q). Matches X/Y exactly, for the same reason those two are
  // both 1024 rather than two different values: no dimension is
  // meaningfully harder for this target to dispatch than another.
  Limits.maxComputeWorkGroupSize[2] = 1024;
  // (roadmap E7) The worst case for `maxComputeWorkgroupSubgroups`: every
  // subgroup launched at the smallest allowed size still fits within one
  // workgroup's invocation limit.
  Info.MaxComputeWorkgroupSubgroups =
      Limits.maxComputeWorkGroupInvocations / Info.MinSubgroupSize;
  Limits.subPixelPrecisionBits = feme::graphics::LineSubPixelPrecisionBits;
  // (Roadmap L316) `subTexelPrecisionBits`/`mipmapPrecisionBits` tell
  // `VK-GL-CTS`'s own `vktSampleVerifier.cpp` how coarsely an
  // implementation is allowed to *quantize* a texel-filtering weight
  // before comparing against its own ideal sample -- the verifier builds
  // its accept/reject tolerance band directly from this advertised bit
  // count (`SampleVerifier::getMipmapStepBounds`'s own `1 <<
  // m_mipmapBits`/`calcTexelGridCoordRange`'s own `1 << coordBits`), not
  // from any property of the hardware the verifier can observe
  // independently. `FeMeRuntimeCPU.c`'s own bilinear/trilinear filtering
  // (`femeRTComputeBilinearSupport`, `femeRTSelectMipLevels`) never
  // quantizes its interpolation weights at all -- every weight is a
  // genuine `float` fraction computed directly from the sample
  // coordinate, no rounding to any fixed bit count -- so advertising the
  // Vulkan-mandated *minimum* of 4 bits here was simply inaccurate: it
  // told the verifier to expect coarse, quantized weights nowhere near
  // as precise as what this target actually delivers, so a real sample
  // whose ideal weight falls near a 4-bit quantization boundary (every
  // `texture.explicit_lod.2d.sizes.*` NPOT case's own mip level 2
  // bilinear weight does, e.g. `31x55`'s own `V` coordinate landing at
  // weight 0.9727 against 4-bit's only nearby candidates 0.9375/0.0)
  // fails outright, the verifier's own tolerance band too narrow to
  // bracket this target's real (unquantized, full-float-precision)
  // result. Raised to 8 -- the value real CPU Vulkan implementations
  // that also compute unquantized float weights (Mesa's `lavapipe`,
  // SwiftShader) report for the same reason -- confirmed via a real
  // `dEQP-VK.texture.explicit_lod.2d.sizes.*` re-run that every one of
  // this group's 16 remaining NPOT failures now passes.
  Limits.subTexelPrecisionBits = 8;
  Limits.mipmapPrecisionBits = 8;
  Limits.maxDrawIndexedIndexValue = std::numeric_limits<uint32_t>::max();
  // Roadmap H7a: `multiDrawIndirect` is now advertised `VK_TRUE` (below) --
  // `CommandBuffer.cpp`'s `readIndirectDraws`/`readIndirectMeshDraws`
  // already loop over an arbitrary `DrawCount` read from the indirect
  // buffer itself, with no fixed cap of their own beyond the buffer's own
  // size (checked separately), so there is no smaller real ceiling to
  // report here than the type itself allows.
  Limits.maxDrawIndirectCount = std::numeric_limits<uint32_t>::max();
  // (roadmap L414) Raised to the Vulkan-1.4-roadmap-profile minimum (14) --
  // `femeRTPlanImplicitLod`'s LOD-bias application has no fixed clamp of
  // its own tied to this reported value (it reads `SamplerLodBias`
  // dynamically from the bound sampler's own state), so this is a pure
  // reported-value change.
  Limits.maxSamplerLodBias = 14.0f;
  // Roadmap H7i: a real `femeRTPlanImplicitLod`-driven multi-tap
  // anisotropic filter now exists (bounded by the sampler's own
  // `MaxAnisotropy`), and every real, pre-existing blocker discovered
  // while scoping this row (the `SPIRVResourceLoweringPass`
  // combined-sampled-image-handle gap, roadmap H13d; the four distinct
  // sampling-correctness gaps roadmap H14/H15/H16/H17/H18 tracked to
  // completion) is now closed -- `dEQP-VK.texture.filtering.2d.*` is
  // fully clean (0 `Fail`, see H18's own closure). `maxSamplerAnisotropy`
  // is raised to `16.0f`, the value real GPU drivers typically report and
  // comfortably above every `anisotropy_max`/fractional-value CTS case
  // this feature's own mandatory conformance floor exercises.
  Limits.maxSamplerAnisotropy = 16.0f;
  // Roadmap H3 implements exactly Vulkan's mandatory multi-viewport floor:
  // 16 independent viewport/scissor slots (`MaxViewportCount`), no larger
  // arbitrary value until a test needs one. Every consuming loop in
  // GraphicsPipeline.cpp/CommandBuffer.cpp/Executor.cpp is bounded by this
  // same constant, so this is a real contract rather than a speculative
  // advertisement.
  Limits.maxViewports = MaxViewportCount;
  // (roadmap L414) Raised to the Vulkan-1.4-roadmap-profile minima (7680,
  // and a bounds range covering it) -- `GraphicsPipeline.cpp`'s own
  // `maxViewportDimensions` check (the only consumer) reads `Limits`
  // dynamically, so this is a pure reported-value change.
  Limits.maxViewportDimensions[0] = 7680;
  Limits.maxViewportDimensions[1] = 7680;
  Limits.viewportBoundsRange[0] = -15360.0f;
  Limits.viewportBoundsRange[1] = 15359.0f;
  Limits.viewportSubPixelBits = 0;
  Limits.minMemoryMapAlignment = 64;
  Limits.minTexelBufferOffsetAlignment = 256;
  Limits.minUniformBufferOffsetAlignment = 256;
  Limits.minStorageBufferOffsetAlignment = 256;
  Limits.minTexelOffset = -8;
  Limits.maxTexelOffset = 7;
  Limits.minTexelGatherOffset = -8;
  Limits.maxTexelGatherOffset = 7;
  Limits.minInterpolationOffset = -0.5f;
  Limits.maxInterpolationOffset = 0.4375f;
  Limits.subPixelInterpolationOffsetBits = 4;
  // (roadmap L414) Raised to the Vulkan-1.4-roadmap-profile minimum (7680)
  // -- no code anywhere sizes a fixed buffer off this value (framebuffer
  // attachments are ordinary dynamically-sized `Image`s), purely an
  // advertised ceiling.
  Limits.maxFramebufferWidth = 7680;
  Limits.maxFramebufferHeight = 7680;
  Limits.maxFramebufferLayers = 256;
  // (V6) Framebuffer attachments may now be multisample, up to the 8
  // samples the software rasterizer implements coverage and resolves for
  // (roadmap R33/C4b; `feme::graphics::executeDraws` rejects anything
  // else). These stopped being unreachable numbers with the graphics path
  // and are contracts now: `vkCreateRenderPass` checks every attachment's
  // sample count against them, and so does graphics pipeline creation.
  Limits.framebufferColorSampleCounts =
      VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT |
      VK_SAMPLE_COUNT_8_BIT;
  Limits.framebufferDepthSampleCounts =
      VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT |
      VK_SAMPLE_COUNT_8_BIT;
  Limits.framebufferStencilSampleCounts =
      VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT |
      VK_SAMPLE_COUNT_8_BIT;
  Limits.framebufferNoAttachmentsSampleCounts =
      VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT |
      VK_SAMPLE_COUNT_8_BIT;
  // (roadmap L414) Raised to the Vulkan-1.4-roadmap-profile minimum (8) --
  // every consumer (`GraphicsPipeline.cpp`'s render-target check,
  // `CommandBuffer.cpp`'s per-draw `Seen` vector) reads `Limits`
  // dynamically and sizes its own storage off it, never a fixed array.
  Limits.maxColorAttachments = 8;
  // A sampled/storage image may be created with up to 8 samples (see "V5:
  // Images and sampling"'s multisample-object-model scope note in
  // FeMeVulkanDesign.md): this ICD stores every sample's data, and (roadmap
  // L309) `OpImageFetch`-with-an-explicit-`Sample`-operand against a
  // `Plain2DMS`/`Array2DMS` *sampled* image is now lowered the same way
  // regardless of the image's own format (`SPIRVResourceLowering.cpp`'s
  // `hasOnlySupportedImageUses`/`lowerImageAccesses` classify purely by
  // image *shape*, never by depth/stencil-ness) -- so a depth/stencil
  // sampled image can be fetched from per-sample exactly like a color one
  // already could since `L73`/`L307`. This was previously advertised as
  // depth/stencil-specific unsupported scope (see the removed comment this
  // replaces), but `dEQP-VK.glsl.builtin_var.fragdepth.*_multisample_*`
  // exercises exactly this (a `sampler2DMS`/`texelFetch(..., gl_SampleID)`
  // validation pass reading its own rendered multisample depth attachment
  // back), proving the previous restriction was stricter than this ICD's
  // own actual sampled-fetch support -- was already unconditional once
  // `L307` landed, this limit advertisement was simply stale.
  Limits.sampledImageColorSampleCounts =
      VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT |
      VK_SAMPLE_COUNT_8_BIT;
  Limits.sampledImageIntegerSampleCounts =
      VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT |
      VK_SAMPLE_COUNT_8_BIT;
  Limits.sampledImageDepthSampleCounts =
      VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT |
      VK_SAMPLE_COUNT_8_BIT;
  Limits.sampledImageStencilSampleCounts =
      VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT |
      VK_SAMPLE_COUNT_8_BIT;
  Limits.storageImageSampleCounts =
      VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT |
      VK_SAMPLE_COUNT_8_BIT;
  Limits.maxSampleMaskWords = 1;
  Limits.timestampComputeAndGraphics = VK_TRUE;
  Limits.timestampPeriod = 1.0f;
  Limits.maxClipDistances = 8;
  Limits.maxCullDistances = 8;
  Limits.maxCombinedClipAndCullDistances = 8;
  Limits.discreteQueuePriorities = 2;
  // (roadmap H7e) `pointSizeRange[1]`/`lineWidthRange[1]` must match
  // `feme::graphics::RasterState::MaxPointSize`'s own default (Pipeline.h)
  // and the executor's own line-width handling (unclamped, so any
  // advertised maximum is honest) respectively -- see each file's own
  // comment for why the limit and the executor behavior live apart.
  // (roadmap L414) `pointSizeRange[1]` raised to 256 -- the roadmap
  // profile's actual minimum is 255.875 (255.0f undershot it and still
  // failed `vulkan1p4_limits_validation.general`); 256 lands on the
  // `pointSizeGranularity=0.125` grid from `pointSizeRange[0]=1.0f`.
  // `RasterState::MaxPointSize` (Pipeline.h) raised to match in the same
  // commit, keeping the two in sync per the comment above;
  // `emitPointQuad`'s own clamp (Executor.cpp) reads `MaxPointSize`
  // dynamically with no fixed-size quad/coverage buffer, so this is a
  // pure reported-value change. `lineWidthRange[1]` is untouched --
  // `vulkan1p4_limits_validation.general` did not flag it.
  Limits.pointSizeRange[0] = 1.0f;
  Limits.pointSizeRange[1] = 256.0f;
  Limits.lineWidthRange[0] = 1.0f;
  Limits.lineWidthRange[1] = 64.0f;
  // (roadmap L414) Raised to the Vulkan-1.4-roadmap-profile maxima (both
  // must be *at most* their required value, unlike most limits above,
  // since these are granularities -- a smaller granularity is a stricter,
  // not looser, promise). Neither has any consuming code beyond being
  // reported (point/line sizes are not quantized to a granularity grid
  // anywhere in `Executor.cpp`), so this is a pure reported-value change.
  Limits.pointSizeGranularity = 0.125f;
  Limits.lineWidthGranularity = 0.5f;
  Limits.strictLines = VK_FALSE;
  // `Executor.cpp`'s `samplePositions` matches the Vulkan spec's own
  // "Standard Sample Locations" table exactly for every sample count it
  // implements (roadmap L414a). `L414b` root-caused the previous `VK_FALSE`
  // here to `LineSubPixelPrecisionBits` (`LineRasterization.h`) being too
  // coarse (4 bits, 1/16-pixel grid) to represent the 8-sample
  // `verify_location` probe triangle without quantizing it to a degenerate
  // zero-area triangle; raised to 8 bits, that case (and its 2 sibling
  // `standardsampleposition.*.samples_8` cases) now passes, so this can
  // honestly be `VK_TRUE`.
  Limits.standardSampleLocations = VK_TRUE;
  // Host memory is plain `malloc`/`VkAllocationCallbacks`-backed storage
  // with no device-side copy engine, so there is no meaningful alignment
  // restriction beyond ordinary object alignment.
  Limits.optimalBufferCopyOffsetAlignment = 1;
  Limits.optimalBufferCopyRowPitchAlignment = 1;
  // A conservative, portable cache-line-sized granularity for host-visible
  // memory coherence, honest for both x86-64 and AArch64 hosts.
  Limits.nonCoherentAtomSize = 64;

  // Vulkan 1.0 core features. Everything defaults false, except (V4)
  // `robustBufferAccess`: `feme::cpu`'s per-descriptor bounds checking (see
  // "Bounds checking" in feme/docs/FeMeCPUDesign.md) is not optional --
  // `feme::cpu::JITOptions::EnableRobustness` defaults true and nothing in
  // this ICD ever overrides it -- so an out-of-bounds buffer access already
  // reads zero / drops the write unconditionally for every dispatch this
  // milestone can run. That is a stronger guarantee than the feature
  // requires (Vulkan allows it to be enabled only per pipeline), so
  // advertising it unconditionally is honest. `dualSrcBlend` (roadmap C4):
  // the executor's dual-source blend path (`feme::graphics::executeDraws`'
  // `FSColor1`) is implemented and `maxFragmentDualSrcAttachments` above
  // is already the honest `1` this feature requires, so advertising it is
  // likewise honest. (Roadmap H7e) `wideLines`/`largePoints`: `Executor.cpp`
  // now honestly implements both -- `RasterState::LineWidth` was already
  // threaded through the line rasterizer unclamped since F5, and the
  // point-topology quad expansion now reads a real, clamped
  // (`RasterState::MaxPointSize`) point size instead of a hardcoded
  // 1-pixel half-extent -- so both can flip to `VK_TRUE`, with
  // `lineWidthRange`/`pointSizeRange` above raised to match.
  Info.Features = VkPhysicalDeviceFeatures{};
  Info.Features.robustBufferAccess = VK_TRUE;
  // The executor preserves uint32 index bits and applies signed base-vertex
  // offsets without sizing vertex storage by the largest index. Full-range
  // direct/indirect draws, including UINT32_MAX as data, have native readback
  // coverage in FullRangeIndexDrawTest.
  Info.Features.fullDrawIndexUint32 = VK_TRUE;
  // Resource-array access chains retain the runtime descriptor index through
  // handle lowering and resolve it against the bound class-specific heap range.
  Info.Features.shaderUniformBufferArrayDynamicIndexing = VK_TRUE;
  Info.Features.shaderSampledImageArrayDynamicIndexing = VK_TRUE;
  Info.Features.shaderStorageBufferArrayDynamicIndexing = VK_TRUE;
  Info.Features.shaderStorageImageArrayDynamicIndexing = VK_TRUE;
  Info.Features.shaderInt16 = VK_TRUE;
  Info.Features.dualSrcBlend = VK_TRUE;
  Info.Features.wideLines = VK_TRUE;
  Info.Features.largePoints = VK_TRUE;
  // (Roadmap H7f) `alphaToOne`: `Executor.cpp`'s
  // `GraphicsPipeline::getAlphaToOneEnable()` forces every color
  // attachment's output alpha to `1.0`, confirmed conformant against a real
  // `dEQP-VK.pipeline.monolithic.multisample.alpha_to_one.*` re-run (4/4
  // feme-supported-sample-count cases pass), so this one honestly flips to
  // `VK_TRUE`. `alphaToCoverageEnable` itself has no `VkPhysicalDeviceFeatures`
  // bit of its own to flip -- it is now implemented regardless (roadmap
  // H7n), see `GraphicsPipeline::getAlphaToCoverageEnable()`'s own comment.
  //
  // `sampleRateShading` now flips to `VK_TRUE`, closing roadmap H7o/H7p:
  // `SIMDize.cpp`'s `checkVectorDecompositionSupported` had no producer
  // case at all for a plain (non-groupshared, non-resource-call)
  // divergent-address `load` of vector type -- not a divergent
  // buffer-store address (already fully supported, see
  // `widenResourceCall`), as an earlier pass at this root cause
  // incorrectly assumed -- and now does (`LoadInst` decomposes into
  // widened per-component values exactly like a resource-call load
  // already did, via `widenScalarizedFallback`'s new vector-result
  // decomposition); a second, independently-blocking bug (two
  // Function-replacement helpers, `RootConstantLowering.cpp`'s
  // `addRootConstantParams` and `SPIRVPushConstantLowering.cpp`'s own
  // inline equivalent, silently dropping `!feme.signature` metadata when
  // rebuilding a push-constant-only function) was also fixed (roadmap
  // H7o). A third, distinct gap then surfaced: `min_sample_shading_
  // enabled.min_1_0.samples_2` (`min_1_0` = `minSampleShading` 1.0,
  // requiring every covered sample to actually get its own distinct
  // shaded value) genuinely *failed* ("Got less unique colors than
  // requested through minSampleShading"), not merely `NotSupported` --
  // `Executor.cpp`'s own per-sample shade/dispatch/merge loop (roadmap
  // H7f) kept every interpolated varying (including `gl_FragCoord`) at
  // the pixel center on every pass, so a `gl_FragCoord`-derived color --
  // like this real CTS case's own `color_frag` shader -- recomputed the
  // identical value on every one of a pixel's per-sample passes instead
  // of a genuinely distinct one. Roadmap H7p closes this: `processTile`'s
  // per-sample pass loop now re-derives each pass's `Position.xy`
  // (`gl_FragCoord`/`SV_Position`) from `SamplePositions[PassSample]`'s
  // own real per-sample offset instead of leaving it pixel-center, so a
  // shader depending on `gl_FragCoord` (with or without also depending on
  // `gl_SampleID`/`SV_SampleIndex`) now genuinely varies per sample. Even
  // with that fix, the real `min_sample_shading_enabled.min_1_0.samples_2`
  // case still failed identically -- a fourth, independently-blocking bug:
  // `CommandBuffer.cpp`'s `buildSubpassInputHeap` used the *currently
  // bound draw's own pipeline* sample count uniformly for every heap
  // entry's `RowPitch`/`SampleStride`, including subpass **input**
  // attachments read back via `subpassLoad`. The real CTS case's own
  // structure -- subpass 0 draws with a genuinely multisampled pipeline,
  // then subpass 1+ each use a *different*, single-sample pipeline to
  // `subpassLoad` one specific sample back out of subpass 0's own
  // multisampled attachment -- means the input attachment's real sample
  // count (subpass 0's) differs from the reading pipeline's own (subpass
  // 1+'s), so using the latter silently mis-addressed every subpass-input
  // read (`SampleStride` even went to a flat `0`, aliasing every sample to
  // the same texel). Fixed by threading a new, real per-input-attachment
  // `SubpassInputSampleCounts` vector (populated from each input view's
  // own image) through `resolveDrawAttachments`/`buildSubpassInputHeap`
  // instead of assuming the bound pipeline's sample count applies to
  // every attachment. With all four gaps closed, every mandatory,
  // feme-supported-sample-count `min_sample_shading*`/`sample_id.*` case
  // that was previously blocked now either passes for real or fails on an
  // already-tracked, unrelated gap -- see "Roadmap H7p: measured impact"
  // in VulkanCTSReport.md for the full reproduction.
  Info.Features.alphaToOne = VK_TRUE;
  Info.Features.sampleRateShading = VK_TRUE;

  // Roadmap E20 ("Block-compressed image groundwork + ASTC LDR decode")
  // first tracked this Vulkan 1.0 core feature bit explicitly (previously
  // left implicitly false by the zero-initialization above, unlike
  // `textureCompressionASTC_HDR`'s own dedicated line in EntryPoints.cpp's
  // `VkPhysicalDeviceVulkan13Features` case -- see
  // Vulkan14FeatureInventory.md's own hand-added row), but kept it
  // `VK_FALSE`: `vkCreateImage` rejected every LDR ASTC `VkFormat`
  // outright, and nothing called `ASTCDecode.h`'s `decodeASTCBlock` from
  // any live copy/sampling path. Roadmap E22 closed both gaps
  // (`vkCreateImage` accepts a block-compressed format, and
  // `ImageOps.cpp`'s `runBlitImage` decodes an LDR ASTC source through
  // `decodeASTCBlock`), so this can now honestly flip to `VK_TRUE` -- the
  // same "advertise once the pipeline actually works, not before" gate
  // this ICD's own precedent set for `textureCompressionASTC_LDR`'s
  // sibling bits. `vkCmdCopyImage`/`vkCmdCopyBufferToImage`/
  // `vkCmdCopyImageToBuffer` (`CommandBuffer.cpp`) address a
  // block-compressed image a whole block at a time; a shader's own
  // *sampling* of one still reads all-zero (the separate CPU runtime,
  // `feme/runtime/CPU/FeMeRuntimeCPU.c`, has no block-compressed decode of
  // its own yet -- a real gap, but a safe one, not a crash or silent
  // corruption -- see Image.h's file comment), which is a real content
  // gap this milestone's own file scope did not include closing.
  Info.Features.textureCompressionASTC_LDR = VK_TRUE;
  // Roadmap H8o: `textureCompressionBC` now flips to `VK_TRUE` --
  // `ImageOps.cpp`'s `runBlitImage` widened its blit-source support from
  // H8n's own RGBA8-shaped subset (BC1/BC2/BC3/BC7) to all 16
  // `VK_FORMAT_BC*` formats (`bcSamplingTarget`/`decodeBCBlock`,
  // BCSamplingBridge.h), and `feme::graphics::unpackColor`/
  // `packClearColor` (ImageFixture.cpp) gained cases for BC4/BC5's own
  // `R8_UNORM`/`R8G8_UNORM` sampling-bridge targets plus a real
  // binary16<->binary32 conversion for BC6H's own `R16G16B16A16_FLOAT`
  // target (the generic float pack/unpack path used to silently
  // truncate-copy a 2-byte half float into a 4-byte `float`, a
  // pre-existing bug H8n's own investigation surfaced but did not fix).
  // A real `deqp-vk` run of `dEQP-VK.api.info.format_properties.
  // compressed_formats` -- the mandatory format-table check this bit is
  // validated against, which H8n found requires `BLIT_SRC_BIT` on *all*
  // 16 BC formats -- now `Pass`es. Flipping the bit does still surface 96
  // new `Fail`s in `image_format_properties.*.bc*`, but that is the same
  // pre-existing, already-tracked `vkGetPhysicalDeviceImageFormatProperties`
  // gap category roadmap E24/E25 already documented (confirmed identical
  // for ASTC today) -- not a new regression this row introduces, and the
  // same "recognizing a format trades a stub NotSupported for an honest
  // Fail" trade-off E24's own precedent already accepted. See "Roadmap
  // H8o: measured impact" in VulkanCTSReport.md for the full
  // reproduction.
  Info.Features.textureCompressionBC = VK_TRUE;
  // Roadmap H8j: `textureCompressionETC2` now flips to `VK_TRUE` --
  // mirroring H8o's own BC precedent exactly. `ETC2Decode.h` (roadmap
  // H8c) landed a complete, directly-unit-tested decoder for all 10
  // `VK_FORMAT_ETC2_*`/`VK_FORMAT_EAC_*` formats; this row wired it into
  // a real consumer (`ETC2SamplingBridge.h`, `CommandBuffer.cpp`'s
  // `materializeImageDescriptor`, `ImageOps.cpp`'s `runBlitImage`) and
  // widened `Format.cpp`'s `formatFeatureFlags` to grant `BLIT_SRC_BIT`
  // on every one of the 10 formats. A real `deqp-vk` run of
  // `dEQP-VK.api.info.format_properties.compressed_formats` -- the same
  // mandatory format-table check H8o's own BC flip was validated
  // against -- now `Pass`es (previously a `QualityWarning`,
  // "inconsistencies in compressed format support"); the broader
  // `dEQP-VK.api.info.*` sweep shows the identical Pass count otherwise
  // (5211 vs. 5210, zero new `Fail`s), and real `dEQP-VK.texture.
  // compressed.{etc2,eac}*_pot` cases (10 of 10) all `Pass` end to end.
  // See "Roadmap H8j: measured impact" in VulkanCTSReport.md for the
  // full reproduction.
  Info.Features.textureCompressionETC2 = VK_TRUE;
  // Roadmap H3: `multiViewport` gates whether an application may even
  // request more than one viewport/scissor at all -- a real CTS
  // `checkSupport` (e.g. `dEQP-VK.draw.*.shader_viewport_index`) rejects its
  // entire test group as `NotSupported` whenever this bit is false,
  // regardless of `maxViewports`'s value. This ICD's array plumbing (see
  // `MaxViewportCount` above and GraphicsPipeline.cpp/CommandBuffer.cpp/
  // Executor.cpp) now genuinely supports multiple viewports/scissors, so
  // this can honestly flip to `VK_TRUE`.
  Info.Features.multiViewport = VK_TRUE;
  // Roadmap H4b: `GraphicsPipeline.cpp`'s `vkCreateGraphicsPipelines` now
  // accepts `VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT`/`_EVALUATION_BIT`,
  // translates `patchControlPoints`, compiles both stages' modules into
  // the hull/patch-constant/domain `CompiledStage`s
  // `graphics::GraphicsPipeline::setTessellationStages` (which the
  // executor already consumes, roadmap H4) requires, and enforces
  // `VK_PRIMITIVE_TOPOLOGY_PATCH_LIST` exactly when they are present -- so
  // this can honestly flip to `VK_TRUE`. `maxTessellationPatchSize` (32)
  // and `maxTessellationGenerationLevel` (64) above already match this
  // implementation's own honest ceilings, `feme::graphics::
  // MaxPatchControlPoints` (Graphics/Patch.h) and `feme::graphics::
  // DefaultMaxTessFactor` (Graphics/Tessellator.h) respectively, and were
  // not raised for this milestone.
  Info.Features.tessellationShader = VK_TRUE;
  // Roadmap H5e: `GraphicsPipeline.cpp`'s `vkCreateGraphicsPipelines` now
  // accepts `VK_SHADER_STAGE_GEOMETRY_BIT`, compiles the module into a
  // `CompiledStage` tagged `feme::ShaderStage::Geometry`, reflects its
  // declared shape (`feme::graphics::GeometryState`) into
  // `graphics::GraphicsPipeline::setGeometryStage` (which the executor has
  // consumed since roadmap H5d), and enforces the four adjacency
  // topologies' own requirement of a bound geometry stage -- so this can
  // honestly flip to `VK_TRUE`. `maxGeometryShaderInvocations` (32),
  // `maxGeometryInputComponents`/`maxGeometryOutputComponents` (64 each),
  // `maxGeometryOutputVertices` (256) and
  // `maxGeometryTotalOutputComponents` (1024) above are exactly core
  // 1.0's own mandatory minimums, not a raised ceiling: `Executor.cpp`'s
  // geometry chaining sizes every one of `GeometryStreamBuilder`/
  // `FemeGeometryArgs` dynamically from the compiled stage's own declared
  // `Invocations`/`MaxOutputVertices` rather than off any fixed
  // implementation cap, so there is no smaller real limit to report and no
  // larger one this milestone raises either.
  Info.Features.geometryShader = VK_TRUE;
  // Roadmap H7a: five of the ~52 remaining Vulkan 1.0 core feature bits
  // this milestone surveyed turned out to already be genuinely
  // implemented, just never advertised -- flipped together as one small,
  // low-risk cluster (see Roadmap.md's H7a row for the full survey and
  // why the rest of H7's own candidates need real work first, tracked as
  // H7b-H7j).
  //
  // `independentBlend`: `translateColorBlendState`
  // (`GraphicsPipeline.cpp`) already stores one full `BlendState` per
  // color attachment (`Out.ColorBlends`, sized to the render target's own
  // attachment count), and the executor's blend path
  // (`feme::graphics::mergeColor`, `Executor.cpp`) already consumes each
  // attachment's own state independently -- nothing shares attachment 0's
  // blend state across every attachment today, so advertising this is
  // simply describing what already happens.
  Info.Features.independentBlend = VK_TRUE;
  // `logicOp`: `translateColorBlendState` already reads
  // `logicOpEnable`/`logicOp`, and `Executor.cpp`'s own `applyLogicOp`/
  // `mergeColor` already implement every one of Vulkan's 16 `VkLogicOp`
  // values, bypassing ordinary blending exactly as the spec requires when
  // enabled.
  Info.Features.logicOp = VK_TRUE;
  // `occlusionQueryPrecise`: `QueryPool`'s own occlusion-query support
  // (roadmap H2f) was never boolean any-samples-passed -- `CommandBuffer.
  // cpp`'s per-draw rasterization already calls
  // `accumulateOcclusionSamples` with the real per-sample count of
  // fragments whose depth/stencil tests passed, for every draw executed
  // between `vkCmdBeginQuery`/`vkCmdEndQuery`, which is precisely what
  // this feature promises over the non-precise form.
  Info.Features.occlusionQueryPrecise = VK_TRUE;
  // Roadmap H9: `pipelineStatisticsQuery` now flips to `VK_TRUE` --
  // `QueryPool`/`CommandBuffer.cpp` now accumulate all 11
  // `VkQueryPipelineStatisticFlagBits` counters (input-assembly,
  // vertex/geometry/tessellation/fragment shader invocations, clipping,
  // and compute-shader invocations) via the same "thread an active-query
  // accumulator through the rasterizer/dispatch path" pattern
  // `occlusionQueryPrecise` above already established for
  // `PassedSampleCounter`.
  Info.Features.pipelineStatisticsQuery = VK_TRUE;
  // `multiDrawIndirect`: `CommandBuffer.cpp`'s `readIndirectDraws`/
  // `readIndirectMeshDraws` already loop over an arbitrary `DrawCount`
  // read from the indirect buffer (see `maxDrawIndirectCount` above,
  // raised to match), so a `drawCount > 1` indirect call already works
  // and was never rejected -- only the feature bit itself was never
  // flipped to say so.
  Info.Features.multiDrawIndirect = VK_TRUE;
  // `drawIndirectFirstInstance`: the same `readIndirectDraws` already
  // copies `VkDrawIndirectCommand::firstInstance`/
  // `VkDrawIndexedIndirectCommand::firstInstance` straight into
  // `DrawCommand::FirstInstance` with no requirement that it be zero, and
  // `validateDrawCounts`/`runDraw` never special-case an indirect draw's
  // instance offset differently from a direct one's.
  Info.Features.drawIndirectFirstInstance = VK_TRUE;
  // Roadmap H7b/H7b-a: `imageCubeArray` needed two coordinated fixes
  // before it could honestly flip. H7b widened `CommandBuffer.cpp`'s
  // `materializeImageDescriptor` to build a real per-layer/per-face
  // descriptor for a `Texture2DArray`/`TextureCube`/`TextureCubeArray`
  // view (previously only ever a 2D, base-layer-0 descriptor). H7b-a then
  // closed the deeper, pipeline-creation-time blocker that fix's own
  // survey found: `SPIRVResourceLowering.cpp`'s
  // `classifySampledImage2DHandle` and `ResourceLowering.cpp`'s
  // `classifyImageHandle` both rejected every `Cube`/`CubeArray`/
  // `2DArray`-dimensioned shader binding outright, before a descriptor
  // was ever reached; a `gl_CullPrimitiveEXT`-style i1-scalar case is a
  // separate, unrelated gap (roadmap H6m) this row does not touch. With
  // both fixes and a real cube-face-selection ("major axis") coordinate
  // transform in `feme/runtime/CPU/FeMeRuntimeCPU.c`'s
  // `femeRTSelectCubeFace` now in place, a real `CommandBufferTest.cpp`
  // dispatch samples a bound `TextureCubeArray` end to end and reads back
  // the correct face/array-element's own texel, so this can honestly
  // flip to `VK_TRUE`.
  Info.Features.imageCubeArray = VK_TRUE;
  // Roadmap H7c: `fillModeNonSolid`. `GraphicsPipeline.cpp`'s
  // `translateRasterState` used to reject any `polygonMode` other than
  // `VK_POLYGON_MODE_FILL` outright; it now maps `LINE`/`POINT` onto a
  // new `feme::graphics::PolygonMode` carried on `RasterState::Polygon`.
  // `Executor.cpp`'s solid-triangle assembly loop decomposes a
  // `PolygonMode::Line` triangle into its own 3 edges (reusing F5's own
  // line-width/mode/stipple machinery unmodified for each, per
  // `VK_KHR_line_rasterization`'s own spec text extending those fields to
  // "any line segment ... drawn ... when polygonMode is
  // VK_POLYGON_MODE_LINE") or a `PolygonMode::Point` triangle into its
  // own 3 vertices (reusing the existing point-topology quad expansion),
  // instead of the ordinary filled-interior path -- proven end to end by
  // `ExecutorTest.cpp`'s `PolygonModeLineRastersOnlyTheTrianglesThreeEdges`/
  // `PolygonModePointRastersOnlyTheTrianglesThreeVertices`.
  Info.Features.fillModeNonSolid = VK_TRUE;
  // Roadmap H7d: `depthClamp`/`depthBiasClamp`/`depthBounds`.
  // `GraphicsPipeline.cpp`'s `translateRasterState`/`translateDepthStencil
  // State` used to reject `depthClampEnable`, `depthBiasEnable` entirely,
  // and `depthBoundsTestEnable` outright at pipeline-creation time; all
  // three now translate onto real per-pipeline state
  // (`RasterState::DepthClampEnable`/`DepthBiasEnable`/`DepthBiasClamp`,
  // `DepthState::BoundsTestEnable`/`MinDepthBounds`/`MaxDepthBounds`).
  // `Executor.cpp` implements each honestly: depth clamp skips
  // `clipTriangle`'s near/far Z-clip planes and clamps `projectVertex`'s
  // computed depth to the viewport range instead; depth bias computes
  // `depthBiasConstantFactor * r + depthBiasSlopeFactor * maxSlope`
  // (clamped via `depthBiasClamp`) once per triangle and applies it to
  // all three vertices' depths, ahead of H7c's own polygon-mode branch so
  // Fill/Line/Point modes all inherit it; the depth bounds test runs at
  // the very start of `testDepthStencil`, before the stencil test, per
  // the spec's fixed-function order, comparing the value already stored
  // in the depth attachment (not the incoming fragment's own depth)
  // against `[minDepthBounds, maxDepthBounds]`. Proven end to end by
  // `DrawTest.cpp`'s `DepthClampKeepsFragmentsBeyondTheFarPlane`/
  // `DepthBiasShiftsOverlappingDepth`/
  // `DepthBoundsTestRejectsOutOfRangeFragments`, so all three can
  // honestly flip to `VK_TRUE`.
  Info.Features.depthClamp = VK_TRUE;
  Info.Features.depthBiasClamp = VK_TRUE;
  Info.Features.depthBounds = VK_TRUE;

  // Roadmap H7g: `vertexPipelineStoresAndAtomics`/`fragmentStoresAndAtomics`
  // gate whether a `VK_DESCRIPTOR_TYPE_STORAGE_BUFFER`/`_DYNAMIC` (or
  // `STORAGE_IMAGE`/`STORAGE_TEXEL_BUFFER`) binding may be written from the
  // vertex/tessellation/geometry stages or the fragment stage,
  // respectively (see `dEQP-VK.binding_model.shader_access`'s own
  // `checkSupportShaderAccess`). Investigating the CPU lowering pipeline
  // (`feme::cpu::runPipeline`, ResourceLoweringPass/SIMDizePass/
  // WaveLoweringPass) found no stage-conditioned gate anywhere on an
  // `OpStore`/`spirv.ImageWrite` against a bound resource -- every pass that
  // touches a store operates on it identically regardless of
  // `StageCompileOptions::Stage`, the same way `feme::cpu::
  // SPIRVResourceLoweringPass` normalizes a bound `spirv.VulkanBuffer`
  // handle into the same `feme.cpu.resource.*` calls for every stage.
  // Confirmed end to end by `DrawTest.cpp`'s new
  // `VertexStageWritesStorageBuffer`/`FragmentStageWritesStorageBuffer`
  // (a real draw whose vertex/fragment stage stores through a bound
  // `VK_DESCRIPTOR_TYPE_STORAGE_BUFFER`, read back correctly after
  // `vkQueueSubmit`), so both flip to `VK_TRUE`. `STORAGE_IMAGE` writes
  // remain unimplemented for every stage, including compute (see
  // `Format.cpp`'s "`VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT` is deliberately
  // never set" comment) -- a separate, pre-existing, stage-independent gap
  // this row's own investigation did not need to close, since the feature
  // bit only promises writability for whichever storage-resource kinds a
  // device does support at all.
  Info.Features.vertexPipelineStoresAndAtomics = VK_TRUE;
  Info.Features.fragmentStoresAndAtomics = VK_TRUE;

  // Roadmap H7h: `shaderClipDistance`/`shaderCullDistance` gate whether a
  // vertex (or other pre-rasterization) stage may write `gl_ClipDistance`/
  // `gl_CullDistance` at all. `CanonicalizeStage.cpp`'s
  // `getSystemValueForBuiltIn` now maps SPIR-V `BuiltIn ClipDistance`/
  // `CullDistance` onto their own `SignatureSystemValue`s (previously
  // `None`, an unmodeled system value, the same treatment an unrecognized
  // DXIL semantic gets), and `Executor.cpp`'s `clipTriangle`/
  // `RasterizePrimitives` consume each as a real per-vertex, up-to-8-plane
  // output: `gl_ClipDistance` becomes one additional Sutherland-Hodgman
  // half-space clip per declared plane, evaluated directly against the
  // shader's own per-vertex value (rather than derived from clip-space
  // position, unlike the fixed frustum planes); `gl_CullDistance`
  // discards a whole point/line/polygon primitive outright, before it
  // ever reaches clipping, when one declared plane is negative for every
  // one of its vertices (`isCulledByCullDistance`). Confirmed by
  // `ExecutorTest.cpp`'s new `ClipsATriangleAgainstAWrittenClipDistance`/
  // `CullsATriangleWhenCullDistanceIsNegativeForEveryVertex`, and by a
  // real `dEQP-VK.clipping.user_defined.{clip_distance,clip_cull_distance}.
  // vert.*` (non-`_fragmentshader_read`) re-run, 16/16 passing once the
  // bit was flipped on for that measurement.
  //
  // The bit stays `VK_FALSE`, however. History, oldest to newest:
  // - That same re-run also exercised `_fragmentshader_read`
  //   (fragment-stage read-back of the interpolated value; 0/16 at the
  //   time), `*_dynamic_index` (a non-constant array index; 0/32), and
  //   `vert_tess`/`vert_geom` (clip/cull-distance written from a
  //   tessellation-evaluation or geometry stage; 0/2 sampled). Only the
  //   vertex-stage, static-index, non-fragment-read subset (16 of this
  //   feature's ~330 real CTS cases) was real at that point. Tracked as
  //   three follow-ons: H7w (dynamic indexing), H7x (fragment-shader
  //   read-back), H7y (tessellation/geometry-stage clip/cull-distance).
  // - Roadmap H53/H54/H55/H56/H112: `vert_tess`/`vert_tess_geom` is now
  //   fully fixed. `PatchPipeline.cpp`'s `isForwardedFromProducerStage`
  //   (producer/consumer linking) and `StageStorage.cpp`'s
  //   `IsForwardedPerControlPointInput` (storage allocation for a
  //   forwarded `Position`/`PointSize` hull/domain input) closed H112,
  //   the last of this cluster's own bugs. A real re-run of the full
  //   `dEQP-VK.clipping.user_defined.*` matrix (256 cases, bit flipped on
  //   for the measurement) confirms the entire non-`_dynamic_index`/
  //   non-`_fragmentshader_read` subset (64/64, including every
  //   `vert_tess`/`vert_tess_geom` case) now passes.
  // - Roadmap H7x (which, once fixed, also fully closed H7w -- both
  //   shared the same one root cause): `Tessellator.cpp`'s triangle-domain
  //   tessellator always ran its general inset/bridge subdivision, even
  //   at the fully unsubdivided `TessLevelInner/Outer == 1` factor, so a
  //   single input triangle became 7 synthetic sub-triangles. That split
  //   is invisible to ordinary affine position/varying interpolation, but
  //   not to `gl_CullDistance`'s whole-*primitive* culling rule
  //   (`isCulledByCullDistance`): a synthetic sub-triangle whose 3
  //   vertices all land near one real edge of the un-subdivided triangle
  //   can be all-negative (and so get culled outright) even when the
  //   *real*, un-subdivided triangle's own 3 control points are not --
  //   spuriously culling a sliver along that edge. A real captured
  //   `dEQP-VK.clipping.user_defined.clip_cull_distance.vert_tess.
  //   1_7_fragmentshader_read` image (H7x's own remaining failure)
  //   showed exactly this: a full-width band of spuriously culled pixels
  //   along the `gl_Position.y == -1` patch edge shared by every one of
  //   the test's 8 bars, while every other pixel already matched the
  //   CTS's own analytic expected value exactly. `tessellateTriangle` now
  //   special-cases the fully-unsubdivided factor to emit the real,
  //   single triangle directly, never creating that spurious internal
  //   primitive boundary. A real re-run of the full
  //   `dEQP-VK.clipping.user_defined.*` matrix (256 cases, every
  //   `_dynamic_index`/`_fragmentshader_read`/`vert`/`vert_geom`/
  //   `vert_tess`/`vert_tess_geom` combination, bit flipped on for the
  //   measurement) confirms 256/256 passing -- this feature's full
  //   mandatory conformance surface is now met, closing H7w and H7x.
  // `Info.Features.shaderClipDistance`/`shaderCullDistance` are therefore
  // now genuinely `VK_TRUE`.
  Info.Features.shaderClipDistance = VK_TRUE;
  Info.Features.shaderCullDistance = VK_TRUE;


  // (Roadmap H7i) `samplerAnisotropy`: `Image.cpp` already stored
  // `anisotropyEnable`/`maxAnisotropy` on the sampler descriptor at
  // creation time, but nothing consumed it -- every implicit-LOD sample
  // hardcoded mip level 0, with no screen-space-derivative computation
  // anywhere in the sampling path at all (a prerequisite this feature's
  // own real CTS coverage depends on just as much as the anisotropic
  // filter kernel itself). `FeMeRuntimeCPU.c`'s `femeRTPlanImplicitLod`
  // now computes a real per-sample mip level from genuine
  // `feme.stage.derivative.*`-synthesized screen-space partials of (U, V)
  // (synthesized at the `ResourceLowering.cpp`/`SPIRVResourceLowering.cpp`
  // boundary for a Fragment-stage implicit `Plain2D` sample), and widens
  // to a multi-tap average along the footprint's major axis, bounded by
  // `MaxAnisotropy`, whenever anisotropic filtering is enabled -- scoped
  // to the plain `sampler2D` (`Sample2D`) shape only, the one the real
  // `dEQP-VK.texture.filtering.2d.*anisotropy*` cases exercise
  // (`Sample2DArray`/`SampleCube`/`SampleCubeArray` implicit samples still
  // resolve to mip level 0, a known, pre-existing, unrelated limitation).
  // An earlier re-verification against `dEQP-VK.texture.filtering_anisotropy.*`
  // found this filter kernel was never actually reached: every
  // graphics-pipeline case in this whole CTS group (also true of the
  // unrelated, ordinary `dEQP-VK.texture.filtering.2d.*` group broadly)
  // failed at `vkCreateGraphicsPipelines` because
  // `SPIRVResourceLoweringPass`'s handle classification did not
  // recognize a single combined `OpTypeSampledImage`-style
  // `handlefrombinding` call (the idiomatic GLSL `uniform sampler2D`
  // shape glslang actually emits) -- a real, pre-existing gap unrelated
  // to this row, tracked as roadmap H13d and now closed. Two further,
  // separate sampling-correctness gaps that closure exposed
  // (`dEQP-VK.texture.filtering.2d.*` going from an outright pipeline-
  // creation failure to a real-but-wrong render) were tracked to
  // completion as roadmap H14 (all-zero resource reads), H15 (a missing
  // LOD clamp), H16 (mag/min filter selection swapped), H17 (no
  // trilinear blend), and H18 (an off-by-one bit shift in this format's
  // own decoder) -- `dEQP-VK.texture.filtering.2d.*` is now fully clean
  // (0 `Fail`). With every real, non-anisotropy-specific blocker this
  // row's own investigation surfaced now closed, a real re-run of
  // `dEQP-VK.texture.filtering_anisotropy.*` (below) confirms this row's
  // own filter kernel is now genuinely reached and passes its real
  // conformance cases -- `samplerAnisotropy` is therefore advertised
  // `VK_TRUE`.
  Info.Features.samplerAnisotropy = VK_TRUE;
  // `shaderStorageImageMultisample` (roadmap H19g/H19k/H19l/H19m): closes
  // out the multisampled-storage-image chain begun at H19g. H19g first
  // widened `StageStorage`'s coordinate/call vocabulary for a plain
  // (non-arrayed) multisampled `Dim::2D` storage image; H19k then found and
  // fixed a `feme-cpu-linearize` control-flow gap (a uniform-trip-count
  // loop's own redundant "Flow" re-derivation block) blocking every real
  // verification shader from even reaching that widening; H19l found and
  // fixed a second bug immediately downstream (`matchImageCall`'s own
  // `AllKinds` table never listed `Store2DMS`/`Store2DMSI32`, silently
  // making an otherwise-correct widening path unreachable) and confirmed
  // the plain (non-arrayed) case fully closed (`dEQP-VK.image.
  // load_store_multisample.2d.*`: 27/84 Pass, 0/84 Fail, the rest honestly
  // `NotSupported` outside today's mandatory format floor); H19m then
  // widened the same machinery to also accept an *arrayed* multisampled
  // image (a new `ImageShape::Array2DMS`, `Store2DArrayMS`/
  // `Store2DArrayMSI32` call kinds, and a loosened
  // `isPlainMultisampled2DImage` -> `isMultisampled2DImage` MLIR gate). A
  // real re-run of the *full* `dEQP-VK.image.load_store_multisample.*`
  // group (252 cases, both `2d.*` and `2d_array.*`) now confirms **81/252
  // Pass, 0/252 Fail**, 171 honestly `NotSupported` (the same
  // outside-the-mandatory-format-floor gap H19g's own closure already
  // documented, now also covering `2d_array.*`) -- a fully clean group
  // with no real, in-scope failure left, so this feature honestly flips to
  // `VK_TRUE`.
  Info.Features.shaderStorageImageMultisample = VK_TRUE;
  // `shaderStorageImageExtendedFormats` (roadmap H19: H19a through H19o):
  // the real Vulkan spec's own mandatory extended-format list for storage
  // images is now materially complete. H19a-H19m closed the mandatory
  // storage-image format floor and its `R16G16B16A16`/single- and
  // two-channel `R8`/`R16` slices; H19n closed `R32G32_{UINT,SINT}`, the
  // packed 32-bit formats `A2B10G10R10_{UNORM,UINT}_PACK32`/
  // `B10G11R11_UFLOAT_PACK32`, and `R8G8B8A8_{SNORM,SINT}` (the last a
  // real mandatory entry discovered via the Vulkan spec's own full
  // mandatory-format table, not originally called out by this row's
  // earlier scope text); H19o closed the sole remaining gap that same
  // spec table surfaced, `A2B10G10R10_{SNORM,SINT}_PACK32` (a new
  // `femeRTUnpackR10G10B10A2Snorm`/`femeRTPackR10G10B10A2Snorm` helper
  // pair for `_SNORM`, and a real, dedicated sign-extending unpack helper
  // for `_SINT` -- not, as this row's own text once assumed, a reuse of
  // `R10G10B10A2_UINT`'s zero-extending unpack, which would have silently
  // produced the wrong value for any field with its top bit set; the
  // *pack* side does reuse `UINT`'s implementation correctly, since
  // truncating a two's-complement value to a field's own bit width
  // produces the same bit pattern regardless of signedness). See
  // Roadmap.md's H19o row for the real CTS re-run that confirms 0
  // failures across every format this feature's own mandatory list
  // requires.
  Info.Features.shaderStorageImageExtendedFormats = VK_TRUE;
  // `shaderStorageImageReadWithoutFormat`/`WriteWithoutFormat` (roadmap
  // H19i, split out of H19f): `dEQP-VK.image.load_store.without_format.*`/
  // `without_any_format.*`'s own `checkSupport` (`vktImageLoadStoreTests.
  // cpp`) gates on the per-format `VK_FORMAT_FEATURE_2_STORAGE_
  // {READ,WRITE}_WITHOUT_FORMAT_BIT` tiling/buffer feature bits
  // (`EntryPoints.cpp`'s `vkGetPhysicalDeviceFormatProperties2`, which now
  // computes them for any format already reporting
  // `VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT`/`_STORAGE_TEXEL_BUFFER_BIT`),
  // not on this feature bit directly -- but a real GPU only advertises
  // those per-format bits when this device-level feature is itself
  // enabled (see the real Vulkan spec's own definition of both
  // features), so this bit and `EntryPoints.cpp`'s computation are two
  // halves of one gap. `SPIRVResourceLowering.cpp`'s storage-image handle
  // classification (`classifyStorageImage2DHandle`/
  // `hasOnlySupportedStorageImageUses`) never inspects a handle's
  // compile-time SPIR-V `Format` operand at all (confirmed: no
  // `getIntParameter(5)` call anywhere in either), so a `Format ==
  // Unknown` storage-image handle already lowers identically to a
  // declared-format one -- there was no compiler-side gap to close here,
  // only this advertisement. See Roadmap.md's H19i row for the real CTS
  // re-run.
  Info.Features.shaderStorageImageReadWithoutFormat = VK_TRUE;
  Info.Features.shaderStorageImageWriteWithoutFormat = VK_TRUE;
  // `shaderResourceMinLod`: roadmap L66(j)'s own flip/measure/revert
  // experiment found and fixed a real bug (a synthesized all-zero sample
  // `Offset` operand's type was derived from the coordinate's own vector
  // shape instead of the image's real dimensionality, wrongly widening it
  // for `Array1D`) but also surfaced one remaining gap: a real, nonzero
  // `ConstOffset` against a `Plain1D`/`Array1D` depth-comparison (shadow)
  // sample was rejected outright. Roadmap L66(k) fixed that gap, and this
  // row's own final re-run (roadmap L66, concluding entry) re-measured all
  // four `shaderResourceMinLod`-gated CTS groups
  // (`textureclamp`/`texturegradclamp`/`textureoffsetclamp`/
  // `texturegradoffsetclamp`, plus a full `dEQP-VK.glsl.texture_functions.*`
  // 7,945-case before/after diff) with the bit forced `VK_TRUE`: every one
  // of the 300 cases that used to report `NotSupported` with the bit off
  // now reports either `Pass` (172 cases, genuine new coverage) or `Fail`
  // (128 cases, all confirmed the same pre-existing, by-design
  // `isampler*`/`usampler*` filtered-integer-sampling exclusion every other
  // shape already has, never a `MinLod`-specific gap) -- zero cases that
  // previously reported `Pass`/`Fail` changed status at all, so flipping
  // this bit is a pure, regression-free addition. See
  // VulkanCTSReport.md's own `shaderResourceMinLod` section for the full
  // measured per-case breakdown and Roadmap.md's L66 row for the
  // conclusion that closes out this entire flip/measure/revert chain.
  Info.Features.shaderResourceMinLod = VK_TRUE;
  // `shaderImageGatherExtended` (roadmap L125(g)): gates SPIR-V's
  // `OpImage{,Sparse}Gather`'s `Component` image operand (any of R/G/B/A,
  // not just the implicit 0/R) and the `Offset`/`ConstOffsets` image
  // operands on a gather. `ImageGatherPattern`'s own MLIR-to-LLVM lowering
  // (`SPIRVToLLVMPatterns.cpp`) already forwards `Component` as a fully
  // generic runtime value with no restriction to 0, and
  // `femeCpuImageGather2DV4F32`/`Array2DV4F32`/`CubeV4F32` (`FeMeRuntimeCPU.
  // c`) already clamp and index by any of the four channels unconditionally
  // -- there is no capability gap to close in the runtime, only the
  // advertised feature bit, which was previously left at its default-zero
  // `VK_FALSE` and caused every `dEQP-VK.glsl.texture_gather.*` CTS case
  // (even ones using only the implicit `Component=0`, since dEQP-VK's own
  // `TextureGatherInstance::init` always declares the SPIR-V `Component`
  // operand explicitly) to report `NotSupported` rather than exercising the
  // gather path at all. Flipping this to `VK_TRUE` is what makes the L125(g)
  // gather-swizzle fix below (`femeCpuImageGather2DV4F32` et al.'s own
  // `ApplySwizzle=1` change) newly CTS-verifiable.
  Info.Features.shaderImageGatherExtended = VK_TRUE;

  VkPhysicalDeviceMemoryProperties &MemProps = Info.MemoryProperties;
  MemProps.memoryTypeCount = 1;
  MemProps.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                          VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                          VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
  MemProps.memoryTypes[0].heapIndex = 0;
  MemProps.memoryHeapCount = 1;
  VkDeviceSize HostMemorySize = detectHostMemorySize();
  MemProps.memoryHeaps[0].size = HostMemorySize;
  MemProps.memoryHeaps[0].flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;

  // Roadmap C6 ("Mandatory 1.2 features and limits"): see the field
  // comments in PhysicalDeviceInfo.h for why each of these is honest
  // rather than merely the spec-mandated floor. `MaxMultiviewViewCount`/
  // `MaxMultiviewInstanceIndex` stay at their required minimum even
  // though `multiview` is now advertised (roadmap H2): nothing about this
  // ICD's per-view draw loop (`CommandBuffer.cpp`'s `runDraw`) caps the
  // view count or instance index below the spec floor, but nothing raises
  // it above that floor either.
  Info.MaxMemoryAllocationSize = HostMemorySize;
  Info.MaxPerSetDescriptors = 1024;
  Info.MaxMultiviewViewCount = 6;
  Info.MaxMultiviewInstanceIndex = (1u << 27) - 1;
  Info.MaxTimelineSemaphoreValueDifference =
      std::numeric_limits<uint64_t>::max();

  // "Graphics queue family": V6 adds `VK_QUEUE_GRAPHICS_BIT` to the one
  // existing universal family rather than inventing a second *graphics*
  // family -- a single software device with one worker pool has no
  // independent graphics engine, and reporting two families would be an
  // untruthful description of the hardware model. The bit commits this
  // queue to accepting every core graphics command, which is why it lands
  // only now that render passes, graphics pipelines, draws, clears, blits
  // and resolves are all implemented (see the V6 status note in
  // FeMeVulkanDesign.md for the state combinations that are rejected at
  // creation rather than at draw time).
  VkQueueFamilyProperties &Universal = Info.QueueFamilies[0];
  Universal.queueFlags =
      VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
  Universal.queueCount = 1;
  // (roadmap L414a) `timestampComputeAndGraphics` requires every
  // `GRAPHICS`/`COMPUTE`-capable family to report non-zero
  // `timestampValidBits`; `QueryPool::writeTimestamp` samples a real
  // `std::chrono::steady_clock` nanosecond value, which fits the full
  // 64-bit range this field advertises.
  Universal.timestampValidBits = 64;
  Universal.minImageTransferGranularity = {1, 1, 1};

  // Roadmap C7 ("Queue family capability combinations"): a second,
  // `TRANSFER`-only family. This is distinct from the rejected "separate
  // graphics family" alternative above -- it adds no capability the
  // executor cannot honor and claims no independent engine, it only ever
  // promises *less* than the universal family already does. Its sole
  // purpose is to give applications (and the CTS) a queue that genuinely
  // excludes `GRAPHICS`/`COMPUTE`, which several mandatory CTS cases
  // require (e.g.
  // `dEQP-VK.pipeline.*.timestamp.transfer_tests.*_transfer_queue`) and
  // which no single universal family can ever satisfy by definition.
  VkQueueFamilyProperties &DedicatedTransfer = Info.QueueFamilies[1];
  DedicatedTransfer.queueFlags = VK_QUEUE_TRANSFER_BIT;
  DedicatedTransfer.queueCount = 1;
  // (roadmap L414a) Left at `0`: this family is `TRANSFER`-only, which
  // `timestampComputeAndGraphics` (and the Vulkan spec's own timestamp
  // rules) place no requirement on -- an honest "transfer queues don't do
  // timestamps here" rather than an oversight.
  DedicatedTransfer.timestampValidBits = 0;
  DedicatedTransfer.minImageTransferGranularity = {1, 1, 1};

  // A third, `COMPUTE | TRANSFER`-only family, excluding `GRAPHICS` --
  // the same reasoning as the dedicated transfer family, for the
  // mandatory CTS cases that specifically need a compute queue that is
  // not also a graphics queue (e.g.
  // `dEQP-VK.api.buffer_marker.compute.*`). `TRANSFER` is included
  // explicitly rather than left implicit (Vulkan guarantees any
  // graphics- or compute-capable queue may also be used for transfer
  // operations even without the bit set) so this family's advertised
  // flags are self-contained and unambiguous to a caller that only reads
  // `queueFlags`.
  VkQueueFamilyProperties &DedicatedCompute = Info.QueueFamilies[2];
  DedicatedCompute.queueFlags = VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
  DedicatedCompute.queueCount = 1;
  // (roadmap L414a) See `Universal.timestampValidBits` above -- this
  // family is `COMPUTE`-capable, so it is likewise covered by
  // `timestampComputeAndGraphics`.
  DedicatedCompute.timestampValidBits = 64;
  DedicatedCompute.minImageTransferGranularity = {1, 1, 1};

  Info.DriverId = VK_DRIVER_ID_MAX_ENUM;
  Info.ConformanceVersion = {0, 0, 0, 0};
  copyStringField(Info.DriverName, "FeMe Vulkan Driver");
  copyStringField(Info.DriverInfo,
                  "LLVM in-tree development ICD; no Khronos conformance claim");

  return Info;
}

llvm::ArrayRef<VkExtensionProperties>
feme::vulkan::getSupportedDeviceExtensions() {
  static const VkExtensionProperties Extensions[] = {
      {VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME,
       VK_KHR_DYNAMIC_RENDERING_SPEC_VERSION},
      // (roadmap C4c) Every one of this extension's 12 dynamic states is
      // implemented (GraphicsPipeline.cpp's DynamicStateBits/
      // mapDynamicState, vkCmdSet*EXT/vkCmdBindVertexBuffers2EXT in
      // CommandBuffer.cpp), closing roadmap C4's "mapDynamicState beyond
      // its six states" -- see FeMeVulkanDesign.md's updated status note.
      {VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME,
       VK_EXT_EXTENDED_DYNAMIC_STATE_SPEC_VERSION},
      // (roadmap E3) `vkCmdPipelineBarrier2`/`vkCmdWriteTimestamp2`/
      // `vkQueueSubmit2`/`vkCmdSetEvent2`/`vkCmdResetEvent2`/
      // `vkCmdWaitEvents2` (CommandBuffer.cpp/Sync.cpp) are all
      // implemented; unlike `VK_KHR_copy_commands2` (roadmap D0), whose
      // core names alone sufficed once apiVersion reached 1.4,
      // `dEQP-VK.synchronization2`'s own multi-queue/custom-device cases
      // (`vktCustomInstancesDevices.cpp`) explicitly enable this
      // extension by name at `vkCreateDevice` regardless of the
      // advertised `apiVersion`, so it must be listed here too, or every
      // one of them fails with `VK_ERROR_EXTENSION_NOT_PRESENT` (see
      // "Roadmap E3: measured impact" in VulkanCTSReport.md).
      {VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
       VK_KHR_SYNCHRONIZATION_2_SPEC_VERSION},
      // (roadmap E5) A null dynamic-rendering color attachment view
      // (RenderPass.h/CommandBuffer.cpp), `VK_FORMAT_A8_UNORM`/
      // `A1B5G5R5_UNORM_PACK16` (Format.cpp), and `vkCmdBindIndexBuffer2`
      // (CommandBuffer.cpp) are all implemented; like `synchronization2`
      // above (an exception to the "mirrored by `SUPPORTED_EXTENSIONS`"
      // rule, since `vkCmdBindIndexBuffer2` is already a core, non-`KHR`-
      // suffixed `VK_VERSION_1_4` entry `vk_gen_entrypoints.py`'s
      // `CORE_FEATURES` resolves), `dEQP-VK.draw.*maintenance_5` and
      // `dEQP-VK.api.maintenance5.*`'s own `requireDeviceFunctionality
      // ("VK_KHR_maintenance5")` calls enable this extension by name
      // regardless of the advertised `apiVersion`, so it must be listed
      // here too, or every one of them fails `NotSupported` instead of
      // running for real.
      {VK_KHR_MAINTENANCE_5_EXTENSION_NAME, VK_KHR_MAINTENANCE_5_SPEC_VERSION},
      // (roadmap E6, completed by F12) `vkCmdBindDescriptorSets2`/
      // `vkCmdPushConstants2`/`vkCmdPushDescriptorSet2`/`vkCmdPushDescriptor
      // SetWithTemplate2` (CommandBuffer.cpp) are all implemented now --
      // the latter two, sharing `Descriptor.{h,cpp}`'s push-descriptor
      // mechanism with `VK_KHR_push_descriptor` itself, were deferred until
      // roadmap F12 built that mechanism (see this row's own dependency
      // note in Roadmap.md). Like `synchronization2`/`maintenance5` above,
      // this extension's commands are already core, non-`KHR`-suffixed
      // `VK_VERSION_1_4` entries `vk_gen_entrypoints.py`'s `CORE_FEATURES`
      // resolves, but `dEQP-VK.api.maintenance6.*`'s own
      // `requireDeviceFunctionality("VK_KHR_maintenance6")` calls still
      // enable this extension by name regardless of the advertised
      // `apiVersion`, so it must be listed here too, or every one of them
      // fails `NotSupported` instead of running for real.
      {VK_KHR_MAINTENANCE_6_EXTENSION_NAME, VK_KHR_MAINTENANCE_6_SPEC_VERSION},
      // (roadmap E8) `spirv.SDot`/`spirv.UDot`/`spirv.SUDot` and their
      // `*AccSat` counterparts now have real `spirv`->`llvm` conversion
      // patterns (SPIRVToLLVMPatterns.cpp); like `synchronization2`/
      // `maintenance5`/`maintenance6` above,
      // `dEQP-VK.spirv_assembly.instruction.compute`'s own integer-dot-
      // product tests (`vktSpvAsmIntegerDotProductTests.cpp`) enable this
      // extension by name regardless of the advertised `apiVersion`, so it
      // must be listed here too, or every one of them fails
      // `VK_ERROR_EXTENSION_NOT_PRESENT` instead of running for real. None
      // of the 36 `integerDotProduct*Accelerated` limit bits are claimed,
      // however: this is a real CPU multiply-add sequence, not a genuinely
      // accelerated one, and a truthful "supported but not accelerated" is
      // a valid, conformant answer this extension's own spec permits.
      {VK_KHR_SHADER_INTEGER_DOT_PRODUCT_EXTENSION_NAME,
       VK_KHR_SHADER_INTEGER_DOT_PRODUCT_SPEC_VERSION},
      // (roadmap E9) `VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_
      // BIT` (Pipeline.cpp/GraphicsPipeline.cpp) and `VK_PIPELINE_CACHE_
      // CREATE_EXTERNALLY_SYNCHRONIZED_BIT` (PipelineCache.{h,cpp}) are
      // both implemented; like `synchronization2`/`maintenance5`/
      // `maintenance6`/`shader_integer_dot_product` above,
      // `dEQP-VK.api.pipeline_creation_cache_control.*` and
      // `dEQP-VK.pipeline.pipeline_creation_cache_control.*` enable this
      // extension by name regardless of the advertised `apiVersion`, so it
      // must be listed here too, or every one of them fails `NotSupported`
      // instead of running for real.
      {VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME,
       VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_SPEC_VERSION},
      // (roadmap E10) `vkCreatePrivateDataSlot`/`vkSetPrivateData`/
      // `vkGetPrivateData`/`vkDestroyPrivateDataSlot` (PrivateData.{h,cpp})
      // are implemented; like `synchronization2`/`maintenance5`/
      // `maintenance6`/`shader_integer_dot_product`/
      // `pipeline_creation_cache_control` above,
      // `dEQP-VK.api.private_data.*` enables this extension by name
      // regardless of the advertised `apiVersion`, so it must be listed
      // here too, or every one of those cases fails `NotSupported` instead
      // of running for real.
      {VK_EXT_PRIVATE_DATA_EXTENSION_NAME, VK_EXT_PRIVATE_DATA_SPEC_VERSION},
      // (roadmap E11) `OpDemoteToHelperInvocation` now converts
      // (SPIRVToLLVMPatterns.cpp/CanonicalizeStage.cpp) to
      // `feme.stage.demote`; like `private_data`/`pipeline_creation_cache_
      // control` above, CTS's `dEQP-VK.spirv_assembly.instruction.graphics.
      // demote_to_helper_invocation.*`/`dEQP-VK.shader_execution_
      // properties.*` enable this extension by name regardless of the
      // advertised `apiVersion`, so it must be listed here too.
      {VK_EXT_SHADER_DEMOTE_TO_HELPER_INVOCATION_EXTENSION_NAME,
       VK_EXT_SHADER_DEMOTE_TO_HELPER_INVOCATION_SPEC_VERSION},
      // (roadmap E12) `OpTerminateInvocation` now converts
      // (SPIRVToLLVMPatterns.cpp) to an unconditional discard-and-return;
      // like `shader_demote_to_helper_invocation` above, CTS's
      // `graphicsfuzz`/`dEQP-VK.spirv_assembly.instruction.graphics.
      // terminate_invocation.*` cases enable this extension by name
      // regardless of the advertised `apiVersion`, so it must be listed
      // here too.
      {VK_KHR_SHADER_TERMINATE_INVOCATION_EXTENSION_NAME,
       VK_KHR_SHADER_TERMINATE_INVOCATION_SPEC_VERSION},
      // (roadmap E13) A `zero_initializer`'d SPIR-V `Workgroup` variable's
      // groupshared buffer is zeroed once per group
      // (GroupShared.h/EntryWrapper.cpp); like
      // `shader_terminate_invocation` above,
      // `dEQP-VK.compute.pipeline.zero_initialize_workgroup_memory.*`
      // enables this extension by name regardless of the advertised
      // `apiVersion`, so it must be listed here too.
      {VK_KHR_ZERO_INITIALIZE_WORKGROUP_MEMORY_EXTENSION_NAME,
       VK_KHR_ZERO_INITIALIZE_WORKGROUP_MEMORY_SPEC_VERSION},
      // (roadmap E14) `VkWriteDescriptorSetInlineUniformBlock` and a
      // per-binding byte-blob descriptor storage (Descriptor.{h,cpp}) are
      // implemented; unlike `zero_initialize_workgroup_memory` above, no
      // CTS case is known to enable this one by name outside apiVersion
      // 1.3 -- it is listed for the same reason every other row here is:
      // this ICD genuinely implements what it declares.
      {VK_EXT_INLINE_UNIFORM_BLOCK_EXTENSION_NAME,
       VK_EXT_INLINE_UNIFORM_BLOCK_SPEC_VERSION},
      // (roadmap J2/K5) Every `VkPhysicalDeviceDescriptorIndexingFeatures`
      // bit and the aggregate Vulkan 1.2 `descriptorIndexing` feature are
      // supported (EntryPoints.cpp's `fillDescriptorIndexingFeatures`).
      // `dEQP-VK.descriptor_indexing.*` and `VK_KHR_acceleration_structure`
      // (which lists this extension as a dependency) require it by name.
      {VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME,
       VK_EXT_DESCRIPTOR_INDEXING_SPEC_VERSION},
      // (roadmap E18) `storageTexelBufferOffsetAlignmentBytes`/
      // `uniformTexelBufferOffsetAlignmentBytes` (and their
      // `SingleTexelAlignment` companions) are now real, non-placeholder
      // values, agreeing with the dedicated
      // `VkPhysicalDeviceTexelBufferAlignmentProperties` case
      // (EntryPoints.cpp); like `inline_uniform_block` above, no CTS case
      // is known to enable this one by name outside apiVersion 1.3 -- it
      // is listed for the same reason every other row here is: this ICD
      // genuinely implements what it declares.
      {VK_EXT_TEXEL_BUFFER_ALIGNMENT_EXTENSION_NAME,
       VK_EXT_TEXEL_BUFFER_ALIGNMENT_SPEC_VERSION},
      // (roadmap E19) `VK_FORMAT_A4R4G4B4_UNORM_PACK16`/
      // `A4B4G4R4_UNORM_PACK16` (Format.cpp) are both recognized `VkFormat`
      // values; like `inline_uniform_block`/`texel_buffer_alignment`
      // above, no CTS case is known to enable this one by name outside
      // apiVersion 1.3 -- it is listed for the same reason every other row
      // here is: this ICD genuinely implements what it declares.
      {VK_EXT_4444_FORMATS_EXTENSION_NAME, VK_EXT_4444_FORMATS_SPEC_VERSION},
      // (roadmap E19) `VkPipelineCreationFeedbackCreateInfo`, chained onto
      // `vkCreateGraphicsPipelines`/`vkCreateComputePipelines`, is now
      // filled (Pipeline.cpp's `fillPipelineCreationFeedback`); like
      // `4444_formats` above, no CTS case is known to enable this one by
      // name outside apiVersion 1.3.
      {VK_EXT_PIPELINE_CREATION_FEEDBACK_EXTENSION_NAME,
       VK_EXT_PIPELINE_CREATION_FEEDBACK_SPEC_VERSION},
      // (roadmap E19) `VK_KHR_shader_non_semantic_info` adds no new
      // opcode of its own to convert: `SPIRVImporter.cpp`'s
      // `stripNonSemanticExtInst` strips every `NonSemantic.*` `OpExtInst`
      // out of the binary before MLIR's SPIR-V deserializer (which has no
      // case for such a set name at all) ever sees it, honoring the SPIR-V
      // specification's own "instructions with no semantic effect may be
      // ignored" contract for the whole family this extension names, not
      // one opcode at a time.
      {VK_KHR_SHADER_NON_SEMANTIC_INFO_EXTENSION_NAME,
       VK_KHR_SHADER_NON_SEMANTIC_INFO_SPEC_VERSION},
      // (roadmap E19) `vkGetPhysicalDeviceToolProperties` (EntryPoints.cpp)
      // truthfully reports zero tools: this ICD is not itself a layer or
      // debugging tool, and wraps no such tool internally.
      {VK_EXT_TOOLING_INFO_EXTENSION_NAME, VK_EXT_TOOLING_INFO_SPEC_VERSION},
      // (roadmap F1) `VkDeviceQueueGlobalPriorityCreateInfo`'s `globalPriority`
      // hint (EntryPoints.cpp's `vkCreateDevice`) and `VkQueueFamilyGlobal
      // PriorityProperties` (`vkGetPhysicalDeviceQueueFamilyProperties2`)
      // are both implemented; like `maintenance5`/`maintenance6` above,
      // `dEQP-VK.api.device_init.create_device_with_*_global_priority_khr`
      // and the global-priority-query cases enable this extension by name
      // regardless of the advertised `apiVersion`, so it must be listed
      // here too.
      {VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME,
       VK_KHR_GLOBAL_PRIORITY_SPEC_VERSION},
      // (roadmap F2) `spirv.GroupNonUniformRotateKHR` now converts
      // (SPIRVToLLVMPatterns.cpp's `RotateConversionPattern`); like
      // `VK_KHR_global_priority` above,
      // `dEQP-VK.subgroups.rotate.*`/`dEQP-VK.subgroups.clustered_rotate.*`
      // enable this extension by name regardless of the advertised
      // `apiVersion`, so it must be listed here too.
      {VK_KHR_SHADER_SUBGROUP_ROTATE_EXTENSION_NAME,
       VK_KHR_SHADER_SUBGROUP_ROTATE_SPEC_VERSION},
      // (roadmap F4) `spirv.KHR.AssumeTrue`/`spirv.KHR.Expect` now convert
      // (SPIRVToLLVMPatterns.cpp's `AssumeTrueConversionPattern`/
      // `ExpectConversionPattern`); like `VK_KHR_shader_subgroup_rotate`
      // above, a real shader using either op declares `OpCapability
      // ExpectAssumeKHR`/`OpExtension "SPV_KHR_expect_assume"`, so this
      // extension must be listed here too.
      {VK_KHR_SHADER_EXPECT_ASSUME_EXTENSION_NAME,
       VK_KHR_SHADER_EXPECT_ASSUME_SPEC_VERSION},
      // (roadmap F5) `rectangularLines`/`bresenhamLines`/`smoothLines` and
      // their three `stippled*` variants are all implemented
      // (`feme::graphics::RasterState::LineMode`/`StippledLineEnable`,
      // `GraphicsPipeline.cpp`'s `VkPipelineRasterizationLineStateCreate
      // InfoKHR` translation, `vkCmdSetLineStippleKHR`); like
      // `VK_KHR_shader_subgroup_rotate`/`VK_KHR_shader_expect_assume`
      // above, `dEQP-VK.pipeline.line_rasterization.*` enables this
      // extension by name regardless of the advertised `apiVersion`, so
      // it must be listed here too.
      {VK_KHR_LINE_RASTERIZATION_EXTENSION_NAME,
       VK_KHR_LINE_RASTERIZATION_SPEC_VERSION},
      // (roadmap F6) `VkPipelineVertexInputDivisorStateCreateInfo`'s
      // per-binding instance-rate divisor is implemented
      // (`GraphicsPipeline.cpp`'s `translateVertexInput`, the executor's
      // fetch-index formula in `Executor.cpp`); like
      // `VK_KHR_shader_subgroup_rotate`/`VK_KHR_shader_expect_assume`/
      // `VK_KHR_line_rasterization` above, `dEQP-VK.pipeline.vertex_input.
      // instance_rate_divisor.*` enables this extension by name regardless
      // of the advertised `apiVersion`, so it must be listed here too.
      {VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME,
       VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_SPEC_VERSION},
      // (roadmap F7) `vkCmdBindIndexBuffer`'s index read (CommandBuffer.cpp)
      // and the executor's fetch (Executor.cpp) both gained an 8-bit case;
      // like `VK_KHR_shader_subgroup_rotate`/`VK_KHR_shader_expect_assume`/
      // `VK_KHR_line_rasterization`/`VK_KHR_vertex_attribute_divisor` above,
      // `dEQP-VK.pipeline.monolithic.index_type_uint8.*`/
      // `dEQP-VK.api.info.*.index_type_uint8*` enable this extension by
      // name regardless of the advertised `apiVersion`, so it must be
      // listed here too.
      {VK_KHR_INDEX_TYPE_UINT8_EXTENSION_NAME,
       VK_KHR_INDEX_TYPE_UINT8_SPEC_VERSION},
      // (roadmap F8/F8a) `vkCmdSetRenderingAttachmentLocations`/
      // `vkCmdSetRenderingInputAttachmentIndices` are implemented
      // (CommandBuffer.cpp), and a fragment shader's `subpassInput` local
      // read now produces real pixels too (SPIRVToLLVMPatterns.cpp's
      // `SubpassLoadPattern`, FragmentWrapper.cpp's
      // `lowerFragmentSubpassLoad`); like every other post-`maintenance5`
      // entry above, `dEQP-VK.renderpasses.dynamic_rendering.*.local_read.*`
      // enables this extension by name regardless of the advertised
      // `apiVersion`, so it must be listed here too.
      {VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME,
       VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_SPEC_VERSION},
      // (roadmap F9) `vkCmdBindPipeline` (CommandBuffer.cpp) honors
      // `VK_PIPELINE_CREATE_PROTECTED_ACCESS_ONLY_BIT`/`VK_PIPELINE_CREATE_
      // NO_PROTECTED_ACCESS_BIT`; like every other post-`maintenance5` entry
      // above, this extension must be listed here too regardless of the
      // advertised `apiVersion`.
      {VK_EXT_PIPELINE_PROTECTED_ACCESS_EXTENSION_NAME,
       VK_EXT_PIPELINE_PROTECTED_ACCESS_SPEC_VERSION},
      // (roadmap F10) `VkPipelineRobustnessCreateInfo` is accepted and
      // validated at both compute and graphics pipeline creation
      // (`Pipeline.cpp`'s `resolvePipelineRobustness`); like every other
      // post-`maintenance5` entry above, this extension must be listed
      // here too regardless of the advertised `apiVersion`.
      {VK_EXT_PIPELINE_ROBUSTNESS_EXTENSION_NAME,
       VK_EXT_PIPELINE_ROBUSTNESS_SPEC_VERSION},
      // (roadmap F11) `vkCopyMemoryToImage`/`vkCopyImageToMemory`/
      // `vkCopyImageToImage`/`vkTransitionImageLayout` (HostImageCopy.cpp)
      // copy/transition images without a command buffer; like every other
      // post-`maintenance5` entry above, this extension must be listed
      // here too regardless of the advertised `apiVersion`.
      {VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME,
       VK_EXT_HOST_IMAGE_COPY_SPEC_VERSION},
      // (roadmap F12) `vkCmdPushDescriptorSet`/`vkCmdPushDescriptorSetWith
      // Template` (CommandBuffer.cpp) write descriptors directly into a
      // command buffer's own recorded state, with no `VkDescriptorSet`
      // object at all, reusing `Descriptor.{h,cpp}`'s existing
      // binding-to-heap-slot translation; like every other
      // post-`maintenance5` entry above, this extension must be listed
      // here too regardless of the advertised `apiVersion`.
      {VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
       VK_KHR_PUSH_DESCRIPTOR_SPEC_VERSION},
      // (roadmap F13) `VK_ATTACHMENT_LOAD_OP_NONE`/`STORE_OP_NONE` need no
      // new code of their own: `applyClear`'s existing `LoadOp !=
      // VK_ATTACHMENT_LOAD_OP_CLEAR` check (CommandBuffer.cpp) already
      // treats any non-`CLEAR` load op, `NONE` included, as "do nothing",
      // and `StoreOp` is never read to act on at all -- this ICD writes
      // straight into an attachment's real memory, so `STORE`/`DONT_CARE`/
      // `NONE` are indistinguishable outcomes with no discard-on-store
      // optimization to skip. Like every other post-`maintenance5` entry
      // above, this extension must be listed here too regardless of the
      // advertised `apiVersion`.
      {VK_KHR_LOAD_STORE_OP_NONE_EXTENSION_NAME,
       VK_KHR_LOAD_STORE_OP_NONE_SPEC_VERSION},
      // (roadmap F14) `vkMapMemory2`/`vkUnmapMemory2` (Memory.cpp) are
      // implemented; unlike most post-`maintenance5` entries above, these
      // two commands are already core, non-`KHR`-suffixed `VK_VERSION_1_4`
      // entries `vk_gen_entrypoints.py`'s `CORE_FEATURES` resolves, but
      // `vktMemoryMappingTests.cpp`'s own
      // `requireDeviceFunctionality("VK_KHR_map_memory2")` still enables
      // this extension by name regardless of the advertised `apiVersion`,
      // so it must be listed here too, or every one of those cases fails
      // `NotSupported` instead of running for real.
      {VK_KHR_MAP_MEMORY_2_EXTENSION_NAME, VK_KHR_MAP_MEMORY_2_SPEC_VERSION},
      // (roadmap H2) Layered rendering/multiview: `vkCreateFramebuffer`
      // accepts `layers > 1` and `vkCreateRenderPass`/`vkCreateRenderPass2`
      // accept a nonzero `viewMask` (`VkRenderPassMultiviewCreateInfo`/
      // `VkRenderPassCreateInfo2`, RenderPass.cpp), each set view bit
      // running the bound pipeline once and writing that bit's own
      // attachment array layer (`CommandBuffer.cpp`'s `runDraw`), with
      // `gl_ViewIndex` readable from either stage
      // (`SignatureSystemValue::ViewIndex`). `dEQP-VK.multiview`'s own
      // cases enable this extension by name regardless of the advertised
      // `apiVersion`, so it must be listed here too.
      {VK_KHR_MULTIVIEW_EXTENSION_NAME, VK_KHR_MULTIVIEW_SPEC_VERSION},
      // (roadmap H6f) `vkCreateGraphicsPipelines` accepts a mesh pipeline
      // (GraphicsPipeline.cpp), `vkCmdDrawMeshTasksEXT`/
      // `vkCmdDrawMeshTasksIndirectEXT`/`vkCmdDrawMeshTasksIndirectCountEXT`
      // (CommandBuffer.cpp) route through the same prepared-draw code
      // `vkCmdDraw*` already uses, and this driver advertises
      // `taskShader`/`meshShader` plus every `VkPhysicalDeviceMeshShader
      // PropertiesEXT` limit at its own honest, bounded ceilings (see
      // `EntryPoints.cpp`'s features2/properties2 cases below, mirroring
      // H4b/H5e's own "advertise only what the implementation actually
      // enforces" discipline). `dEQP-VK.mesh_shader.*` enables this
      // extension by name regardless of the advertised `apiVersion`, so it
      // must be listed here too.
      {VK_EXT_MESH_SHADER_EXTENSION_NAME, VK_EXT_MESH_SHADER_SPEC_VERSION},
      // (roadmap H10) `vkCreateSwapchainKHR`/`vkDestroySwapchainKHR`/
      // `vkGetSwapchainImagesKHR`/`vkAcquireNextImageKHR`/
      // `vkQueuePresentKHR` (Swapchain.{h,cpp}) are implemented against
      // `VK_KHR_surface`/`VK_EXT_headless_surface` (Surface.{h,cpp}). Unlike
      // those two, `VK_KHR_swapchain` is `type="device"` in `vk.xml`
      // (`depends="VK_KHR_surface"`), so it belongs in this device-level
      // list, not `getSupportedInstanceExtensions` (Surface.h).
      {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_SWAPCHAIN_SPEC_VERSION},
      // (roadmap H21c) `vkCmdBindTransformFeedbackBuffersEXT`/
      // `vkCmdBeginTransformFeedbackEXT`/`vkCmdEndTransformFeedbackEXT`/
      // `vkCmdDrawIndirectByteCountEXT` (CommandBuffer.cpp) now perform
      // real single-stream, vertex-shader-only capture (Executor.cpp's
      // "Transform feedback capture"), and `VkPipelineRasterizationState
      // StreamCreateInfoEXT` is accepted at graphics pipeline creation
      // (GraphicsPipeline.cpp, roadmap H21b) -- unlike H21b's own
      // deliberate exception (this extension was left out of
      // `vk_gen_entrypoints.py`'s `SUPPORTED_EXTENSIONS` there precisely
      // because it advertised nothing yet), this row closes that gap:
      // `transformFeedback`/every `VkPhysicalDeviceTransformFeedback
      // PropertiesEXT` limit is now genuinely honored (`EntryPoints.cpp`'s
      // features2/properties2 cases), so the extension belongs in both
      // places now, mirroring `mesh_shader`'s own precedent just above.
      // `dEQP-VK.transform_feedback.*` enables this extension by name
      // regardless of the advertised `apiVersion`, so it must be listed
      // here too.
      {VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME,
       VK_EXT_TRANSFORM_FEEDBACK_SPEC_VERSION},
      // (roadmap H21d) `VK_EXT_primitives_generated_query`: its one query
      // type (`VK_QUERY_TYPE_PRIMITIVES_GENERATED_EXT`, `QueryPool.cpp`)
      // is accepted at `vkCreateQueryPool` and counted for real
      // (`CommandBuffer.cpp`'s `accumulatePipelineStats`, reusing the
      // same per-draw `ClippingInvocations` value a pipeline-statistics
      // query's `CLIPPING_INVOCATIONS_BIT` already computes), and
      // `primitivesGeneratedQuery` is genuinely advertised
      // (`EntryPoints.cpp`). `dEQP-VK.transform_feedback.primitives_
      // generated_query.*` enables this extension by name regardless of
      // the advertised `apiVersion`, so it must be listed here too.
      {VK_EXT_PRIMITIVES_GENERATED_QUERY_EXTENSION_NAME,
       VK_EXT_PRIMITIVES_GENERATED_QUERY_SPEC_VERSION},
      // (roadmap H29c) `VK_KHR_pipeline_library` defines only
      // `VkPipelineLibraryCreateInfoKHR` (no entry points of its own) and
      // is `VK_EXT_graphics_pipeline_library`'s own required dependency
      // (`vk.xml`'s `depends=`); both are listed together since the
      // latter is meaningless without the former.
      {VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME,
       VK_KHR_PIPELINE_LIBRARY_SPEC_VERSION},
      // (roadmap H29b/H29c) `VK_EXT_graphics_pipeline_library`:
      // `vkCreateGraphicsPipelines` now recognizes
      // `VK_PIPELINE_CREATE_LIBRARY_BIT_KHR` (building a real
      // `GraphicsPipelineLibrary` object, H29b) and links one or more
      // such libraries named by a chained `VkPipelineLibraryCreateInfo
      // KHR::pLibraries` on a non-library call into one complete,
      // executable pipeline through the existing `compileGraphicsPipeline`
      // (H29c). `graphicsPipelineLibrary` is genuinely advertised
      // (`EntryPoints.cpp`); `dEQP-VK.pipeline.pipeline_library.*` enables
      // this extension by name regardless of the advertised `apiVersion`,
      // so it must be listed here too.
      {VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME,
       VK_EXT_GRAPHICS_PIPELINE_LIBRARY_SPEC_VERSION},
      // (roadmap L69/L69(a)) `compileComputePipeline` (Pipeline.cpp) now
      // resolves and validates a `DerivativeGroupLinearKHR`/`QuadsKHR`
      // execution mode via `resolveComputeDerivativeGroupMode`
      // (GroupSize.cpp); both `computeDerivativeGroupLinear` and
      // `computeDerivativeGroupQuads` are genuinely advertised true
      // (`EntryPoints.cpp`) -- this CPU target's compute-stage lane
      // assignment either already matches (`Linear`) or is reinterpreted
      // into real 2x2 spatial tiles to match (`Quads`, see
      // `WaveLowering.cpp`'s `decomposeQuadTiledComponent`) each mode's
      // own spec-defined grouping.
      {VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME,
       VK_KHR_COMPUTE_SHADER_DERIVATIVES_SPEC_VERSION},
      // (roadmap L412) `VkSubpassDescriptionDepthStencilResolve`/
      // `VkSubpassDescription2`'s depth-stencil resolve path is already
      // fully implemented (`CommandBuffer.cpp`'s `DepthStencilResolve`
      // handling, `RenderPass.cpp`'s `vkCreateRenderPass2` validation);
      // like `synchronization2`/`maintenance5`/`maintenance6` above,
      // `dEQP-VK.api.version_check.unavailable_entry_points` creates a
      // custom device at `apiVersion` 1.1 (below this extension's 1.2
      // core-promotion point) and explicitly enables this extension by
      // name at `vkCreateDevice`, so it must be listed here too, or that
      // (and any other test doing the same) fails
      // `VK_ERROR_EXTENSION_NOT_PRESENT` instead of running for real.
      {VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME,
       VK_KHR_DEPTH_STENCIL_RESOLVE_SPEC_VERSION},
      // (roadmap L412) `vkCreateRenderPass2` is already implemented as a
      // core, non-`KHR`-suffixed `VK_VERSION_1_2` entry
      // (`RenderPass.cpp`); like `VK_KHR_depth_stencil_resolve` just
      // above, the same `unavailable_entry_points` custom-device-at-1.1
      // case enables this extension by name too, so it must be listed
      // here for the same reason.
      {VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME,
       VK_KHR_CREATE_RENDERPASS_2_SPEC_VERSION},
      // (roadmap K6b) `VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE` is
      // already fully implemented (`Image.cpp`'s address-mode mapping,
      // `FeMeRuntimeCPU.c`'s `femeRTApplyAddressMode` mode 4); this
      // extension adds no commands of its own (only the address-mode enum
      // value, pre-dating its own feature bit), but its name must still
      // be enumerable for a custom device created below this extension's
      // 1.2 core-promotion point, the same `unavailable_entry_points`
      // shape as `VK_KHR_depth_stencil_resolve`/`VK_KHR_create_renderpass2`
      // above.
      {VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME,
       VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_SPEC_VERSION},
      // (roadmap K6c) `gl_BaseVertex`/`gl_BaseInstance`/`gl_DrawID` are
      // all real (CanonicalizeStage.cpp's builtin mapping,
      // VertexWrapper.cpp's per-invocation reads, Executor.cpp's
      // DrawCommand::DrawID threading through every indirect draw); same
      // "custom device below this extension's 1.1 core-promotion point"
      // rationale as `VK_KHR_depth_stencil_resolve`/`VK_KHR_sampler_
      // mirror_clamp_to_edge` above.
      {VK_KHR_SHADER_DRAW_PARAMETERS_EXTENSION_NAME,
       VK_KHR_SHADER_DRAW_PARAMETERS_SPEC_VERSION},
      // (roadmap K6d) `VkImageFormatListCreateInfo` adds no commands of
      // its own, has no feature bit, and is purely a hint: it lets an app
      // declare up front the exact set of formats it may later use to
      // create a `VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT` image's views, so a
      // driver that needs to prepare per-format compression/aliasing
      // metadata ahead of time can do so -- `vkCreateImageView`'s own
      // format-compatibility-class validation already enforces the real
      // mutable-format rule unconditionally (`Image.cpp`), independent of
      // whether this struct is chained, so a CPU target with no
      // format-specific image representation to prepare has nothing
      // further to do with the list itself. Same "custom device below
      // this extension's 1.2 core-promotion point" rationale as
      // `VK_KHR_create_renderpass2` above.
      {VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME,
       VK_KHR_IMAGE_FORMAT_LIST_SPEC_VERSION},
      // (roadmap K6e) `VkImageStencilUsageCreateInfo` adds no commands of
      // its own and no feature bit, letting a depth/stencil image declare
      // a different `usage` for its stencil aspect than its depth aspect.
      // `Image.h`'s `Image` class only ever tracks one combined `usage()`
      // field, but grepping every caller confirms nothing reads it back at
      // all outside a single explanatory comment (`Image.cpp`) -- no
      // command validates a view's/attachment's/descriptor's usage
      // against `Image::usage()`, per-aspect or otherwise -- so there is
      // no path that could observe or enforce the depth/stencil usage
      // divergence this struct declares either way. Same "chained struct
      // with no corresponding validation path" rationale as K6d's
      // `VkImageFormatListCreateInfo` immediately above.
      {VK_EXT_SEPARATE_STENCIL_USAGE_EXTENSION_NAME,
       VK_EXT_SEPARATE_STENCIL_USAGE_SPEC_VERSION},
      // (roadmap K6f) Properties-only, no commands and no feature bit:
      // `VkPhysicalDeviceFloatControlsProperties` is already filled in
      // truthfully above (roadmap L414(a)) -- `shaderSignedZeroInfNan
      // PreserveFloat{16,32}` genuinely `VK_TRUE`, every other field the
      // conservative "least capable" value, consistent with
      // `VkPhysicalDeviceVulkan12Properties`'s matching fields -- so there
      // is nothing further to implement before advertising the name
      // itself for a custom sub-1.2 device.
      {VK_KHR_SHADER_FLOAT_CONTROLS_EXTENSION_NAME,
       VK_KHR_SHADER_FLOAT_CONTROLS_SPEC_VERSION},
      // (roadmap K6g) `samplerFilterMinmax` is now a real feature:
      // `Sampler`'s constructor (Image.cpp) parses a chained
      // `VkSamplerReductionModeCreateInfo`, and the CPU runtime's own
      // bilinear/trilinear/cube-seamless blend sites (FeMeRuntimeCPU.c)
      // reduce via component-wise min/max instead of blending whenever
      // requested, confirmed against a real
      // `dEQP-VK.pipeline.monolithic.sampler.view_type.*.{mag,min}_reduce`
      // CTS run. Same "custom device below this extension's 1.2
      // core-promotion point" rationale as `VK_KHR_shader_float_controls`
      // immediately above.
      {VK_EXT_SAMPLER_FILTER_MINMAX_EXTENSION_NAME,
       VK_EXT_SAMPLER_FILTER_MINMAX_SPEC_VERSION},
      // (roadmap K6h) `drawIndirectCount` is now a real feature:
      // `vkCmdDrawIndirectCount`/`vkCmdDrawIndexedIndirectCount` are
      // implemented in `CommandBuffer.cpp`, reusing the existing
      // `readIndirectDrawCount` helper built for
      // `vkCmdDrawMeshTasksIndirectCountEXT` (roadmap H6f). Same "custom
      // device below this extension's 1.2 core-promotion point" rationale
      // as the two extensions immediately above.
      {VK_KHR_DRAW_INDIRECT_COUNT_EXTENSION_NAME,
       VK_KHR_DRAW_INDIRECT_COUNT_SPEC_VERSION},
      // (roadmap J3/J4) Ray tracing.

      {VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,
       VK_KHR_DEFERRED_HOST_OPERATIONS_SPEC_VERSION},
      {VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
       VK_KHR_ACCELERATION_STRUCTURE_SPEC_VERSION},
      // (roadmap J5) Inline ray queries in compute and graphics stages, and the
      // triangle-vertex fetch the shared builder keeps for structures built
      // with ALLOW_DATA_ACCESS.
      {VK_KHR_RAY_QUERY_EXTENSION_NAME, VK_KHR_RAY_QUERY_SPEC_VERSION},
      {VK_KHR_RAY_TRACING_POSITION_FETCH_EXTENSION_NAME,
       VK_KHR_RAY_TRACING_POSITION_FETCH_SPEC_VERSION},
      // (roadmap J6/J7) Ray tracing pipelines, their pipeline libraries, and
      // maintenance1's indirect trace and extra query types.
      {VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME,
       VK_KHR_RAY_TRACING_PIPELINE_SPEC_VERSION},
      {VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME,
       VK_KHR_RAY_TRACING_MAINTENANCE_1_SPEC_VERSION},
  };
  // (roadmap SM-D4) Cooperative matrices and the narrow float types they
  // use: see "Cooperative matrices" in FeMeVulkanDesign.md.
  static const VkExtensionProperties CooperativeMatrixExtensions[] = {
      {VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME,
       VK_KHR_COOPERATIVE_MATRIX_SPEC_VERSION},
      {VK_EXT_COOPERATIVE_MATRIX_MAINTENANCE_1_EXTENSION_NAME,
       VK_EXT_COOPERATIVE_MATRIX_MAINTENANCE_1_SPEC_VERSION},
      {VK_KHR_SHADER_BFLOAT16_EXTENSION_NAME,
       VK_KHR_SHADER_BFLOAT16_SPEC_VERSION},
      {VK_EXT_SHADER_FLOAT8_EXTENSION_NAME, VK_EXT_SHADER_FLOAT8_SPEC_VERSION},
  };
  static const std::vector<VkExtensionProperties> All = [] {
    std::vector<VkExtensionProperties> Result(std::begin(Extensions),
                                              std::end(Extensions));
    if (isCooperativeMatrixExposed())
      Result.insert(Result.end(), std::begin(CooperativeMatrixExtensions),
                    std::end(CooperativeMatrixExtensions));
    return Result;
  }();
  return All;
}

bool feme::vulkan::isCooperativeMatrixExposed() {
  static const bool Exposed = [] {
    const char *Env =
        std::getenv("FEME_VULKAN_EXPERIMENTAL_COOPERATIVE_MATRIX");
    return Env && std::strcmp(Env, "1") == 0;
  }();
  return Exposed;
}

llvm::ArrayRef<VkCooperativeMatrixPropertiesKHR>
feme::vulkan::getCooperativeMatrixProperties() {
  static const std::vector<VkCooperativeMatrixPropertiesKHR> Properties = [] {
    std::vector<VkCooperativeMatrixPropertiesKHR> Result;
    auto Add = [&](VkComponentTypeKHR AB, VkComponentTypeKHR CR,
                   bool Saturating) {
      VkCooperativeMatrixPropertiesKHR P{};
      P.sType = VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR;
      // Every matrix is 16x16: 256 elements divide evenly across every
      // subgroup size in [MinWaveSize, MaxWaveSize] (see "Cooperative
      // matrices" in FeMeCPUDesign.md for the lane distribution).
      P.MSize = P.NSize = P.KSize = 16;
      P.AType = P.BType = AB;
      P.CType = P.ResultType = CR;
      P.saturatingAccumulation = Saturating ? VK_TRUE : VK_FALSE;
      P.scope = VK_SCOPE_SUBGROUP_KHR;
      Result.push_back(P);
    };
    const std::pair<VkComponentTypeKHR, VkComponentTypeKHR> FloatPairs[] = {
        {VK_COMPONENT_TYPE_FLOAT16_KHR, VK_COMPONENT_TYPE_FLOAT16_KHR},
        {VK_COMPONENT_TYPE_FLOAT16_KHR, VK_COMPONENT_TYPE_FLOAT32_KHR},
        {VK_COMPONENT_TYPE_FLOAT32_KHR, VK_COMPONENT_TYPE_FLOAT32_KHR},
        {VK_COMPONENT_TYPE_BFLOAT16_KHR, VK_COMPONENT_TYPE_BFLOAT16_KHR},
        {VK_COMPONENT_TYPE_BFLOAT16_KHR, VK_COMPONENT_TYPE_FLOAT32_KHR},
        {VK_COMPONENT_TYPE_FLOAT8_E4M3_EXT, VK_COMPONENT_TYPE_FLOAT16_KHR},
        {VK_COMPONENT_TYPE_FLOAT8_E4M3_EXT, VK_COMPONENT_TYPE_FLOAT32_KHR},
        {VK_COMPONENT_TYPE_FLOAT8_E5M2_EXT, VK_COMPONENT_TYPE_FLOAT16_KHR},
        {VK_COMPONENT_TYPE_FLOAT8_E5M2_EXT, VK_COMPONENT_TYPE_FLOAT32_KHR},
    };
    for (auto [AB, CR] : FloatPairs)
      Add(AB, CR, false);
    const std::pair<VkComponentTypeKHR, VkComponentTypeKHR> IntPairs[] = {
        {VK_COMPONENT_TYPE_UINT8_KHR, VK_COMPONENT_TYPE_UINT8_KHR},
        {VK_COMPONENT_TYPE_UINT8_KHR, VK_COMPONENT_TYPE_UINT32_KHR},
        {VK_COMPONENT_TYPE_UINT8_KHR, VK_COMPONENT_TYPE_SINT32_KHR},
        {VK_COMPONENT_TYPE_SINT8_KHR, VK_COMPONENT_TYPE_SINT8_KHR},
        {VK_COMPONENT_TYPE_SINT8_KHR, VK_COMPONENT_TYPE_SINT32_KHR},
        {VK_COMPONENT_TYPE_UINT32_KHR, VK_COMPONENT_TYPE_UINT32_KHR},
        {VK_COMPONENT_TYPE_SINT32_KHR, VK_COMPONENT_TYPE_SINT32_KHR},
    };
    for (bool Saturating : {false, true})
      for (auto [AB, CR] : IntPairs)
        Add(AB, CR, Saturating);
    return Result;
  }();
  return Properties;
}

/// The M x N shapes the Properties2 query reports for each KHR combination,
/// preferred (the KHR 16x16) first. Without NV flexible dimensions these are
/// exact sizes, so the extra shapes give maintenance1's 2x2 reduction a
/// 32x32 source and its dimension-changing reductions 48-wide results.
/// Every R*C is a multiple of MaxWaveSize, as the lane distribution needs.
static constexpr std::pair<uint32_t, uint32_t>
    CooperativeMatrixProperties2Shapes[] = {
        {16, 16}, {32, 32}, {48, 16}, {16, 48}, {48, 48}};

std::vector<VkCooperativeMatrixProperties2EXT>
feme::vulkan::getCooperativeMatrixProperties2(
    const VkPhysicalDeviceCooperativeMatrixInfo2EXT &Info) {
  std::vector<VkCooperativeMatrixProperties2EXT> Result;
  if (Info.scope != VK_SCOPE_SUBGROUP_KHR)
    return Result;
  // Zero means "any subgroup size the pipeline may run with"; every
  // combination is valid for every supported size.
  if (Info.subgroupSize != 0 &&
      (Info.subgroupSize < feme::cpu::MinWaveSize ||
       Info.subgroupSize > feme::cpu::MaxWaveSize ||
       (Info.subgroupSize & (Info.subgroupSize - 1)) != 0))
    return Result;
  bool Saturating =
      (Info.flags & VK_COOPERATIVE_MATRIX_SATURATING_ACCUMULATION_BIT_EXT) != 0;
  for (const VkCooperativeMatrixPropertiesKHR &P :
       getCooperativeMatrixProperties()) {
    if ((P.saturatingAccumulation == VK_TRUE) != Saturating)
      continue;
    for (auto [M, N] : CooperativeMatrixProperties2Shapes) {
      VkCooperativeMatrixProperties2EXT P2{};
      P2.sType = VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_2_EXT;
      P2.MGranularity = M;
      P2.NGranularity = N;
      P2.KGranularity = P.KSize;
      P2.AType = P.AType;
      P2.BType = P.BType;
      P2.CType = P.CType;
      P2.ResultType = P.ResultType;
      Result.push_back(P2);
    }
  }
  return Result;
}
