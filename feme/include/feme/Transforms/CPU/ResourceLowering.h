//===- ResourceLowering.h - CPU target resource canonicalization -*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file declares feme::cpu::ResourceLoweringPass, which re-expresses a
// raised shader's bindless descriptor-heap resource access
// (`llvm.dx.resource.handlefromheap` and its accompanying typed/raw-buffer
// loads and stores) as canonical, type-mangled `feme.cpu.resource.*` calls
// -- see the "Resource Model" -> "Lowering" section of
// feme/docs/FeMeCPUDesign.md and `feme::cpu::ResourceCalls` (the call
// creation/matching helpers this pass uses).
//
// Scope (roadmap milestone 3):
//
//  - Typed, raw/structured and constant-buffer handles lower through shared
//    buffer helpers. Homogeneous 128-bit cbuffer rows use independently
//    bounded 16/32/64-bit component loads, clipped against both the declared
//    cbuffer element and the runtime descriptor. Image/sampler operations
//    use the separately checked image path described below.
//  - Only DXIL produces `llvm.dx.resource.handlefromheap` today --
//    SPIR-V's bindless counterpart (`SPV_EXT_descriptor_heap`, see "Resource
//    Model") has no raised-IR representation yet, so this pass has nothing
//    to rewrite in a SPIR-V-sourced module until that lands upstream.
//  - The new heap/root-constant parameters this pass appends to a rewritten
//    function are threaded through the calls *within* that function only.
//    Full inter-procedural threading -- a resource access reached through a
//    helper function the entry point calls -- is deferred; a function is
//    rewritten only if every resource access it performs is local to it.
//  - Buffer `getdimensions.x` lowers to existing metadata-only element/byte-
//    count helpers. Structured counts use the handle's declared stride;
//    byte-address counts use stride one. Buffer `getdimensions.xy` remains
//    outside this path's scope; DXC supplies HLSL structured stride constants.
//
// Image follow-up: ordinary 2D/array/cube sampling/loading and heap-backed
// scalar FP32 1D/2D/cube (including array) SampleCmpLevelZero lower to shared
// `feme.cpu.image.*` calls. Comparison admission and lowering share the
// predicate below; constant texel offsets are preserved and comparison
// sampler usage is reflected without changing the shader argument ABI.
// Fragment-only 1D/2D/cube (including array) SampleCmp threads
// spatial/direction derivatives and an optional shader MinLod clamp through the
// same comparison helper.
// FP32/i32 2D/cube (including array) `gather` and FP32 `gather_cmp` lower to
// the shared mip-zero gather helpers in any stage; 2D offsets may be
// non-constant and keep only their low six bits, sign-extended.
// Fragment-only FP32 1D/2D/3D/cube (including array) SampleBias threads real
// spatial/direction derivatives, bias, supported offsets and optional MinLod
// clamp to the shared sampling helpers.
// FP32 1D/2D/3D/cube (including array) SampleGrad uses supplied
// spatial/direction gradients in any stage; array elements are never
// differentiated, no stage derivatives are synthesized, and supported
// offsets/clamps survive.
// FP32 1D/2D/3D/cube (including array) SampleLevel preserves explicit LOD in
// any stage with zero derivatives/bias and separate layers. Spatial offsets
// are constant signed values; cubes have an unused scalar offset.
// Fragment-only FP32 1D/array and 3D Sample use coarse spatial
// derivatives and constant signed spatial offsets with zero bias; layers are
// not differentiated. FP32/i32 1D/array and 3D heap-backed Load preserve
// integer coordinates, separate array layers, explicit mip levels and constant
// signed spatial offsets in every stage, without a sampler. FP32/i32 2D/array
// Load shares this path with paired XY spatial offsets. FP32/i32 2DMS/array
// Load uses mip zero and an explicit i32 sample index.
// FP32/i32 1D/array and plain 2D heap-backed getdimensions.x/xy use existing
// metadata-only helpers at mip zero in any stage, without a sampler.
// Plain 1D accepts only scalar width; array 1D returns width/layer count.
// Sampled 1D-array/plain 2D getdimensions.levels.xy preserves an explicit
// i32 mip and total mip count through existing size/level metadata helpers.
// Sampled plain 1D getdimensions.levels.x returns width/total mip count
// through the corresponding 1D size and shared level metadata helpers.
// Sampled plain cube x/xy/levels.xy queries return face width/height and
// optional total mip count through the shared 2D size/level helpers.
// 2D-array x/xy/xyz queries use the array size helper at mip zero;
// sampled levels.xyz queries append total mip count at an explicit mip.
// 3D queries share those result forms, with depth shrinking at each mip
// through the 3D size helper instead of preserving array layers.
// Sampled cube arrays use the cube-array size helper, returning cube
// element counts rather than physical face counts.
// Sampled 2DMS/array base queries use existing size helpers at mip zero;
// samples.xy/xyz appends the runtime sample count without a mip operand.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TRANSFORMS_CPU_RESOURCELOWERING_H
#define FEME_TRANSFORMS_CPU_RESOURCELOWERING_H

#include "llvm/IR/PassManager.h"

namespace llvm {
class CallInst;
}

namespace feme::cpu {

/// Tests direct scalar-i32 atomic users of a writable 1D/array, 2D/array or
/// 3D image pointer.
bool isSupportedDXILImageAtomic(const llvm::CallInst &CI);

/// Tests heap-backed FP32/i32 1D/array or plain 2D mip-zero scalar/pair
/// dimension queries in any stage. Sampled and writable textures share the same
/// metadata helpers; plain 1D accepts only scalar width.
/// Sampled 1D/array and plain 2D additionally
/// accept explicit, defined i32 mip queries returning width, optional
/// layers-or-height, and total mip count.
/// Sampled plain cubes accept scalar/pair base or explicit-mip/count queries
/// through those same 2D metadata helpers; writable cubes are not included.
/// 2D arrays accept x/xy/xyz base queries for sampled/writable declarations
/// and sampled levels.xyz with a defined i32 mip, preserving fixed layers.
/// 3D textures accept the same forms with shrinking width/height/depth.
/// Sampled cube arrays accept those forms with fixed cube element counts;
/// writable cube arrays are not included.
/// Sampled 2DMS accepts x/xy/samples.xy; sampled 2DMS-array accepts
/// x/xy/xyz/samples.xyz, with sample count distinct from total mip count.
bool isSupportedDXILGetDimensions(const llvm::CallInst &CI);

/// Tests heap-backed FP32/i32 1D/2D (including array) or 3D loading in any
/// stage with shape-matched i32 coordinates, an i32 mip, signed spatial offsets
/// (scalar for 1D, XY for 2D, XYZ for 3D; non-immediate ones wrap to four bits
/// as in Shader Model 6.7) and scalar/vector
/// results up to the declared texel width (at most four). Array layers are
/// passed separately.
/// FP32/i32 2DMS/array loads instead carry an i32 sample index and use mip
/// zero.
bool isSupportedDXILLoad(const llvm::CallInst &CI);

/// Tests heap-backed writable, non-ROV FP32/i32 1D/array, 2D/array or 3D
/// stores with shape-matched i32 coordinates and the declared texel type.
bool isSupportedDXILStore(const llvm::CallInst &CI);

/// Tests a Shader Model 6.7 `feme.dx.resource.storesample` call (raised from
/// `TextureStoreSample`): a heap-backed writable FP32/i32 2DMS/array store with
/// shape-matched i32 coordinates, the declared texel type and an i32 sample.
bool isSupportedDXILStoreSample(const llvm::CallInst &CI);

/// Tests heap-backed FP32 or (Shader Model 6.7) i32 1D/2D/3D/cube (including
/// array) biased sampling in a fragment stage, with scalar/vector results,
/// supported offsets and optional MinLod clamp. Offsets other than a cube's
/// may be non-immediate, as in Shader Model 6.7, and wrap to four bits; the
/// same applies to the other sampling and comparison predicates below.
bool isSupportedDXILSampleBias(const llvm::CallInst &CI);

/// Tests heap-backed FP32/i32 1D/2D/3D/cube (including array) explicit-gradient
/// sampling with a default sampler, spatial/direction gradients excluding array
/// elements, scalar/vector results, supported offsets and optional MinLod
/// clamp. 1D gradients/offsets are scalar; 3D uses three-component spatial
/// gradients/offsets; cubes require an unused
/// (zero/undef/poison) scalar offset. No fragment-stage restriction is needed.
bool isSupportedDXILSampleGrad(const llvm::CallInst &CI);

/// Tests heap-backed FP32/i32 1D/2D/3D/cube (including array) explicit-LOD
/// sampling with a default sampler, shape-matched coordinates, scalar/vector
/// results and signed spatial offsets (scalar for 1D, XY for 2D, XYZ for 3D).
/// Cubes use direction coordinates and an unused zero/undef/poison scalar
/// offset. Other ordinary sampling/loading eligibility is unchanged.
bool isSupportedDXILSampleLevel(const llvm::CallInst &CI);

/// Tests heap-backed FP32 1D/array or 3D implicit sampling in a fragment stage
/// with a default sampler, shape-matched coordinates, scalar/vector results and
/// signed spatial offsets (scalar for 1D, three components for 3D). Also
/// accepts 2D/array implicit sampling with an offset that is not zero, and
/// i32 (Shader Model 6.7) implicit sampling of any of these shapes or a
/// cube/array; FP32 zero-offset 2D and cube samples use the dedicated
/// implicit-sample lowering instead.
bool isSupportedDXILSample(const llvm::CallInst &CI);

/// Tests the scalar FP32 heap-backed 1D/2D/cube comparison forms supported by
/// both early CPU admission and resource lowering.
bool isSupportedDXILSampleCmpLevelZero(const llvm::CallInst &CI);

/// Tests a Shader Model 6.7 `feme.dx.resource.samplecmplevel` call (raised from
/// `SampleCmpLevel`): the `samplecmplevelzero` forms with an explicit FP32 LOD.
bool isSupportedDXILSampleCmpLevel(const llvm::CallInst &CI);

/// Tests a Shader Model 6.8 `feme.dx.resource.samplecmpbias` (fragment-like
/// stages only) or `feme.dx.resource.samplecmpgrad` call (raised from
/// `SampleCmpBias`/`SampleCmpGrad`): the `samplecmp` forms with an FP32 bias
/// or explicit per-spatial-coordinate gradients, and an FP32 MinLod clamp.
bool isSupportedDXILSampleCmpBiasOrGrad(const llvm::CallInst &CI);

/// Tests heap-backed scalar FP32 1D/2D/cube (including array) implicit
/// comparison in a fragment stage, with optional MinLod clamp and supported
/// offsets.
bool isSupportedDXILSampleCmp(const llvm::CallInst &CI);

/// Tests heap-backed FP32/i32 2D/array or cube/array `gather` and FP32
/// `gather_cmp` with a matching sampler kind, shape-matched coordinates, a
/// four-wide result and XY offsets (any i32 values, so programmable offsets
/// qualify) or, for cubes, an unused offset. A 16-bit integer texture's
/// non-comparison gather returns 32-bit words (Shader Model 6.7 raw gathers).
bool isSupportedDXILGather(const llvm::CallInst &CI);

/// Canonicalizes a raised shader's descriptor-heap resource access into
/// `feme.cpu.resource.*` calls. See the file comment above for current
/// scope.
class ResourceLoweringPass : public llvm::OptionalPassInfoMixin<ResourceLoweringPass> {
public:
  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &AM);

  static llvm::StringRef name() { return "feme-cpu-lower-resources"; }
};

} // namespace feme::cpu

#endif // FEME_TRANSFORMS_CPU_RESOURCELOWERING_H
