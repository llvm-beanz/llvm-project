//===- FeMeRuntimeCPU.c - Resource access scalar helper source -----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This is `libFeMeRuntimeCPU`'s shader-side half (see "Runtime Support
// Library" in feme/docs/FeMeCPUDesign.md): the scalar implementations of the
// canonical `feme.cpu.resource.*` calls `feme::cpu::ResourceCalls`/
// `feme::cpu::ResourceLoweringPass` create. A later phase (widening, the
// entry wrapper) links only the referenced definitions from this file's
// compiled bitcode into a compiled shader module and internalizes them, so
// the ordinary optimizer can inline and constant-fold through them before
// codegen -- see "Descriptor formats"/"Bounds checking" in
// feme/docs/FeMeCPUDesign.md for why that has to happen before optimization
// rather than at link time against a separately-compiled library.
//
// Every externally visible helper below is given its canonical
// `feme.cpu.resource.*`/`feme.cpu.rt.*` name via a GNU `asm` label, since
// that dotted name is not a valid C identifier; `feme::cpu::ResourceCalls`
// and this file's unit tests refer to those names literally. Each is also
// marked `always_inline`: they are compiled into standalone bitcode
// definitions here (so a linker can pull them in by name), but every call
// site that matters is expected to inline and specialize them away, exactly
// as the previous hand-written IR did with the `alwaysinline` attribute.
// The exceptions are the per-texel fetch and format-decode helpers
// (`femeRTFetchTexel2D*`, `femeRTUnpackImageTexel*`,
// `femeRTUnpackPairTexel`), which are `noinline`: the format is always
// read from a runtime descriptor, so inlining specializes nothing, yet each
// filtered sample path calls them once per tap, and inlining them made a
// single sampling shader's module ~10x larger and its JIT take seconds.
//
// The descriptor layout (`FemeRTDescriptor`) mirrors
// `feme::cpu::FemeDescriptor` in feme/include/feme/Target/CPU/RuntimeABI.h
// field for field; keep the two in sync. `ResourceKind`/`ResourceFormat`/
// `FemeDescriptorFlagBits`'s numeric values are hardcoded as integer
// literals below (this file cannot include RuntimeABI.h: that header is
// C++, and this translation unit is compiled freestanding, as plain C, so
// it carries no dependency on FeMe's own C++ library code), and are
// likewise called out at each use so a future enumerator renumbering in
// RuntimeABI.h is easy to find and fix here.
//
// Scope (roadmap milestone 3, V4): this file covers the typed-buffer views
// `<4 x float>` (covering the `R32G32B32A32_FLOAT` identity format and the
// packed `R8G8B8A8_UNORM` format, to establish the format-switch pattern
// concretely) and `<4 x i32>` (the `R32G32B32A32_UINT`/`_SINT` identity
// formats -- see "Typed-buffer `<4 x i32>` view" below), and the
// raw/structured-buffer views `i32`/`float`. Every other canonical call
// `feme::cpu::ResourceCalls` can create (other typed views, the remaining
// formats "Descriptor formats" lists, atomics) is a mechanical repeat of the
// same pattern once a call site actually needs it -- "Additional formats
// extend one helper implementation rather than every access site" -- and is
// added on demand rather than spelled out exhaustively up front.
//
// Scope (roadmap R30): the "Canonical image operations"/"Texture layout and
// formats" helpers below (`feme.cpu.image.*`) cover 2D images only --
// `femeRTApplyAddressMode` is itself dimension-agnostic (it addresses one
// coordinate axis at a time), so a 1D entry point is the same mechanical
// repeat the typed-buffer note above describes, not a new algorithm, and is
// left for the call site that first needs it. Point and (bilinear) linear
// filtering, all five `SamplerAddressMode`s, explicit-LOD mip selection and
// depth-comparison sampling (with PCF-style bilinear-weighted comparison
// results, matching real hardware's comparison-filter behaviour) are
// implemented; trilinear (cross-mip) blending and true derivative-based
// implicit LOD are not -- an implicit-LOD sample uses mip level 0, which is
// exact whenever the source shader supplies its own explicit level (the
// common compute-shader case) and only approximate otherwise, since this
// runtime does not yet compute fragment derivatives (see
// feme/docs/FeMeGraphicsDesign.md's "Canonical image operations"). The
// format table (roadmap E25, broadened from the original three-format
// table this comment used to describe) covers every non-integer,
// non-block-compressed, non-depth/stencil format `feme::cpu::ResourceFormat`
// lists: the identity `R32*_FLOAT` formats (`R32_FLOAT`/`R32G32_FLOAT`/
// `R32G32B32_FLOAT`/`R32G32B32A32_FLOAT`, padding a missing component the
// way `OpImageFetch` does: unread color channels `0.0`, an unread alpha
// channel `1.0`), the packed 8-bit formats (`R8G8B8A8_UNORM`/`_SNORM`/
// `_UNORM_SRGB`, the latter sRGB-decoded on every sample/load per "Texture
// layout and formats", and `B8G8R8A8_UNORM`), `R16G16B16A16_FLOAT` (a
// hand-written binary16-to-`float` conversion, since this file cannot
// assume hardware half-float support), and three more packed-word formats
// (`R11G11B10_FLOAT`, `R10G10B10A2_UNORM`, `A8_UNORM`, `A1B5G5R5_UNORM`).
// `_UINT`/`_SINT` formats are deliberately left out: every `feme.cpu.image.*`
// entry point below returns `<4 x float>`, and no integer-returning
// counterpart exists yet to consume an integer format's decoded value, so
// decoding one here would have nothing correct to feed it to -- the same
// "mechanical, added on demand" scoping as every other still-missing
// format, tracked as follow-up rather than a gap this row closes.
//
// Update (roadmap E26): `feme.cpu.image.load.2d.v4i32` now exists (see
// "`<4 x i32>` image load" below), giving an integer format's decoded
// value somewhere correct to go. `femeRTImageFormatElementSize`/a new
// `femeRTUnpackImageTexelI32` decode exactly the mandatory-sampled
// `_UINT`/`_SINT` formats the Vulkan spec's own "Mandatory Format Support"
// tables list (`R32G32B32A32_UINT`/`_SINT`, `R16G16B16A16_UINT`/`_SINT`,
// `R8G8B8A8_UINT`/`_SINT`, `R10G10B10A2_UINT`) -- narrower than the full
// integer format list `feme::cpu::ResourceFormat` has (e.g. the
// partial-component `R32_UINT`/`R32G32_UINT`/`R32G32B32_UINT` are not
// mandatory-sampled and are left for whichever call site first needs
// them, the same "mechanical, added on demand" scoping as every other
// still-missing format). No filtered-sample counterpart is added: SPIR-V
// never legalizes `OpImageSample*` against an integer-sampled image, only
// `OpImageFetch`, so there is nothing for one to mean.
//
// RGB32 integer read follow-up: `R32G32B32_UINT`/`_SINT` now use a
// 12-byte identity decoder shared by typed buffers and image reads.
// Missing alpha is one, including integer border-color expansion.
// Store support and API format advertisements are unchanged.
//
// Update (roadmap F8b): the single-component depth (`D16_UNORM`/
// `D32_FLOAT`) and stencil (`S8_UINT`) formats are now decoded too --
// `feme::vulkan::buildSubpassInputHeap` (CommandBuffer.cpp) has been
// feeding a depth/stencil attachment's own `FemeImageDescriptor` into this
// same `feme.cpu.image.load.2d.v4f32` path since roadmap F8a, but every
// such fetch read back all-zero until now: neither
// `femeRTImageFormatElementSize` nor `femeRTUnpackImageTexel` had a case
// for any of the three, so the format-guarded `ElemSize == 0` check in
// `femeRTFetchTexel2D` silently rejected every access. `D16_UNORM`/
// `S8_UINT` normalize to `[0.0, 1.0]` in component 0 (matching
// `A8_UNORM`'s own normalized-component-0 convention above); `D32_FLOAT`
// is the identity case, like `R32_FLOAT`. A missing color/alpha component
// pads the same way every other single- or few-component format above
// does. `femeRTFetchTexel2D` also now derives its per-texel stride from
// `SampleStride`/`SampleCount` rather than assuming `SampleCount == 1`
// (`FemeImageSubresourceLayout::SampleStride`, previously unused --
// `buildSubpassInputHeap` now populates a multisample attachment's heap
// slot too), always reading sample 0 of a multisampled texel: no caller
// yet threads an explicit sample index through (`feme::StageOpKind::
// SubpassLoad` has no `Sample` operand, and `SubpassLoadPattern`
// (SPIRVToLLVMPatterns.cpp) rejects any `spirv.ImageRead` that carries
// one), so `dynamicRenderingLocalReadMultisampledAttachments` stayed
// `VK_FALSE` -- tracked as roadmap F8c.
//
// Update (roadmap F8c): `femeRTFetchTexel2D` and `feme.cpu.image.load.2d.
// v4f32` both gained an explicit `Sample` parameter, added to
// `Layout->Offset`'s existing `SampleStride`-aware address as
// `Sample * Layout->SampleStride` -- every other caller (point/bilinear
// sampling, the integer `Load2DI32` path) still passes a constant `0`,
// since none of them has a real per-sample index of its own to thread
// through; only `FragmentWrapper.cpp`'s `lowerFragmentSubpassLoad` (fed by
// `feme::StageOpKind::SubpassLoad`'s new `sample` operand and
// `SubpassLoadPattern`'s new `Sample` image-operand case,
// SPIRVToLLVMPatterns.cpp) now passes a real, possibly non-zero one.
//
// Update (roadmap H7b-a): `femeRTFetchTexel2D`/`femeRTFetchTexel2DI32` both
// gained an explicit `Layer` parameter, added to `Layout->Offset` as
// `Layer * Layout->SlicePitch` -- the same per-array-layer addressing
// roadmap H7b's own `materializeImageDescriptor` widening already uses
// host-side, reused here runtime-side. Every existing 2D (non-arrayed)
// caller still passes a constant `0`. Six new exported entry points build
// on this: `feme.cpu.image.sample.2darray.v4f32`/`.load.2darray.v4f32`/
// `.v4i32` (a `Texture2DArray`'s own explicit integer, or rounded-nearest
// float, array layer) and `.sample.cube.v4f32`/`.sample.cubearray.v4f32`
// (a `TextureCube`/`TextureCubeArray`'s direction-vector coordinate,
// converted to a face index plus 2D UV by the classic "major axis"
// algorithm, `femeRTSelectCubeFace` below, then addressed as an ordinary
// `Layer` -- `Face` for a plain cube, `CubeIndex * 6 + Face` for a cube
// array -- since a cube(array) is purely a view-level addressing
// convention over an ordinary 2D-array-shaped image, never a distinct
// physical layout of its own (see FeMeVulkanDesign.md's H7b update). No
// depth-comparison (`samplecmp`) counterpart is added for any of the five:
// SPIR-V's SPIR-V-to-LLVM conversion (SPIRVResourceLowering.cpp) does not
// lower a depth-comparison sample for *any* dimension yet, 2D included, so
// there is no existing shape to generalize from.
//
// Update (roadmap H19a): a plain 2D storage image (SPIR-V `OpTypeImage`
// with `Sampled == 2`, "used without a sampler") is now writable, not just
// readable -- `feme.cpu.image.load.2d.v4f32`/`.v4i32` already read one
// (see their own comments: "sampled or storage"), but no
// `feme.cpu.image.store.*` entry point existed for `OpImageWrite` to lower
// to (see `SPIRVResourceLowering.cpp`'s own former
// `classifySampledImage2DHandle` comment). Two new entry points,
// `feme.cpu.image.store.2d.v4f32`/`.v4i32`
// (`femeCpuImageStore2DV4F32`/`V4I32` below), and their own
// `femeRTStoreTexel2D`/`femeRTStoreTexel2DI32` helpers -- the write-side
// mirror of `femeRTFetchTexel2D`/`femeRTFetchTexel2DI32`, always level 0,
// layer 0, sample 0 (a storage image access never carries a mip, array
// layer or multisample index in the scope this row covers) -- pack a
// `<4 x float>`/`<4 x i32>` value back into a texel's own bytes via two new
// `femeRTPackImageTexel`/`femeRTPackImageTexelI32` functions, the write-side
// mirror of `femeRTUnpackImageTexel`/`femeRTUnpackImageTexelI32`. Scoped, for
// now, to exactly the Vulkan spec's own mandatory storage-image format
// floor (`VkPhysicalDeviceFeatures::shaderStorageImageExtendedFormats`
// unset): `R32G32B32A32_{SFLOAT,UINT,SINT}` and `R32_{SFLOAT,UINT,SINT}`.
// `R32_UINT`/`R32_SINT` (mandatory for storage images, but not for a
// *sampled* image, so roadmap E26 above never added them) gain their own
// `femeRTImageFormatElementSize`/`femeRTUnpackImageTexelI32` cases here too
// -- a small, pre-existing, adjacent gap this row's own format floor
// depends on closing to be honest (both previously silently decoded as
// all-zero, `ElemSize == 0`, exactly like every other unmodeled format).
// Every other format `femeRTUnpackImageTexel(I32)` already decodes stays
// read-only through a storage-image handle: `femeRTPackImageTexel(I32)`
// has no case for it, so a write silently drops (a real gap, not modeled
// as an error here, tracked as roadmap H19b/H19c/H19d's own follow-on
// scope alongside `shaderStorageImageExtendedFormats` itself) -- kept
// unreachable in practice by `Format.cpp`'s own `VK_FORMAT_FEATURE_
// STORAGE_IMAGE_BIT`, only now set for this same six-format floor.
//
//===----------------------------------------------------------------------===//

#include <stdint.h>

// A 4-lane `float` vector, compiled to LLVM IR's `<4 x float>`.
typedef float FemeRTv4f32 __attribute__((vector_size(16)));

// The same vector type, but with its assumed pointer alignment relaxed to
// 4 bytes (its element alignment) rather than its natural 16-byte vector
// alignment: a typed-buffer element is only ever guaranteed to be aligned
// to its component size, not to the whole vector's width.
typedef float FemeRTv4f32Unaligned __attribute__((vector_size(16), aligned(4)));

// The narrower `vec2`/`vec3` counterparts of `FemeRTv4f32` above (roadmap
// H6g-b-a-i-a-i-c): a GLSL `vec2`/`vec3` mesh-shader input/output element
// compiles down to LLVM IR's `<2 x float>`/`<3 x float>`, un-padded (unlike
// e.g. a `<4 x float>`, a `<3 x float>`'s IR/memory layout is exactly three
// packed `float`s, not four), so both need their own raw-load/store
// overload rather than reusing `FemeRTv4f32`'s.
typedef float FemeRTv2f32 __attribute__((vector_size(8)));
typedef float FemeRTv2f32Unaligned __attribute__((vector_size(8), aligned(4)));
typedef float FemeRTv3f32 __attribute__((vector_size(12)));
typedef float FemeRTv3f32Unaligned
    __attribute__((vector_size(12), aligned(4)));

// (Roadmap H124c) The `half`-element (`_Float16`) counterparts of
// `FemeRTv2f32`/`FemeRTv3f32`/`FemeRTv4f32` above, needed for an HLSL
// `half2`/`half3`/`half4` raw/structured-buffer load or store (e.g. the
// `*.fp16.test` `WaveOps` cases' own input buffers) -- only ever loaded or
// stored via `__builtin_memcpy`, never used in arithmetic here, so this
// bitcode's own deliberate avoidance of hardware half-float instructions
// (see `femeRTFloatToHalf`'s own comment) does not apply: a bare `memcpy`
// of a `_Float16`'s bit pattern needs no float-conversion support from the
// target at all.
typedef _Float16 FemeRTv2f16 __attribute__((vector_size(4)));
typedef _Float16 FemeRTv2f16Unaligned
    __attribute__((vector_size(4), aligned(2)));
typedef _Float16 FemeRTv3f16 __attribute__((vector_size(6)));
typedef _Float16 FemeRTv3f16Unaligned
    __attribute__((vector_size(6), aligned(2)));
typedef _Float16 FemeRTv4f16 __attribute__((vector_size(8)));
typedef _Float16 FemeRTv4f16Unaligned
    __attribute__((vector_size(8), aligned(2)));

// (Roadmap H124c) The `int16_t`/`uint16_t`-element counterparts of the
// `FemeRTv*f16` types above, needed for an HLSL `int16_t2`/`int16_t3`/
// `int16_t4` (or `uint16_t`) raw/structured-buffer load or store (e.g.
// `WaveOps/*.int16.test`'s own input buffers, the sibling gap to
// `*.fp16.test` above -- `appendScalarMangling` (ResourceCalls.cpp) mangles
// any integer type generically as `i<bitwidth>`, so a 16-bit-int element
// hits this exact same missing-runtime-definition gap).
typedef int16_t FemeRTv2i16 __attribute__((vector_size(4)));
typedef int16_t FemeRTv2i16Unaligned
    __attribute__((vector_size(4), aligned(2)));
typedef int16_t FemeRTv3i16 __attribute__((vector_size(6)));
typedef int16_t FemeRTv3i16Unaligned
    __attribute__((vector_size(6), aligned(2)));
typedef int16_t FemeRTv4i16 __attribute__((vector_size(8)));
typedef int16_t FemeRTv4i16Unaligned
    __attribute__((vector_size(8), aligned(2)));

typedef struct {
  int32_t (*Validate)(void *Context, uint64_t Offset, uint64_t Size,
                      uint32_t Flags);
  void (*RecordFailure)(void *Context, int32_t Result);
  void *Context;
} FemeRTResourceAccessGuard;

typedef struct {
  FemeRTResourceAccessGuard Access;
  int32_t (*Read)(void *Context, uint64_t Offset, uint64_t Size, void *Output);
} FemeRTImageReadAccessGuard;

// Mirrors `feme::cpu::FemeTileResidency` (RuntimeABI.h).
typedef struct {
  const unsigned char *Tiles;
  const unsigned char *Subresources;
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
} FemeRTTileResidency;

// Residency feedback accumulated by a `.status` entry: the AND of every
// touched tile's residency, starting fully mapped.
typedef struct {
  const FemeRTTileResidency *Real;
  uint32_t Status;
  // Set while fetching a filter tap or mip level whose quantized weight is
  // zero; stock WARP leaves such texels out of the residency footprint.
  _Bool SkipTap, SkipLevel;
} FemeRTResidencyCtx;

// Plain entries see this null context. A `.status` entry's implementation
// shadows it with a parameter of the same name, so the descriptor loads
// below select residency tracking without changing the plain entries' code.
static FemeRTResidencyCtx *const femeRTResidency = 0;

__attribute__((always_inline)) static _Bool
femeRTTileMapped(const FemeRTTileResidency *R, uint64_t Tile) {
  if (Tile >= R->TileCount)
    return 0;
  const void *Entry;
  __builtin_memcpy(&Entry, R->Tiles + Tile * R->TileStride, sizeof(Entry));
  return Entry != 0;
}

// Mirrors `feme::cpu::FemeDescriptor` (RuntimeABI.h).
typedef struct {
  void *Data;
  uint64_t SizeInBytes;
  uint32_t Stride;
  uint32_t Format;
  uint32_t Kind;
  uint32_t Flags;
  void *Counter;
  uint32_t Swizzle;
  const FemeRTResourceAccessGuard *AccessGuard;
  const FemeRTTileResidency *Residency;
} FemeRTDescriptor;

// An internal, already-bounds-checked view of one descriptor's fields --
// returned instead of the raw struct so every caller shares one
// heap-index-check implementation. `IndexOK` records whether the heap
// index itself was in range (the "always on" check from "Bounds checking")
// but is otherwise redundant with `Kind`: an out-of-range index yields
// `Kind == ResourceKind::None`, which never matches any real access's
// expected kind, so no caller below needs to consult it separately.
typedef struct {
  void *Data;
  uint64_t SizeInBytes;
  uint32_t Stride;
  uint32_t Format;
  uint32_t Kind;
  uint32_t Flags;
  uint32_t Swizzle;
  _Bool IndexOK;
  const FemeRTResourceAccessGuard *AccessGuard;
  const FemeRTTileResidency *Residency;
} FemeRTLoaded;

//--- Shared helpers ----------------------------------------------------------

// Loads descriptor `Index` of `Heap`/`HeapCount`, or an all-zero
// (`Kind = None`) `FemeRTLoaded` with `IndexOK = false` if
// `Index >= HeapCount` -- "An index >= HeapCount yields the all-zero
// descriptor. Never skippable" (see "Per-descriptor control"). This never
// reads through `Heap` at all when the index is out of range, since
// `HeapCount == 0` means `Heap` may not point at anything.
__attribute__((always_inline)) static FemeRTLoaded
femeRTLoadDescriptor(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                     uint32_t Index) {
  if (Index >= HeapCount) {
    // ResourceKind::None == 0.
    FemeRTLoaded OutOfBounds = {0};
    return OutOfBounds;
  }
  const FemeRTDescriptor *Desc = &Heap[Index];
  FemeRTLoaded Loaded = {
      Desc->Data,        Desc->SizeInBytes, Desc->Stride,  Desc->Format,
      Desc->Kind,        Desc->Flags,       Desc->Swizzle, 1,
      Desc->AccessGuard, Desc->Residency};
  return Loaded;
}

__attribute__((always_inline)) static _Bool
femeRTValidateResourceAccess(const FemeRTResourceAccessGuard *Guard,
                             uint64_t Offset, uint64_t Size, uint32_t Flags) {
  if (!Guard)
    return 1;
  int32_t Result = Guard->Validate(Guard->Context, Offset, Size, Flags);
  if (!Result)
    return 1;
  Guard->RecordFailure(Guard->Context, Result);
  return 0;
}

__attribute__((always_inline)) static _Bool
femeRTValidateBufferAccess(FemeRTLoaded Desc, uint64_t Offset, uint64_t Size,
                           uint32_t Flags) {
  return femeRTValidateResourceAccess(Desc.AccessGuard, Offset, Size, Flags);
}

// Whether an access of `AccessSize` bytes at `Offset` through a descriptor
// of kind `Kind`/size `Size`/flags `Flags` is allowed: the descriptor's
// kind must match `ExpectedKind` (which is never `ResourceKind::None == 0`,
// so this also implements "ignored when `Kind == None`" -- an all-zero
// descriptor never matches), and the access must either fit
// (`Offset <= SizeInBytes - AccessSize`, see "Bounds checking") or the
// descriptor must carry `FEME_DESCRIPTOR_TRUSTED == 1 << 3` (see
// "Per-descriptor control").
__attribute__((always_inline)) static _Bool
femeRTCheckAccess(uint32_t Kind, uint32_t ExpectedKind, uint64_t Size,
                  uint32_t Flags, uint64_t Offset, uint64_t AccessSize) {
  _Bool KindOK = Kind == ExpectedKind;
  _Bool RangeOK = AccessSize <= Size && Offset <= Size - AccessSize;
  _Bool Trusted = (Flags & 8u) != 0;
  return KindOK && (RangeOK || Trusted);
}

__attribute__((always_inline)) static _Bool
femeRTCheckTypedAccess(FemeRTLoaded Desc, uint64_t ElementIndex,
                       uint64_t ElemSize) {
  // Check in elements so a wrapped byte offset cannot alias a valid texel.
  return ElemSize != 0 &&
         femeRTCheckAccess(Desc.Kind, /*ResourceKind::Typed=*/1,
                           Desc.SizeInBytes / ElemSize, Desc.Flags,
                           ElementIndex, 1);
}

// Unpacks a `R8G8B8A8_UNORM` value (four normalized `[0, 255]` bytes,
// little-endian: R, G, B, A) into a `<4 x float>` in `[0.0, 1.0]`.
__attribute__((always_inline)) static FemeRTv4f32
femeRTUnpackR8G8B8A8Unorm(uint32_t Raw) {
  uint8_t B0 = (uint8_t)Raw;
  uint8_t B1 = (uint8_t)(Raw >> 8);
  uint8_t B2 = (uint8_t)(Raw >> 16);
  uint8_t B3 = (uint8_t)(Raw >> 24);
  FemeRTv4f32 V;
  V[0] = (float)B0 / 255.0f;
  V[1] = (float)B1 / 255.0f;
  V[2] = (float)B2 / 255.0f;
  V[3] = (float)B3 / 255.0f;
  return V;
}

// The inverse of `femeRTUnpackR8G8B8A8Unorm`: clamps each component to
// `[0.0, 1.0]`, scales to `[0, 255]`, and packs the four rounded bytes
// little-endian into one `uint32_t`.
__attribute__((always_inline)) static uint32_t
femeRTPackR8G8B8A8Unorm(FemeRTv4f32 Value) {
  float C0 = __builtin_fminf(__builtin_fmaxf(Value[0], 0.0f), 1.0f);
  float C1 = __builtin_fminf(__builtin_fmaxf(Value[1], 0.0f), 1.0f);
  float C2 = __builtin_fminf(__builtin_fmaxf(Value[2], 0.0f), 1.0f);
  float C3 = __builtin_fminf(__builtin_fmaxf(Value[3], 0.0f), 1.0f);
  uint8_t I0 = (uint8_t)__builtin_roundf(C0 * 255.0f);
  uint8_t I1 = (uint8_t)__builtin_roundf(C1 * 255.0f);
  uint8_t I2 = (uint8_t)__builtin_roundf(C2 * 255.0f);
  uint8_t I3 = (uint8_t)__builtin_roundf(C3 * 255.0f);
  return (uint32_t)I0 | ((uint32_t)I1 << 8) | ((uint32_t)I2 << 16) |
         ((uint32_t)I3 << 24);
}

// Unpacks a `R8G8B8A8_SNORM` value (four signed-normalized bytes,
// little-endian: R, G, B, A) into a `<4 x float>` in `[-1.0, 1.0]`, per the
// Vulkan spec's SNORM conversion (47.3 "Conversion from Normalized Fixed-
// Point to Floating-Point"): `value = max(c / 127, -1.0)`.
__attribute__((always_inline)) static FemeRTv4f32
femeRTUnpackR8G8B8A8Snorm(uint32_t Raw) {
  int8_t B0 = (int8_t)(uint8_t)Raw;
  int8_t B1 = (int8_t)(uint8_t)(Raw >> 8);
  int8_t B2 = (int8_t)(uint8_t)(Raw >> 16);
  int8_t B3 = (int8_t)(uint8_t)(Raw >> 24);
  FemeRTv4f32 V;
  V[0] = __builtin_fmaxf((float)B0 / 127.0f, -1.0f);
  V[1] = __builtin_fmaxf((float)B1 / 127.0f, -1.0f);
  V[2] = __builtin_fmaxf((float)B2 / 127.0f, -1.0f);
  V[3] = __builtin_fmaxf((float)B3 / 127.0f, -1.0f);
  return V;
}

// The inverse of `femeRTUnpackR8G8B8A8Snorm`: clamps each component to
// `[-1.0, 1.0]`, scales to `[-127, 127]`, and packs the four rounded bytes
// little-endian into one `uint32_t`.
__attribute__((always_inline)) static uint32_t
femeRTPackR8G8B8A8Snorm(FemeRTv4f32 Value) {
  float C0 = __builtin_fminf(__builtin_fmaxf(Value[0], -1.0f), 1.0f);
  float C1 = __builtin_fminf(__builtin_fmaxf(Value[1], -1.0f), 1.0f);
  float C2 = __builtin_fminf(__builtin_fmaxf(Value[2], -1.0f), 1.0f);
  float C3 = __builtin_fminf(__builtin_fmaxf(Value[3], -1.0f), 1.0f);
  uint8_t I0 = (uint8_t)(int8_t)__builtin_roundf(C0 * 127.0f);
  uint8_t I1 = (uint8_t)(int8_t)__builtin_roundf(C1 * 127.0f);
  uint8_t I2 = (uint8_t)(int8_t)__builtin_roundf(C2 * 127.0f);
  uint8_t I3 = (uint8_t)(int8_t)__builtin_roundf(C3 * 127.0f);
  return (uint32_t)I0 | ((uint32_t)I1 << 8) | ((uint32_t)I2 << 16) |
         ((uint32_t)I3 << 24);
}

// Unpacks a `R8_UNORM` value (one normalized `[0, 255]` byte) into a
// `<4 x float>` in `[0.0, 1.0]` -- roadmap H19j, the single-channel
// analogue of `femeRTUnpackR8G8B8A8Unorm` above. The unread G/B components
// pad `0.0`, alpha pads `1.0`, matching `femeRTUnpackImageTexel`'s own
// partial-component convention (`R32_FLOAT` et al.).
__attribute__((always_inline)) static FemeRTv4f32
femeRTUnpackR8Unorm(uint8_t Raw) {
  FemeRTv4f32 V = {(float)Raw / 255.0f, 0.0f, 0.0f, 1.0f};
  return V;
}

// The inverse of `femeRTUnpackR8Unorm`: clamps the first component to
// `[0.0, 1.0]`, scales to `[0, 255]`, and rounds to the nearest byte.
__attribute__((always_inline)) static uint8_t
femeRTPackR8Unorm(FemeRTv4f32 Value) {
  float C0 = __builtin_fminf(__builtin_fmaxf(Value[0], 0.0f), 1.0f);
  return (uint8_t)__builtin_roundf(C0 * 255.0f);
}

// Unpacks a `R8_SNORM` value (one signed-normalized byte) into a
// `<4 x float>` in `[-1.0, 1.0]` -- roadmap H19j, the single-channel
// analogue of `femeRTUnpackR8G8B8A8Snorm` above.
__attribute__((always_inline)) static FemeRTv4f32
femeRTUnpackR8Snorm(uint8_t Raw) {
  int8_t B0 = (int8_t)Raw;
  FemeRTv4f32 V = {__builtin_fmaxf((float)B0 / 127.0f, -1.0f), 0.0f, 0.0f,
                   1.0f};
  return V;
}

// The inverse of `femeRTUnpackR8Snorm`: clamps the first component to
// `[-1.0, 1.0]`, scales to `[-127, 127]`, and rounds to the nearest byte.
__attribute__((always_inline)) static uint8_t
femeRTPackR8Snorm(FemeRTv4f32 Value) {
  float C0 = __builtin_fminf(__builtin_fmaxf(Value[0], -1.0f), 1.0f);
  return (uint8_t)(int8_t)__builtin_roundf(C0 * 127.0f);
}

// Unpacks a `R8G8_UNORM` value (two normalized `[0, 255]` bytes,
// little-endian: R, G) into a `<4 x float>` in `[0.0, 1.0]` -- roadmap
// H19n, the two-channel analogue of `femeRTUnpackR8Unorm` above. The
// unread B channel pads `0.0`, alpha pads `1.0`.
__attribute__((always_inline)) static FemeRTv4f32
femeRTUnpackR8G8Unorm(uint16_t Raw) {
  uint8_t B0 = (uint8_t)Raw;
  uint8_t B1 = (uint8_t)(Raw >> 8);
  FemeRTv4f32 V = {(float)B0 / 255.0f, (float)B1 / 255.0f, 0.0f, 1.0f};
  return V;
}

// The inverse of `femeRTUnpackR8G8Unorm`: clamps each component to
// `[0.0, 1.0]`, scales to `[0, 255]`, and packs the two bytes
// little-endian.
__attribute__((always_inline)) static uint16_t
femeRTPackR8G8Unorm(FemeRTv4f32 Value) {
  float C0 = __builtin_fminf(__builtin_fmaxf(Value[0], 0.0f), 1.0f);
  float C1 = __builtin_fminf(__builtin_fmaxf(Value[1], 0.0f), 1.0f);
  uint8_t B0 = (uint8_t)__builtin_roundf(C0 * 255.0f);
  uint8_t B1 = (uint8_t)__builtin_roundf(C1 * 255.0f);
  return (uint16_t)B0 | ((uint16_t)B1 << 8);
}

// Unpacks a `R8G8_SNORM` value (two signed-normalized bytes,
// little-endian: R, G) into a `<4 x float>` in `[-1.0, 1.0]` -- roadmap
// H19n, the two-channel analogue of `femeRTUnpackR8Snorm` above.
__attribute__((always_inline)) static FemeRTv4f32
femeRTUnpackR8G8Snorm(uint16_t Raw) {
  int8_t B0 = (int8_t)(uint8_t)Raw;
  int8_t B1 = (int8_t)(uint8_t)(Raw >> 8);
  FemeRTv4f32 V = {__builtin_fmaxf((float)B0 / 127.0f, -1.0f),
                   __builtin_fmaxf((float)B1 / 127.0f, -1.0f), 0.0f, 1.0f};
  return V;
}

// The inverse of `femeRTUnpackR8G8Snorm`: clamps each component to
// `[-1.0, 1.0]`, scales to `[-127, 127]`, and packs the two bytes
// little-endian.
__attribute__((always_inline)) static uint16_t
femeRTPackR8G8Snorm(FemeRTv4f32 Value) {
  float C0 = __builtin_fminf(__builtin_fmaxf(Value[0], -1.0f), 1.0f);
  float C1 = __builtin_fminf(__builtin_fmaxf(Value[1], -1.0f), 1.0f);
  uint8_t B0 = (uint8_t)(int8_t)__builtin_roundf(C0 * 127.0f);
  uint8_t B1 = (uint8_t)(int8_t)__builtin_roundf(C1 * 127.0f);
  return (uint16_t)B0 | ((uint16_t)B1 << 8);
}

// Unpacks a `R16_UNORM` value (one normalized `[0, 65535]` 16-bit word)
// into a `<4 x float>` in `[0.0, 1.0]` -- roadmap H19n, the
// single-channel analogue of `femeRTUnpackR16G16B16A16Unorm` below. The
// unread G/B components pad `0.0`, alpha pads `1.0`.
__attribute__((always_inline)) static FemeRTv4f32
femeRTUnpackR16Unorm(uint16_t Raw) {
  FemeRTv4f32 V = {(float)Raw / 65535.0f, 0.0f, 0.0f, 1.0f};
  return V;
}

// The inverse of `femeRTUnpackR16Unorm`: clamps the first component to
// `[0.0, 1.0]`, scales to `[0, 65535]`, and rounds to the nearest word.
__attribute__((always_inline)) static uint16_t
femeRTPackR16Unorm(FemeRTv4f32 Value) {
  float C0 = __builtin_fminf(__builtin_fmaxf(Value[0], 0.0f), 1.0f);
  return (uint16_t)__builtin_roundf(C0 * 65535.0f);
}

// Unpacks a `R16_SNORM` value (one signed-normalized 16-bit word) into a
// `<4 x float>` in `[-1.0, 1.0]` -- roadmap H19n, the single-channel
// analogue of `femeRTUnpackR16G16B16A16Snorm` below.
__attribute__((always_inline)) static FemeRTv4f32
femeRTUnpackR16Snorm(uint16_t Raw) {
  FemeRTv4f32 V = {__builtin_fmaxf((float)(int16_t)Raw / 32767.0f, -1.0f),
                   0.0f, 0.0f, 1.0f};
  return V;
}

// The inverse of `femeRTUnpackR16Snorm`: clamps the first component to
// `[-1.0, 1.0]`, scales to `[-32767, 32767]`, and rounds to the nearest
// word.
__attribute__((always_inline)) static uint16_t
femeRTPackR16Snorm(FemeRTv4f32 Value) {
  float C0 = __builtin_fminf(__builtin_fmaxf(Value[0], -1.0f), 1.0f);
  return (uint16_t)(int16_t)__builtin_roundf(C0 * 32767.0f);
}

// Unpacks a `R16G16_UNORM` value (two normalized `[0, 65535]` 16-bit
// words, little-endian: R, G) into a `<4 x float>` in `[0.0, 1.0]` --
// roadmap H19n, the two-channel analogue of `femeRTUnpackR16Unorm`
// above. The unread B channel pads `0.0`, alpha pads `1.0`.
__attribute__((always_inline)) static FemeRTv4f32
femeRTUnpackR16G16Unorm(const uint16_t Raw[2]) {
  FemeRTv4f32 V = {(float)Raw[0] / 65535.0f, (float)Raw[1] / 65535.0f, 0.0f,
                   1.0f};
  return V;
}

// The inverse of `femeRTUnpackR16G16Unorm`: clamps each component to
// `[0.0, 1.0]`, scales to `[0, 65535]`, and packs the two rounded words
// little-endian into \p Out.
__attribute__((always_inline)) static void
femeRTPackR16G16Unorm(FemeRTv4f32 Value, uint16_t Out[2]) {
  float C0 = __builtin_fminf(__builtin_fmaxf(Value[0], 0.0f), 1.0f);
  float C1 = __builtin_fminf(__builtin_fmaxf(Value[1], 0.0f), 1.0f);
  Out[0] = (uint16_t)__builtin_roundf(C0 * 65535.0f);
  Out[1] = (uint16_t)__builtin_roundf(C1 * 65535.0f);
}

// Unpacks a `R16G16_SNORM` value (two signed-normalized `[-32767,
// 32767]` 16-bit words, little-endian: R, G) into a `<4 x float>` in
// `[-1.0, 1.0]` -- roadmap H19n, the two-channel analogue of
// `femeRTUnpackR16Snorm` above.
__attribute__((always_inline)) static FemeRTv4f32
femeRTUnpackR16G16Snorm(const uint16_t Raw[2]) {
  FemeRTv4f32 V = {__builtin_fmaxf((float)(int16_t)Raw[0] / 32767.0f, -1.0f),
                   __builtin_fmaxf((float)(int16_t)Raw[1] / 32767.0f, -1.0f),
                   0.0f, 1.0f};
  return V;
}

// The inverse of `femeRTUnpackR16G16Snorm`: clamps each component to
// `[-1.0, 1.0]`, scales to `[-32767, 32767]`, and packs the two rounded
// words little-endian into \p Out.
__attribute__((always_inline)) static void
femeRTPackR16G16Snorm(FemeRTv4f32 Value, uint16_t Out[2]) {
  float C0 = __builtin_fminf(__builtin_fmaxf(Value[0], -1.0f), 1.0f);
  float C1 = __builtin_fminf(__builtin_fmaxf(Value[1], -1.0f), 1.0f);
  Out[0] = (uint16_t)(int16_t)__builtin_roundf(C0 * 32767.0f);
  Out[1] = (uint16_t)(int16_t)__builtin_roundf(C1 * 32767.0f);
}

// Unpacks a `R16G16B16A16_UNORM` value (four normalized `[0, 65535]`
// 16-bit words, little-endian) into a `<4 x float>` in `[0.0, 1.0]` --
// roadmap H19h, the 16-bit-per-component analogue of
// `femeRTUnpackR8G8B8A8Unorm` above.
__attribute__((always_inline)) static FemeRTv4f32
femeRTUnpackR16G16B16A16Unorm(const uint16_t Raw[4]) {
  FemeRTv4f32 V;
  V[0] = (float)Raw[0] / 65535.0f;
  V[1] = (float)Raw[1] / 65535.0f;
  V[2] = (float)Raw[2] / 65535.0f;
  V[3] = (float)Raw[3] / 65535.0f;
  return V;
}

// The inverse of `femeRTUnpackR16G16B16A16Unorm`: clamps each component to
// `[0.0, 1.0]`, scales to `[0, 65535]`, and packs the four rounded words
// little-endian into \p Out.
__attribute__((always_inline)) static void
femeRTPackR16G16B16A16Unorm(FemeRTv4f32 Value, uint16_t Out[4]) {
  float C0 = __builtin_fminf(__builtin_fmaxf(Value[0], 0.0f), 1.0f);
  float C1 = __builtin_fminf(__builtin_fmaxf(Value[1], 0.0f), 1.0f);
  float C2 = __builtin_fminf(__builtin_fmaxf(Value[2], 0.0f), 1.0f);
  float C3 = __builtin_fminf(__builtin_fmaxf(Value[3], 0.0f), 1.0f);
  Out[0] = (uint16_t)__builtin_roundf(C0 * 65535.0f);
  Out[1] = (uint16_t)__builtin_roundf(C1 * 65535.0f);
  Out[2] = (uint16_t)__builtin_roundf(C2 * 65535.0f);
  Out[3] = (uint16_t)__builtin_roundf(C3 * 65535.0f);
}

// Unpacks a `R16G16B16A16_SNORM` value (four signed-normalized
// `[-32767, 32767]` 16-bit words, little-endian) into a `<4 x float>` in
// `[-1.0, 1.0]` -- roadmap H19h, the 16-bit-per-component analogue of
// `femeRTUnpackR8G8B8A8Snorm` above. `-32768` clamps to `-1.0` the same
// way `femeRTUnpackR8G8B8A8Snorm`'s own `-128` does, matching the Vulkan
// spec's own SNORM decode (`max(c / 32767, -1.0)`).
__attribute__((always_inline)) static FemeRTv4f32
femeRTUnpackR16G16B16A16Snorm(const uint16_t Raw[4]) {
  FemeRTv4f32 V;
  V[0] = __builtin_fmaxf((float)(int16_t)Raw[0] / 32767.0f, -1.0f);
  V[1] = __builtin_fmaxf((float)(int16_t)Raw[1] / 32767.0f, -1.0f);
  V[2] = __builtin_fmaxf((float)(int16_t)Raw[2] / 32767.0f, -1.0f);
  V[3] = __builtin_fmaxf((float)(int16_t)Raw[3] / 32767.0f, -1.0f);
  return V;
}

// The inverse of `femeRTUnpackR16G16B16A16Snorm`: clamps each component to
// `[-1.0, 1.0]`, scales to `[-32767, 32767]`, and packs the four rounded
// words little-endian into \p Out.
__attribute__((always_inline)) static void
femeRTPackR16G16B16A16Snorm(FemeRTv4f32 Value, uint16_t Out[4]) {
  float C0 = __builtin_fminf(__builtin_fmaxf(Value[0], -1.0f), 1.0f);
  float C1 = __builtin_fminf(__builtin_fmaxf(Value[1], -1.0f), 1.0f);
  float C2 = __builtin_fminf(__builtin_fmaxf(Value[2], -1.0f), 1.0f);
  float C3 = __builtin_fminf(__builtin_fmaxf(Value[3], -1.0f), 1.0f);
  Out[0] = (uint16_t)(int16_t)__builtin_roundf(C0 * 32767.0f);
  Out[1] = (uint16_t)(int16_t)__builtin_roundf(C1 * 32767.0f);
  Out[2] = (uint16_t)(int16_t)__builtin_roundf(C2 * 32767.0f);
  Out[3] = (uint16_t)(int16_t)__builtin_roundf(C3 * 32767.0f);
}

//--- Typed-buffer `<4 x float>` view ------------------------------------------

// Forward declarations: `femeRTImageFormatElementSize`/
// `femeRTUnpackImageTexel`/`femeRTPackImageTexel` (roadmap E25/E26/H19a)
// are defined later in this file (alongside the storage/sampled-image
// path that originated them), but roadmap H8d's typed-buffer `<4 x
// float>` load/store below reuse them directly rather than special-casing
// each format a second time -- see those functions' own doc comments for
// the full per-format scope this reuse inherits.
__attribute__((always_inline)) static uint64_t
femeRTImageFormatElementSize(uint32_t Format);
__attribute__((always_inline)) static uint32_t
femeRTBufferResidency(FemeRTLoaded Desc, uint64_t ByteOffset);
__attribute__((noinline)) static FemeRTv4f32
femeRTUnpackImageTexel(uint32_t Format, const unsigned char *Ptr);
__attribute__((always_inline)) static void
femeRTPackImageTexel(uint32_t Format, unsigned char *Ptr, FemeRTv4f32 Texel);
__attribute__((always_inline)) static FemeRTv4f32
femeRTApplyImageSwizzle(FemeRTv4f32 Color, uint32_t Swizzle);

// `feme.cpu.resource.load.typed.v4f32` (see `feme::cpu::ResourceCalls`):
// reads a `<4 x float>` element through a bindless typed-buffer
// descriptor, switching on `Format` (see `feme::cpu::ResourceFormat` in
// RuntimeABI.h) via the shared `femeRTImageFormatElementSize`/
// `femeRTUnpackImageTexel` tables the storage/sampled-image path already
// uses -- see "Descriptor formats" for why the conversion has to be a
// runtime switch rather than something the compiler can select at compile
// time. `ResourceKind::Typed == 1`. An inactive lane (`Mask == false`) or a
// failing bounds/kind check reads as zero, never touching `Heap`'s memory
// (see "Bounds checking").
//
// `OpImageFetch`/`OpImageRead` always return a full `<4 x T>` per SPIR-V's
// own spec regardless of the underlying format's real channel count, so a
// narrower-than-4-component format's *read* side still goes through this
// 4-wide load, not the scalar `feme.cpu.resource.load.typed.f32` (roadmap
// L9, only reached by a scalar-typed *store*, whose Texel operand SPIR-V
// shapes to match the shader's own declared element type). The unread
// G/B lanes pad `0`, alpha pads `1`, matching `femeRTUnpackImageTexel`'s
// own partial-component convention for the same format.
FemeRTv4f32 femeCpuResourceLoadTypedV4F32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex,
    _Bool Mask) asm("feme.cpu.resource.load.typed.v4f32");

__attribute__((always_inline)) FemeRTv4f32 femeCpuResourceLoadTypedV4F32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  // (Roadmap H8d) Reuses `femeRTImageFormatElementSize`/
  // `femeRTUnpackImageTexel` -- the same per-format conversion tables the
  // storage/sampled-image path and the scalar `feme.cpu.resource.load.
  // typed.f32` intrinsic (roadmap L9) already share -- rather than
  // special-casing each format a second time here. `Format.cpp`'s
  // `isTexelBufferFormatSupported` only ever admits a format this table
  // itself recognizes into a typed-buffer descriptor, so the `ElemSize ==
  // 0` fallback below is unreachable in practice; kept only so an
  // unrecognized format still reads a well-defined 16-byte-stride zero
  // rather than dividing by a zero stride.
  uint64_t ElemSize = femeRTImageFormatElementSize(Desc.Format);
  if (ElemSize == 0)
    ElemSize = 16;
  uint64_t ByteOffset = ElementIndex * ElemSize;
  _Bool AccessOK = femeRTCheckTypedAccess(Desc, ElementIndex, ElemSize);
  if (!(AccessOK && Mask &&
        femeRTValidateBufferAccess(Desc, ByteOffset, ElemSize, 0))) {
    FemeRTv4f32 Zero = {0.0f, 0.0f, 0.0f, 0.0f};
    return Zero;
  }
  const unsigned char *Ptr = (const unsigned char *)Desc.Data + ByteOffset;
  return femeRTApplyImageSwizzle(femeRTUnpackImageTexel(Desc.Format, Ptr),
                                 Desc.Swizzle);
}

// `feme.cpu.resource.store.typed.v4f32`: the store counterpart of
// `feme.cpu.resource.load.typed.v4f32` above -- same descriptor lookup,
// bounds/kind check and `femeRTImageFormatElementSize`/
// `femeRTPackImageTexel` format dispatch, plus the UAV check "Descriptor
// heaps" requires for any write (`FEME_DESCRIPTOR_UAV == 1 << 0`; a
// constant buffer or other read-only view's `Flags` never sets it, so a
// store through one is silently dropped rather than corrupting it). An
// out-of-bounds or inactive-lane write is dropped, never touching `Heap`'s
// memory, matching the load's "reads zero" rule with "writes ignored" (see
// "Bounds checking"). `Format.cpp`'s `isStorageTexelBufferFormatSupported`
// (narrower than `isTexelBufferFormatSupported`, roadmap H8d) is what
// keeps a real driver from ever exposing
// `VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT` for a format
// `femeRTPackImageTexel` cannot actually pack (most notably
// `B8G8R8A8_UNORM`) -- this function itself stays total (silently drops
// an unpackable format's write) rather than additionally guarding against
// that here.
void femeCpuResourceStoreTypedV4F32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, FemeRTv4f32 Value,
    _Bool Mask) asm("feme.cpu.resource.store.typed.v4f32");

__attribute__((always_inline)) void
femeCpuResourceStoreTypedV4F32(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                               uint32_t DescriptorIndex, uint64_t ElementIndex,
                               FemeRTv4f32 Value, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  uint64_t ElemSize = femeRTImageFormatElementSize(Desc.Format);
  if (ElemSize == 0)
    ElemSize = 16;
  uint64_t ByteOffset = ElementIndex * ElemSize;
  _Bool AccessOK = femeRTCheckTypedAccess(Desc, ElementIndex, ElemSize);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!(AccessOK && Mask && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, ElemSize, 0)))
    return;
  unsigned char *Ptr = (unsigned char *)Desc.Data + ByteOffset;
  femeRTPackImageTexel(Desc.Format, Ptr, Value);
}

//--- Typed-buffer `<4 x i32>` view
//---------------------------------------------

// A 4-lane `int32_t` vector, compiled to LLVM IR's `<4 x i32>`.
typedef int32_t FemeRTv4i32 __attribute__((vector_size(16)));

// The same vector type, with its assumed pointer alignment relaxed to 4
// bytes, matching `FemeRTv4f32Unaligned` above.
typedef int32_t FemeRTv4i32Unaligned
    __attribute__((vector_size(16), aligned(4)));

// The narrower `ivec2`/`ivec3` counterparts of `FemeRTv4i32` above, matching
// `FemeRTv2f32`/`FemeRTv3f32`'s un-padded `<2 x i32>`/`<3 x i32>` shape
// (roadmap H6g-b-a-i-a-i-c).
typedef int32_t FemeRTv2i32 __attribute__((vector_size(8)));
typedef int32_t FemeRTv2i32Unaligned
    __attribute__((vector_size(8), aligned(4)));
typedef int32_t FemeRTv3i32 __attribute__((vector_size(12)));
typedef int32_t FemeRTv3i32Unaligned
    __attribute__((vector_size(12), aligned(4)));

// (Roadmap H137) The `int64_t`/`uint64_t` element counterpart of
// `FemeRTv2i32` above, needed for an HLSL `int64_t2` (or `uint64_t2`-typed)
// raw/structured-buffer load or store (e.g. `WaveOps/
// WaveActiveAllEqual.int64.test`'s own input buffers) --
// `mangleResourceCallName` already mangles a 64-bit integer element as `i64`
// generically (see `appendScalarMangling`), only the runtime definitions
// themselves were missing. `<3 x i64>`/`<4 x i64>` (24/32 bytes) are
// deliberately not added alongside these: unlike every other vector width this
// runtime already defines, a value that size no longer fits this ABI's
// direct-return/ direct-by-value-argument register budget, so Clang coerces it
// to an indirect (`sret`-for-return, pointer-for-argument) calling convention
// -- a third coercion shape `feme::cpu::ResourceLoweringPass`'s call-building
// code does not yet generate to match, unlike the "widen a narrow vector"
// and "same-size bitcast" shapes it already handles (see the call-site
// comment on `feme::cpu::ResourceCalls`). Adding the `<3/4 x i64>` runtime
// definitions without that caller-side ABI awareness would silently link a
// type-mismatched declaration/definition pair, producing wrong results
// rather than the missing-symbol failure this milestone actually fixes
// (see agent_thoughts.md for the concrete analysis). Tracked as its own
// follow-on roadmap item.
typedef int64_t FemeRTv2i64 __attribute__((vector_size(16)));
typedef int64_t FemeRTv2i64Unaligned
    __attribute__((vector_size(16), aligned(8)));

// Unpacks a `R8G8B8A8_UINT` value (four unsigned bytes, little-endian: R,
// G, B, A) into a `<4 x i32>` by zero-extending each byte.
__attribute__((always_inline)) static FemeRTv4i32
femeRTUnpackR8G8B8A8Uint(uint32_t Raw) {
  FemeRTv4i32 V;
  V[0] = (int32_t)(uint8_t)Raw;
  V[1] = (int32_t)(uint8_t)(Raw >> 8);
  V[2] = (int32_t)(uint8_t)(Raw >> 16);
  V[3] = (int32_t)(uint8_t)(Raw >> 24);
  return V;
}

// The inverse of `femeRTUnpackR8G8B8A8Uint`: truncates each lane to its low
// byte (clamping is the application's own responsibility, matching D3D/
// Vulkan's "out of range values ... produce undefined results" rule for a
// UINT format) and packs the four bytes little-endian into one `uint32_t`.
__attribute__((always_inline)) static uint32_t
femeRTPackR8G8B8A8Uint(FemeRTv4i32 Value) {
  uint8_t I0 = (uint8_t)Value[0];
  uint8_t I1 = (uint8_t)Value[1];
  uint8_t I2 = (uint8_t)Value[2];
  uint8_t I3 = (uint8_t)Value[3];
  return (uint32_t)I0 | ((uint32_t)I1 << 8) | ((uint32_t)I2 << 16) |
         ((uint32_t)I3 << 24);
}

// Unpacks a `R8G8B8A8_SINT` value (four signed bytes, little-endian: R, G,
// B, A) into a `<4 x i32>` by sign-extending each byte.
__attribute__((always_inline)) static FemeRTv4i32
femeRTUnpackR8G8B8A8Sint(uint32_t Raw) {
  FemeRTv4i32 V;
  V[0] = (int32_t)(int8_t)(uint8_t)Raw;
  V[1] = (int32_t)(int8_t)(uint8_t)(Raw >> 8);
  V[2] = (int32_t)(int8_t)(uint8_t)(Raw >> 16);
  V[3] = (int32_t)(int8_t)(uint8_t)(Raw >> 24);
  return V;
}

// The inverse of `femeRTUnpackR8G8B8A8Sint`: truncating each lane to its low
// byte produces the same bit pattern regardless of signedness, so this
// shares `femeRTPackR8G8B8A8Uint`'s implementation exactly -- kept as a
// separate, identically named-per-format entry point for symmetry with the
// unpack side, where the sign extension does differ.
__attribute__((always_inline)) static uint32_t
femeRTPackR8G8B8A8Sint(FemeRTv4i32 Value) {
  return femeRTPackR8G8B8A8Uint(Value);
}

// Unpacks a `R8_UINT` value (one unsigned byte) into a `<4 x i32>` by
// zero-extending it -- roadmap H19j, the single-channel analogue of
// `femeRTUnpackR8G8B8A8Uint` above.
__attribute__((always_inline)) static FemeRTv4i32
femeRTUnpackR8Uint(uint8_t Raw) {
  FemeRTv4i32 V = {(int32_t)Raw, 0, 0, 1};
  return V;
}

// The inverse of `femeRTUnpackR8Uint`: truncates the first lane to its low
// byte (clamping is the application's own responsibility, matching
// `femeRTPackR8G8B8A8Uint`'s own "undefined results" rule for a UINT
// format).
__attribute__((always_inline)) static uint8_t
femeRTPackR8Uint(FemeRTv4i32 Value) {
  return (uint8_t)Value[0];
}

// Unpacks a `R8_SINT` value (one signed byte) into a `<4 x i32>` by
// sign-extending it -- roadmap H19j, the single-channel analogue of
// `femeRTUnpackR8G8B8A8Sint` above.
__attribute__((always_inline)) static FemeRTv4i32
femeRTUnpackR8Sint(uint8_t Raw) {
  FemeRTv4i32 V = {(int32_t)(int8_t)Raw, 0, 0, 1};
  return V;
}

// The inverse of `femeRTUnpackR8Sint`: truncating the first lane to its
// low byte produces the same bit pattern regardless of signedness, so
// this shares `femeRTPackR8Uint`'s implementation exactly, mirroring
// `femeRTPackR8G8B8A8Sint`'s own analogous sharing.
__attribute__((always_inline)) static uint8_t
femeRTPackR8Sint(FemeRTv4i32 Value) {
  return femeRTPackR8Uint(Value);
}

// Unpacks a `R8G8_UINT` value (two unsigned bytes, little-endian: R, G)
// into a `<4 x i32>` by zero-extending each byte -- roadmap H19n, the
// two-channel analogue of `femeRTUnpackR8Uint` above.
__attribute__((always_inline)) static FemeRTv4i32
femeRTUnpackR8G8Uint(uint16_t Raw) {
  FemeRTv4i32 V = {(int32_t)(uint8_t)Raw, (int32_t)(uint8_t)(Raw >> 8), 0, 1};
  return V;
}

// The inverse of `femeRTUnpackR8G8Uint`: truncates each lane to its low
// byte and packs the two bytes little-endian.
__attribute__((always_inline)) static uint16_t
femeRTPackR8G8Uint(FemeRTv4i32 Value) {
  uint8_t B0 = (uint8_t)Value[0];
  uint8_t B1 = (uint8_t)Value[1];
  return (uint16_t)B0 | ((uint16_t)B1 << 8);
}

// Unpacks a `R8G8_SINT` value (two signed bytes, little-endian: R, G)
// into a `<4 x i32>` by sign-extending each byte -- roadmap H19n, the
// two-channel analogue of `femeRTUnpackR8Sint` above.
__attribute__((always_inline)) static FemeRTv4i32
femeRTUnpackR8G8Sint(uint16_t Raw) {
  FemeRTv4i32 V = {(int32_t)(int8_t)(uint8_t)Raw,
                   (int32_t)(int8_t)(uint8_t)(Raw >> 8), 0, 1};
  return V;
}

// The inverse of `femeRTUnpackR8G8Sint`: truncating each lane to its low
// byte produces the same bit pattern regardless of signedness, so this
// shares `femeRTPackR8G8Uint`'s implementation exactly, mirroring
// `femeRTPackR8Sint`'s own analogous sharing.
__attribute__((always_inline)) static uint16_t
femeRTPackR8G8Sint(FemeRTv4i32 Value) {
  return femeRTPackR8G8Uint(Value);
}

// Unpacks a `R16_UINT` value (one unsigned 16-bit word) into a
// `<4 x i32>` by zero-extending it -- roadmap H19n, the single-channel
// analogue of `femeRTUnpackR16G16B16A16Uint` below.
__attribute__((always_inline)) static FemeRTv4i32
femeRTUnpackR16Uint(uint16_t Raw) {
  FemeRTv4i32 V = {(int32_t)Raw, 0, 0, 1};
  return V;
}

// The inverse of `femeRTUnpackR16Uint`: truncates the first lane to its
// low word (clamping is the application's own responsibility, matching
// `femeRTPackR8G8B8A8Uint`'s own "undefined results" rule for a UINT
// format).
__attribute__((always_inline)) static uint16_t
femeRTPackR16Uint(FemeRTv4i32 Value) {
  return (uint16_t)Value[0];
}

// Unpacks a `R16_SINT` value (one signed 16-bit word) into a
// `<4 x i32>` by sign-extending it -- roadmap H19n, the single-channel
// analogue of `femeRTUnpackR16G16B16A16Sint` below.
__attribute__((always_inline)) static FemeRTv4i32
femeRTUnpackR16Sint(uint16_t Raw) {
  FemeRTv4i32 V = {(int32_t)(int16_t)Raw, 0, 0, 1};
  return V;
}

// The inverse of `femeRTUnpackR16Sint`: truncating the first lane to its
// low word produces the same bit pattern regardless of signedness, so
// this shares `femeRTPackR16Uint`'s implementation exactly, mirroring
// `femeRTPackR8G8Sint`'s own analogous sharing.
__attribute__((always_inline)) static uint16_t
femeRTPackR16Sint(FemeRTv4i32 Value) {
  return femeRTPackR16Uint(Value);
}

// Unpacks a `R16G16_UINT` value (two unsigned 16-bit words,
// little-endian) into a `<4 x i32>` by zero-extending each -- roadmap
// H19n, the two-channel analogue of `femeRTUnpackR16Uint` above.
__attribute__((always_inline)) static FemeRTv4i32
femeRTUnpackR16G16Uint(const uint16_t Raw[2]) {
  FemeRTv4i32 V = {(int32_t)Raw[0], (int32_t)Raw[1], 0, 1};
  return V;
}

// The inverse of `femeRTUnpackR16G16Uint`: truncates each lane to its
// low word into \p Out, little-endian.
__attribute__((always_inline)) static void
femeRTPackR16G16Uint(FemeRTv4i32 Value, uint16_t Out[2]) {
  Out[0] = (uint16_t)Value[0];
  Out[1] = (uint16_t)Value[1];
}

// Unpacks a `R16G16_SINT` value (two signed 16-bit words, little-endian)
// into a `<4 x i32>` by sign-extending each -- roadmap H19n, the
// two-channel analogue of `femeRTUnpackR16Sint` above.
__attribute__((always_inline)) static FemeRTv4i32
femeRTUnpackR16G16Sint(const uint16_t Raw[2]) {
  FemeRTv4i32 V = {(int32_t)(int16_t)Raw[0], (int32_t)(int16_t)Raw[1], 0, 1};
  return V;
}

// The inverse of `femeRTUnpackR16G16Sint`: truncating each lane to its
// low word produces the same bit pattern regardless of signedness, so
// this shares `femeRTPackR16G16Uint`'s implementation exactly, mirroring
// `femeRTPackR16Sint`'s own analogous sharing.
__attribute__((always_inline)) static void
femeRTPackR16G16Sint(FemeRTv4i32 Value, uint16_t Out[2]) {
  femeRTPackR16G16Uint(Value, Out);
}

// Forward declarations: `femeRTUnpackImageTexelI32`/`femeRTPackImageTexelI32`
// (roadmap E26/H19a) are defined later in this file, but roadmap H8d's
// typed-buffer `<4 x i32>` load/store below reuse them directly, the
// same way the `<4 x float>` view above reuses `femeRTUnpackImageTexel`/
// `femeRTPackImageTexel`.
__attribute__((noinline)) static FemeRTv4i32
femeRTUnpackImageTexelI32(uint32_t Format, const unsigned char *Ptr);
__attribute__((always_inline)) static void
femeRTPackImageTexelI32(uint32_t Format, unsigned char *Ptr,
                        FemeRTv4i32 Texel);
__attribute__((always_inline)) static void
femeRTPackTypedTexelI32(uint32_t Format, unsigned char *Ptr, FemeRTv4i32 Texel,
                        uint32_t Flags);
__attribute__((always_inline)) static FemeRTv4i32
femeRTApplyImageSwizzleI32(FemeRTv4i32 Color, uint32_t Swizzle);

// `feme.cpu.resource.load.typed.v4i32` (V4, see `feme::cpu::ResourceCalls`):
// reads a `<4 x i32>` element through a bindless typed-buffer descriptor,
// via the shared `femeRTImageFormatElementSize`/`femeRTUnpackImageTexelI32`
// tables the storage/sampled-image path already uses (roadmap H8d) --
// see `feme::cpu::ResourceFormat` in RuntimeABI.h for this project's own
// format numbering. `ResourceKind::Typed == 1`. An inactive lane or a
// failing bounds/kind check reads as zero, never touching `Heap`'s
// memory, exactly like the `<4 x float>` load above (see "Bounds
// checking").
//
// `OpImageFetch`/`OpImageRead` always return a full `<4 x T>` per
// SPIR-V's own spec regardless of the underlying format's real channel
// count, the same "`femeCpuResourceLoadTypedV4F32`'s own comment
// explains for `R32_FLOAT`" reason applying here too. The unread G/B
// lanes pad `0`, alpha pads `1`.
FemeRTv4i32 femeCpuResourceLoadTypedV4I32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex,
    _Bool Mask) asm("feme.cpu.resource.load.typed.v4i32");

__attribute__((always_inline)) FemeRTv4i32 femeCpuResourceLoadTypedV4I32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  uint64_t ElemSize = femeRTImageFormatElementSize(Desc.Format);
  if (ElemSize == 0)
    ElemSize = 16;
  uint64_t ByteOffset = ElementIndex * ElemSize;
  _Bool AccessOK = femeRTCheckTypedAccess(Desc, ElementIndex, ElemSize);
  if (!(AccessOK && Mask &&
        femeRTValidateBufferAccess(Desc, ByteOffset, ElemSize, 0))) {
    FemeRTv4i32 Zero = {0, 0, 0, 0};
    return Zero;
  }
  const unsigned char *Ptr = (const unsigned char *)Desc.Data + ByteOffset;
  return femeRTApplyImageSwizzleI32(femeRTUnpackImageTexelI32(Desc.Format, Ptr),
                                    Desc.Swizzle);
}

// `feme.cpu.resource.store.typed.v4i32`: the store counterpart of
// `feme.cpu.resource.load.typed.v4i32` above, with the same UAV check every
// typed-buffer store requires (see `femeCpuResourceStoreTypedV4F32`).
// `Format.cpp`'s `isStorageTexelBufferFormatSupported` (roadmap H8d) is
// what keeps a real driver from ever exposing this format-agnostic
// dispatch for a format `femeRTPackImageTexelI32` cannot actually pack.
void femeCpuResourceStoreTypedV4I32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, FemeRTv4i32 Value,
    _Bool Mask) asm("feme.cpu.resource.store.typed.v4i32");

__attribute__((always_inline)) void
femeCpuResourceStoreTypedV4I32(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                               uint32_t DescriptorIndex, uint64_t ElementIndex,
                               FemeRTv4i32 Value, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  uint64_t ElemSize = femeRTImageFormatElementSize(Desc.Format);
  if (ElemSize == 0)
    ElemSize = 16;
  uint64_t ByteOffset = ElementIndex * ElemSize;
  _Bool AccessOK = femeRTCheckTypedAccess(Desc, ElementIndex, ElemSize);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!(AccessOK && Mask && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, ElemSize, 0)))
    return;
  unsigned char *Ptr = (unsigned char *)Desc.Data + ByteOffset;
  femeRTPackTypedTexelI32(Desc.Format, Ptr, Value, Desc.Flags);
}

// `feme.cpu.resource.getdimensions.typed.i32` (roadmap H144): `Buffer<T>`/
// `RWBuffer<T>`'s (a typed buffer's own, format-based) `GetDimensions(out
// uint numElements)` -- SPIR-V `OpImageQuerySize` against a `Dim::Buffer`
// image handle (`feme::spirv::ImageQuerySizePattern`'s `.x`-width branch,
// SPIRVToLLVMPatterns.cpp), unlike `femeCpuImageGetDimensions2DV2I32`'s own
// counterpart for an ordinary 2D texture. A typed buffer's descriptor
// carries no separate "element count" field of its own (unlike
// `FemeRTImageDescriptor::Width`/`Height`) -- its declared byte range
// (`SizeInBytes`, set from the `VkBufferView`'s own range at bind time)
// divided by the per-format texel size (`femeRTImageFormatElementSize`,
// the same table `femeCpuResourceLoadTypedV4F32`/`V4I32` above already
// share) gives the element count directly. An unbound handle (`!Data`)
// or an inactive lane reads as `0`, mirroring
// `femeCpuImageGetDimensions2DV2I32`'s own all-zero convention; no bounds
// check applies (this reads only descriptor metadata, never `Data`
// itself, so there is nothing to bounds-check against).
uint32_t femeCpuResourceGetDimensionsTypedI32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    _Bool Mask) asm("feme.cpu.resource.getdimensions.typed.i32");

__attribute__((always_inline)) uint32_t femeCpuResourceGetDimensionsTypedI32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  if (!Mask || !Desc.Data)
    return 0;
  uint64_t ElemSize = femeRTImageFormatElementSize(Desc.Format);
  if (ElemSize == 0)
    return 0;
  return (uint32_t)(Desc.SizeInBytes / ElemSize);
}

// `feme.cpu.resource.getdimensions.raw.i32` (roadmap H160, extended by
// L124(a)): a raw or structured buffer's own `GetDimensions` -- see
// `feme::cpu::ResourceCallKind::GetDimensionsRaw`'s own doc for the
// operand shape. `PrefixOffset` (`0` for a one-member wrapper handle
// whose runtime array starts at byte 0, or the array member's own
// declared byte offset for a real, multi-field storage-buffer block --
// `SPIRVResourceLowering.cpp`'s `lowerAccesses` computes whichever
// applies) is subtracted from the descriptor's own declared byte size
// before dividing by `Stride`, computed here (not by the caller via
// ordinary IR arithmetic around this call) so an unbound handle's `0`
// `SizeInBytes` reads as `0` rather than wrapping around to a huge
// value the naive subtraction would otherwise produce.
uint32_t femeCpuResourceGetDimensionsRawI32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t Stride, uint64_t PrefixOffset,
    _Bool Mask) asm("feme.cpu.resource.getdimensions.raw.i32");

__attribute__((always_inline)) uint32_t femeCpuResourceGetDimensionsRawI32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t Stride, uint64_t PrefixOffset, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  if (!Mask || !Desc.Data || Stride == 0 || Desc.SizeInBytes < PrefixOffset)
    return 0;
  return (uint32_t)((Desc.SizeInBytes - PrefixOffset) / Stride);
}

//--- Raw/structured-buffer views ----------------------------------------------

// `feme.cpu.resource.load.raw.i32`/`.f32`: read a scalar through a bindless
// raw or structured buffer descriptor at a byte offset `feme::cpu::
// ResourceLoweringPass` already computed (see "Descriptor heaps": no format
// conversion applies to raw/structured views, only the bounds/kind check).
// Both `ResourceKind::Raw == 3` and `ResourceKind::Structured == 2` are
// accepted, since the two share this call family (an unstructured
// `ByteAddressBuffer`'s descriptor is `Kind::Raw`; a `StructuredBuffer`'s is
// `Kind::Structured`).
int32_t
femeCpuResourceLoadRawI32(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                          uint32_t DescriptorIndex, uint64_t ByteOffset,
                          _Bool Mask) asm("feme.cpu.resource.load.raw.i32");

__attribute__((always_inline)) int32_t femeCpuResourceLoadRawI32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 4);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 4);
  if (!((OkRaw || OkStructured) && Mask &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 4, 0)))
    return 0;
  const unsigned char *Ptr = (const unsigned char *)Desc.Data + ByteOffset;
  int32_t V;
  __builtin_memcpy(&V, Ptr, sizeof(V));
  return V;
}

// `feme.cpu.resource.residency.typed.i32`: the tile-residency status (`~0u`
// fully mapped, `0` otherwise) of a typed buffer load at the same operands as
// the matching `feme.cpu.resource.load.typed.*` call. A descriptor without
// residency info (any non-reserved buffer) is always fully mapped. Like stock
// WARP, raw and structured loads have no residency status.
uint32_t femeCpuResourceResidencyTypedI32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex,
    _Bool Mask) asm("feme.cpu.resource.residency.typed.i32");

__attribute__((always_inline)) uint32_t femeCpuResourceResidencyTypedI32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, _Bool Mask) {
  if (!Mask)
    return ~0u;
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  uint64_t ElemSize = femeRTImageFormatElementSize(Desc.Format);
  if (ElemSize == 0)
    ElemSize = 16;
  return femeRTBufferResidency(Desc, ElementIndex * ElemSize);
}

void femeCpuResourceStoreRawI32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, int32_t Value,
    _Bool Mask) asm("feme.cpu.resource.store.raw.i32");

__attribute__((always_inline)) void
femeCpuResourceStoreRawI32(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                           uint32_t DescriptorIndex, uint64_t ByteOffset,
                           int32_t Value, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 4);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 4);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!((OkRaw || OkStructured) && Mask && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 4, 0)))
    return;
  unsigned char *Ptr = (unsigned char *)Desc.Data + ByteOffset;
  __builtin_memcpy(Ptr, &Value, sizeof(Value));
}

// (Roadmap H137) `feme.cpu.resource.load.raw.i64`/`.v2i64` and their
// `.store.raw.*` counterparts: the 64-bit-integer-element siblings of
// `.i32`/`.v2i32` above, needed for an HLSL `int64_t`/`int64_t2` (or
// `uint64_t`-typed) raw/structured-buffer load or store (e.g. `WaveOps/
// WaveActiveAllEqual.int64.test`'s own input buffers) -- as with `.i32`
// above, `mangleResourceCallName` already mangled these generically, only
// the runtime definitions themselves were missing. `.v3i64`/`.v4i64` are
// deliberately not added here yet -- see the `FemeRTv2i64` comment above
// for why.
int64_t
femeCpuResourceLoadRawI64(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                          uint32_t DescriptorIndex, uint64_t ByteOffset,
                          _Bool Mask) asm("feme.cpu.resource.load.raw.i64");

__attribute__((always_inline)) int64_t femeCpuResourceLoadRawI64(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 8);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 8);
  if (!((OkRaw || OkStructured) && Mask &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 8, 0)))
    return 0;
  const unsigned char *Ptr = (const unsigned char *)Desc.Data + ByteOffset;
  int64_t V;
  __builtin_memcpy(&V, Ptr, sizeof(V));
  return V;
}

void femeCpuResourceStoreRawI64(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, int64_t Value,
    _Bool Mask) asm("feme.cpu.resource.store.raw.i64");

__attribute__((always_inline)) void
femeCpuResourceStoreRawI64(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                           uint32_t DescriptorIndex, uint64_t ByteOffset,
                           int64_t Value, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 8);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 8);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!((OkRaw || OkStructured) && Mask && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 8, 0)))
    return;
  unsigned char *Ptr = (unsigned char *)Desc.Data + ByteOffset;
  __builtin_memcpy(Ptr, &Value, sizeof(Value));
}

FemeRTv2i64
femeCpuResourceLoadRawV2I64(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                            uint32_t DescriptorIndex, uint64_t ByteOffset,
                            _Bool Mask) asm("feme.cpu.resource.load.raw.v2i64");

__attribute__((always_inline)) FemeRTv2i64 femeCpuResourceLoadRawV2I64(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 16);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 16);
  if (!((OkRaw || OkStructured) && Mask &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 16, 0)))
    return (FemeRTv2i64){0, 0};
  const unsigned char *Ptr = (const unsigned char *)Desc.Data + ByteOffset;
  return *(const FemeRTv2i64Unaligned *)Ptr;
}

void femeCpuResourceStoreRawV2I64(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, FemeRTv2i64 Value,
    _Bool Mask) asm("feme.cpu.resource.store.raw.v2i64");

__attribute__((always_inline)) void
femeCpuResourceStoreRawV2I64(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                             uint32_t DescriptorIndex, uint64_t ByteOffset,
                             FemeRTv2i64 Value, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 16);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 16);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!((OkRaw || OkStructured) && Mask && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 16, 0)))
    return;
  unsigned char *Ptr = (unsigned char *)Desc.Data + ByteOffset;
  *(FemeRTv2i64Unaligned *)Ptr = (FemeRTv2i64Unaligned)Value;
}

// (W4 slice 2) `double`/`double2` raw/structured-buffer elements: the same
// 8/16-byte accesses as `.i64`/`.v2i64` above, reinterpreted as IEEE-754
// doubles (an SM 6.x `ByteAddressBuffer::Load<double>` or a
// `StructuredBuffer<double2>`). Wider `double3`/`double4` accesses are split
// into these by `OpRaising.cpp`, for the ABI reason `FemeRTv2i64` documents.
typedef double FemeRTv2f64 __attribute__((vector_size(16)));

double
femeCpuResourceLoadRawF64(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                          uint32_t DescriptorIndex, uint64_t ByteOffset,
                          _Bool Mask) asm("feme.cpu.resource.load.raw.f64");

__attribute__((always_inline)) double
femeCpuResourceLoadRawF64(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                          uint32_t DescriptorIndex, uint64_t ByteOffset,
                          _Bool Mask) {
  int64_t Bits = femeCpuResourceLoadRawI64(Heap, HeapCount, DescriptorIndex,
                                           ByteOffset, Mask);
  double V;
  __builtin_memcpy(&V, &Bits, sizeof(V));
  return V;
}

void femeCpuResourceStoreRawF64(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, double Value,
    _Bool Mask) asm("feme.cpu.resource.store.raw.f64");

__attribute__((always_inline)) void
femeCpuResourceStoreRawF64(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                           uint32_t DescriptorIndex, uint64_t ByteOffset,
                           double Value, _Bool Mask) {
  int64_t Bits;
  __builtin_memcpy(&Bits, &Value, sizeof(Bits));
  femeCpuResourceStoreRawI64(Heap, HeapCount, DescriptorIndex, ByteOffset, Bits,
                             Mask);
}

FemeRTv2f64
femeCpuResourceLoadRawV2F64(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                            uint32_t DescriptorIndex, uint64_t ByteOffset,
                            _Bool Mask) asm("feme.cpu.resource.load.raw.v2f64");

__attribute__((always_inline)) FemeRTv2f64 femeCpuResourceLoadRawV2F64(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, _Bool Mask) {
  FemeRTv2i64 Bits = femeCpuResourceLoadRawV2I64(
      Heap, HeapCount, DescriptorIndex, ByteOffset, Mask);
  FemeRTv2f64 V;
  __builtin_memcpy(&V, &Bits, sizeof(V));
  return V;
}

void femeCpuResourceStoreRawV2F64(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, FemeRTv2f64 Value,
    _Bool Mask) asm("feme.cpu.resource.store.raw.v2f64");

__attribute__((always_inline)) void
femeCpuResourceStoreRawV2F64(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                             uint32_t DescriptorIndex, uint64_t ByteOffset,
                             FemeRTv2f64 Value, _Bool Mask) {
  FemeRTv2i64 Bits;
  __builtin_memcpy(&Bits, &Value, sizeof(Bits));
  femeCpuResourceStoreRawV2I64(Heap, HeapCount, DescriptorIndex, ByteOffset,
                               Bits, Mask);
}

float femeCpuResourceLoadRawF32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, _Bool Mask) asm("feme.cpu.resource.load.raw.f32");

__attribute__((always_inline)) float
femeCpuResourceLoadRawF32(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                          uint32_t DescriptorIndex, uint64_t ByteOffset,
                          _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 4);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 4);
  if (!((OkRaw || OkStructured) && Mask &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 4, 0)))
    return 0.0f;
  const unsigned char *Ptr = (const unsigned char *)Desc.Data + ByteOffset;
  float V;
  __builtin_memcpy(&V, Ptr, sizeof(V));
  return V;
}

void femeCpuResourceStoreRawF32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, float Value,
    _Bool Mask) asm("feme.cpu.resource.store.raw.f32");

__attribute__((always_inline)) void
femeCpuResourceStoreRawF32(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                           uint32_t DescriptorIndex, uint64_t ByteOffset,
                           float Value, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 4);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 4);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!((OkRaw || OkStructured) && Mask && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 4, 0)))
    return;
  unsigned char *Ptr = (unsigned char *)Desc.Data + ByteOffset;
  __builtin_memcpy(Ptr, &Value, sizeof(Value));
}

// (Roadmap H124c) `feme.cpu.resource.load.raw.f16`/`.store.raw.f16`: the
// `half`-element (`_Float16`) scalar counterpart of `.f32` above, needed
// for a raw/structured-buffer load or store of an HLSL `half` value (e.g.
// `WaveOps/*.fp16.test`'s own input/output buffers) -- `feme::cpu::
// mangleResourceCallName` (ResourceCalls.cpp) already mangles `half`-typed
// (LLVM `half`) elements as `f16` generically, so `feme::cpu::
// SPIRVResourceLoweringPass` was always able to *emit* a call to this
// name; only this runtime definition itself was missing.
_Float16 femeCpuResourceLoadRawF16(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, _Bool Mask) asm("feme.cpu.resource.load.raw.f16");

__attribute__((always_inline)) _Float16
femeCpuResourceLoadRawF16(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                          uint32_t DescriptorIndex, uint64_t ByteOffset,
                          _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 2);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 2);
  if (!((OkRaw || OkStructured) && Mask &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 2, 0)))
    return (_Float16)0.0f;
  const unsigned char *Ptr = (const unsigned char *)Desc.Data + ByteOffset;
  _Float16 V;
  __builtin_memcpy(&V, Ptr, sizeof(V));
  return V;
}

void femeCpuResourceStoreRawF16(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, _Float16 Value,
    _Bool Mask) asm("feme.cpu.resource.store.raw.f16");

__attribute__((always_inline)) void
femeCpuResourceStoreRawF16(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                           uint32_t DescriptorIndex, uint64_t ByteOffset,
                           _Float16 Value, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 2);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 2);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!((OkRaw || OkStructured) && Mask && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 2, 0)))
    return;
  unsigned char *Ptr = (unsigned char *)Desc.Data + ByteOffset;
  __builtin_memcpy(Ptr, &Value, sizeof(Value));
}

// (Roadmap H124c) `feme.cpu.resource.load.raw.i16`/`.store.raw.i16`: the
// `int16_t`/`uint16_t` scalar sibling of `.f16` above, needed for a raw/
// structured-buffer load or store of an HLSL 16-bit integer value (e.g.
// `WaveOps/*.int16.test`'s own input/output buffers).
int16_t femeCpuResourceLoadRawI16(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, _Bool Mask) asm("feme.cpu.resource.load.raw.i16");

__attribute__((always_inline)) int16_t
femeCpuResourceLoadRawI16(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                          uint32_t DescriptorIndex, uint64_t ByteOffset,
                          _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 2);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 2);
  if (!((OkRaw || OkStructured) && Mask &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 2, 0)))
    return 0;
  const unsigned char *Ptr = (const unsigned char *)Desc.Data + ByteOffset;
  int16_t V;
  __builtin_memcpy(&V, Ptr, sizeof(V));
  return V;
}

void femeCpuResourceStoreRawI16(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, int16_t Value,
    _Bool Mask) asm("feme.cpu.resource.store.raw.i16");

__attribute__((always_inline)) void
femeCpuResourceStoreRawI16(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                           uint32_t DescriptorIndex, uint64_t ByteOffset,
                           int16_t Value, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 2);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 2);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!((OkRaw || OkStructured) && Mask && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 2, 0)))
    return;
  unsigned char *Ptr = (unsigned char *)Desc.Data + ByteOffset;
  __builtin_memcpy(Ptr, &Value, sizeof(Value));
}

// (Roadmap L440(c)) `feme.cpu.resource.load.raw.i8`/`.store.raw.i8`: the
// single-byte sibling of `.i16`/`.i32` above. `feme::cpu::
// ResourceLoweringPass`'s `lowerRawLoad`/`lowerRawStore` emit this when a
// local `ByteAddressBuffer`/`RWByteAddressBuffer` variable (one assigned
// from a global resource rather than declared as a global itself, e.g.
// `ByteAddressBuffer Local = gInput;`) is loaded from or stored to: the
// copy-to-local step's own type information is coarser than the global
// case, so the lowering falls back to a byte-granularity decomposition of
// the load/store instead of recognizing the access as a single `i32`.
// (That decomposition is itself legal and doesn't need to be avoided --
// without this entry point, though, every such local-resource load/store
// simply fails to link.)
int8_t femeCpuResourceLoadRawI8(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, _Bool Mask) asm("feme.cpu.resource.load.raw.i8");

__attribute__((always_inline)) int8_t
femeCpuResourceLoadRawI8(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                         uint32_t DescriptorIndex, uint64_t ByteOffset,
                         _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 1);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 1);
  if (!((OkRaw || OkStructured) && Mask &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 1, 0)))
    return 0;
  const unsigned char *Ptr = (const unsigned char *)Desc.Data + ByteOffset;
  int8_t V;
  __builtin_memcpy(&V, Ptr, sizeof(V));
  return V;
}

void femeCpuResourceStoreRawI8(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, int8_t Value,
    _Bool Mask) asm("feme.cpu.resource.store.raw.i8");

__attribute__((always_inline)) void
femeCpuResourceStoreRawI8(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                          uint32_t DescriptorIndex, uint64_t ByteOffset,
                          int8_t Value, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 1);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 1);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!((OkRaw || OkStructured) && Mask && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 1, 0)))
    return;
  unsigned char *Ptr = (unsigned char *)Desc.Data + ByteOffset;
  __builtin_memcpy(Ptr, &Value, sizeof(Value));
}

// `feme.cpu.resource.load.raw.v4f32`: read a whole `<4 x float>` (e.g. a
// GLSL `vec4` member of a uniform/storage block) through a bindless raw or
// structured buffer descriptor in one call -- the same descriptor/bounds
// check the scalar `.f32` variant above performs, just for a 16-byte
// element instead of a 4-byte one. `feme::cpu::mangleResourceCallName`
// already mangles any fixed-vector element type generically (see
// ResourceCalls.cpp), so `feme::cpu::SPIRVResourceLoweringPass` was always
// able to *emit* a call to this name; only this runtime definition itself
// was missing (roadmap H3a: this was the last of a chain of latent gaps
// H3a's `gl_ViewportIndex`-as-fragment-input repro surfaced, the actual
// CTS cases needing a whole-`vec4` load out of a `uniform Colors { vec4
// color[N]; }` block rather than a single scalar).
FemeRTv4f32
femeCpuResourceLoadRawV4F32(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                            uint32_t DescriptorIndex, uint64_t ByteOffset,
                            _Bool Mask) asm("feme.cpu.resource.load.raw.v4f32");

__attribute__((always_inline)) FemeRTv4f32 femeCpuResourceLoadRawV4F32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 16);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 16);
  if (!((OkRaw || OkStructured) && Mask &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 16, 0)))
    return (FemeRTv4f32){0.0f, 0.0f, 0.0f, 0.0f};
  const unsigned char *Ptr = (const unsigned char *)Desc.Data + ByteOffset;
  return *(const FemeRTv4f32Unaligned *)Ptr;
}

void femeCpuResourceStoreRawV4F32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, FemeRTv4f32 Value,
    _Bool Mask) asm("feme.cpu.resource.store.raw.v4f32");

__attribute__((always_inline)) void femeCpuResourceStoreRawV4F32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, FemeRTv4f32 Value, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 16);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 16);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!((OkRaw || OkStructured) && Mask && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 16, 0)))
    return;
  unsigned char *Ptr = (unsigned char *)Desc.Data + ByteOffset;
  *(FemeRTv4f32Unaligned *)Ptr = (FemeRTv4f32Unaligned)Value;
}

// `feme.cpu.resource.load.raw.v2f32`/`.v3f32`/`.v2i32`/`.v3i32`/`.v4i32`
// (roadmap H6g-b-a-i-a-i-c): the narrower-than-`vec4` and integer-vector
// raw-buffer-load/store overloads a `vec2`/`vec3`/`ivec2`/`ivec3`/`ivec4`
// mesh-shader input/output (e.g. a whole-`vec2` load out of a `uniform Foo
// { vec2 v[N]; }` block) actually needs -- `feme::cpu::mangleResourceCallName`
// already mangles any fixed-vector element type generically (see
// ResourceCalls.cpp), so `feme::cpu::ResourceLoweringPass` was always able
// to *emit* a call to these names; only these runtime definitions
// themselves, mirroring `V4F32` above's bindless-descriptor-lookup-then-
// masked-load/store shape one byte width at a time, were missing.
FemeRTv2f32
femeCpuResourceLoadRawV2F32(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                            uint32_t DescriptorIndex, uint64_t ByteOffset,
                            _Bool Mask) asm("feme.cpu.resource.load.raw.v2f32");

__attribute__((always_inline)) FemeRTv2f32 femeCpuResourceLoadRawV2F32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 8);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 8);
  if (!((OkRaw || OkStructured) && Mask &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 8, 0)))
    return (FemeRTv2f32){0.0f, 0.0f};
  const unsigned char *Ptr = (const unsigned char *)Desc.Data + ByteOffset;
  return *(const FemeRTv2f32Unaligned *)Ptr;
}

void femeCpuResourceStoreRawV2F32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, FemeRTv2f32 Value,
    _Bool Mask) asm("feme.cpu.resource.store.raw.v2f32");

__attribute__((always_inline)) void femeCpuResourceStoreRawV2F32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, FemeRTv2f32 Value, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 8);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 8);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!((OkRaw || OkStructured) && Mask && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 8, 0)))
    return;
  unsigned char *Ptr = (unsigned char *)Desc.Data + ByteOffset;
  *(FemeRTv2f32Unaligned *)Ptr = (FemeRTv2f32Unaligned)Value;
}

FemeRTv3f32
femeCpuResourceLoadRawV3F32(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                            uint32_t DescriptorIndex, uint64_t ByteOffset,
                            _Bool Mask) asm("feme.cpu.resource.load.raw.v3f32");

__attribute__((always_inline)) FemeRTv3f32 femeCpuResourceLoadRawV3F32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 12);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 12);
  if (!((OkRaw || OkStructured) && Mask &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 12, 0)))
    return (FemeRTv3f32){0.0f, 0.0f, 0.0f};
  const unsigned char *Ptr = (const unsigned char *)Desc.Data + ByteOffset;
  return *(const FemeRTv3f32Unaligned *)Ptr;
}

void femeCpuResourceStoreRawV3F32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, FemeRTv3f32 Value,
    _Bool Mask) asm("feme.cpu.resource.store.raw.v3f32");

__attribute__((always_inline)) void femeCpuResourceStoreRawV3F32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, FemeRTv3f32 Value, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 12);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 12);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!((OkRaw || OkStructured) && Mask && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 12, 0)))
    return;
  unsigned char *Ptr = (unsigned char *)Desc.Data + ByteOffset;
  // A plain `*(FemeRTv3f32Unaligned *)Ptr = ...` store here gets widened by
  // the optimizer into a 16-byte `<4 x float>` store (observed at -O2):
  // Clang's ABI lowering already receives `Value` coerced into a `<4 x
  // i32>` register pair, and folds the coerced-to-`<3 x float>` conversion
  // back into a single over-wide store instead of one that writes exactly
  // the 12 bytes `femeRTCheckAccess` above actually bounds-checked -- an
  // out-of-bounds write past a buffer's last element. `__builtin_memcpy`
  // with the explicit literal `12` (not `sizeof(Value)`, which is 16:
  // Clang pads a `<3 x float>`'s storage size up to the next power of two)
  // keeps the copy to exactly those 12 bytes.
  __builtin_memcpy(Ptr, &Value, 12);
}

FemeRTv2i32
femeCpuResourceLoadRawV2I32(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                            uint32_t DescriptorIndex, uint64_t ByteOffset,
                            _Bool Mask) asm("feme.cpu.resource.load.raw.v2i32");

__attribute__((always_inline)) FemeRTv2i32 femeCpuResourceLoadRawV2I32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 8);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 8);
  if (!((OkRaw || OkStructured) && Mask &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 8, 0)))
    return (FemeRTv2i32){0, 0};
  const unsigned char *Ptr = (const unsigned char *)Desc.Data + ByteOffset;
  return *(const FemeRTv2i32Unaligned *)Ptr;
}

void femeCpuResourceStoreRawV2I32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, FemeRTv2i32 Value,
    _Bool Mask) asm("feme.cpu.resource.store.raw.v2i32");

__attribute__((always_inline)) void femeCpuResourceStoreRawV2I32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, FemeRTv2i32 Value, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 8);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 8);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!((OkRaw || OkStructured) && Mask && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 8, 0)))
    return;
  unsigned char *Ptr = (unsigned char *)Desc.Data + ByteOffset;
  *(FemeRTv2i32Unaligned *)Ptr = (FemeRTv2i32Unaligned)Value;
}

FemeRTv3i32
femeCpuResourceLoadRawV3I32(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                            uint32_t DescriptorIndex, uint64_t ByteOffset,
                            _Bool Mask) asm("feme.cpu.resource.load.raw.v3i32");

__attribute__((always_inline)) FemeRTv3i32 femeCpuResourceLoadRawV3I32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 12);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 12);
  if (!((OkRaw || OkStructured) && Mask &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 12, 0)))
    return (FemeRTv3i32){0, 0, 0};
  const unsigned char *Ptr = (const unsigned char *)Desc.Data + ByteOffset;
  return *(const FemeRTv3i32Unaligned *)Ptr;
}

void femeCpuResourceStoreRawV3I32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, FemeRTv3i32 Value,
    _Bool Mask) asm("feme.cpu.resource.store.raw.v3i32");

__attribute__((always_inline)) void femeCpuResourceStoreRawV3I32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, FemeRTv3i32 Value, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 12);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 12);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!((OkRaw || OkStructured) && Mask && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 12, 0)))
    return;
  unsigned char *Ptr = (unsigned char *)Desc.Data + ByteOffset;
  // See `femeCpuResourceStoreRawV3F32`'s comment: `__builtin_memcpy` with
  // the explicit literal `12` (not `sizeof(Value)`, which is 16) avoids the
  // same out-of-bounds store-widening risk for the integer `<3 x i32>`
  // overload.
  __builtin_memcpy(Ptr, &Value, 12);
}

FemeRTv4i32
femeCpuResourceLoadRawV4I32(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                            uint32_t DescriptorIndex, uint64_t ByteOffset,
                            _Bool Mask) asm("feme.cpu.resource.load.raw.v4i32");

__attribute__((always_inline)) FemeRTv4i32 femeCpuResourceLoadRawV4I32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 16);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 16);
  if (!((OkRaw || OkStructured) && Mask &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 16, 0)))
    return (FemeRTv4i32){0, 0, 0, 0};
  const unsigned char *Ptr = (const unsigned char *)Desc.Data + ByteOffset;
  return *(const FemeRTv4i32Unaligned *)Ptr;
}

void femeCpuResourceStoreRawV4I32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, FemeRTv4i32 Value,
    _Bool Mask) asm("feme.cpu.resource.store.raw.v4i32");

__attribute__((always_inline)) void femeCpuResourceStoreRawV4I32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, FemeRTv4i32 Value, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 16);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 16);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!((OkRaw || OkStructured) && Mask && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 16, 0)))
    return;
  unsigned char *Ptr = (unsigned char *)Desc.Data + ByteOffset;
  *(FemeRTv4i32Unaligned *)Ptr = (FemeRTv4i32Unaligned)Value;
}

// (Roadmap H124c) `feme.cpu.resource.load.raw.v2f16`/`.v3f16`/`.v4f16` and
// their `.store.raw.*` counterparts: the `half`-element (`_Float16`)
// vector siblings of `.v2f32`/`.v3f32`/`.v4f32` above, needed for an HLSL
// `half2`/`half3`/`half4` raw/structured-buffer load or store (e.g.
// `WaveOps/*.fp16.test`'s own input buffers) -- as with `.f16` above,
// `mangleResourceCallName` already mangled these generically, only the
// runtime definitions themselves were missing.
FemeRTv2f16
femeCpuResourceLoadRawV2F16(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                            uint32_t DescriptorIndex, uint64_t ByteOffset,
                            _Bool Mask) asm("feme.cpu.resource.load.raw.v2f16");

__attribute__((always_inline)) FemeRTv2f16 femeCpuResourceLoadRawV2F16(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 4);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 4);
  if (!((OkRaw || OkStructured) && Mask &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 4, 0)))
    return (FemeRTv2f16){0.0f, 0.0f};
  const unsigned char *Ptr = (const unsigned char *)Desc.Data + ByteOffset;
  return *(const FemeRTv2f16Unaligned *)Ptr;
}

void femeCpuResourceStoreRawV2F16(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, FemeRTv2f16 Value,
    _Bool Mask) asm("feme.cpu.resource.store.raw.v2f16");

__attribute__((always_inline)) void femeCpuResourceStoreRawV2F16(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, FemeRTv2f16 Value, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 4);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 4);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!((OkRaw || OkStructured) && Mask && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 4, 0)))
    return;
  unsigned char *Ptr = (unsigned char *)Desc.Data + ByteOffset;
  *(FemeRTv2f16Unaligned *)Ptr = (FemeRTv2f16Unaligned)Value;
}

FemeRTv3f16
femeCpuResourceLoadRawV3F16(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                            uint32_t DescriptorIndex, uint64_t ByteOffset,
                            _Bool Mask) asm("feme.cpu.resource.load.raw.v3f16");

__attribute__((always_inline)) FemeRTv3f16 femeCpuResourceLoadRawV3F16(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 6);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 6);
  if (!((OkRaw || OkStructured) && Mask &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 6, 0)))
    return (FemeRTv3f16){0.0f, 0.0f, 0.0f};
  const unsigned char *Ptr = (const unsigned char *)Desc.Data + ByteOffset;
  FemeRTv3f16 V;
  __builtin_memcpy(&V, Ptr, 6);
  return V;
}

void femeCpuResourceStoreRawV3F16(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, FemeRTv3f16 Value,
    _Bool Mask) asm("feme.cpu.resource.store.raw.v3f16");

__attribute__((always_inline)) void femeCpuResourceStoreRawV3F16(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, FemeRTv3f16 Value, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 6);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 6);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!((OkRaw || OkStructured) && Mask && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 6, 0)))
    return;
  unsigned char *Ptr = (unsigned char *)Desc.Data + ByteOffset;
  // See `femeCpuResourceStoreRawV3F32`'s comment: an explicit-size
  // `__builtin_memcpy` (not `sizeof(Value)`, which Clang may pad past 6
  // bytes) avoids the same out-of-bounds store-widening risk for this
  // odd-width `<3 x half>` overload.
  __builtin_memcpy(Ptr, &Value, 6);
}

FemeRTv4f16
femeCpuResourceLoadRawV4F16(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                            uint32_t DescriptorIndex, uint64_t ByteOffset,
                            _Bool Mask) asm("feme.cpu.resource.load.raw.v4f16");

__attribute__((always_inline)) FemeRTv4f16 femeCpuResourceLoadRawV4F16(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 8);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 8);
  if (!((OkRaw || OkStructured) && Mask &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 8, 0)))
    return (FemeRTv4f16){0.0f, 0.0f, 0.0f, 0.0f};
  const unsigned char *Ptr = (const unsigned char *)Desc.Data + ByteOffset;
  return *(const FemeRTv4f16Unaligned *)Ptr;
}

void femeCpuResourceStoreRawV4F16(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, FemeRTv4f16 Value,
    _Bool Mask) asm("feme.cpu.resource.store.raw.v4f16");

__attribute__((always_inline)) void femeCpuResourceStoreRawV4F16(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, FemeRTv4f16 Value, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 8);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 8);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!((OkRaw || OkStructured) && Mask && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 8, 0)))
    return;
  unsigned char *Ptr = (unsigned char *)Desc.Data + ByteOffset;
  *(FemeRTv4f16Unaligned *)Ptr = (FemeRTv4f16Unaligned)Value;
}

// (Roadmap H124c) `feme.cpu.resource.load.raw.v2i16`/`.v3i16`/`.v4i16` and
// their `.store.raw.*` counterparts: the `int16_t`/`uint16_t`-element
// vector siblings of `.v2f16`/`.v3f16`/`.v4f16` above, needed for an HLSL
// `int16_t2`/`int16_t3`/`int16_t4` (or `uint16_t`) raw/structured-buffer
// load or store (e.g. `WaveOps/*.int16.test`'s own input buffers).
FemeRTv2i16
femeCpuResourceLoadRawV2I16(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                            uint32_t DescriptorIndex, uint64_t ByteOffset,
                            _Bool Mask) asm("feme.cpu.resource.load.raw.v2i16");

__attribute__((always_inline)) FemeRTv2i16 femeCpuResourceLoadRawV2I16(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 4);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 4);
  if (!((OkRaw || OkStructured) && Mask &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 4, 0)))
    return (FemeRTv2i16){0, 0};
  const unsigned char *Ptr = (const unsigned char *)Desc.Data + ByteOffset;
  return *(const FemeRTv2i16Unaligned *)Ptr;
}

void femeCpuResourceStoreRawV2I16(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, FemeRTv2i16 Value,
    _Bool Mask) asm("feme.cpu.resource.store.raw.v2i16");

__attribute__((always_inline)) void femeCpuResourceStoreRawV2I16(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, FemeRTv2i16 Value, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 4);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 4);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!((OkRaw || OkStructured) && Mask && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 4, 0)))
    return;
  unsigned char *Ptr = (unsigned char *)Desc.Data + ByteOffset;
  *(FemeRTv2i16Unaligned *)Ptr = (FemeRTv2i16Unaligned)Value;
}

FemeRTv3i16
femeCpuResourceLoadRawV3I16(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                            uint32_t DescriptorIndex, uint64_t ByteOffset,
                            _Bool Mask) asm("feme.cpu.resource.load.raw.v3i16");

__attribute__((always_inline)) FemeRTv3i16 femeCpuResourceLoadRawV3I16(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 6);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 6);
  if (!((OkRaw || OkStructured) && Mask &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 6, 0)))
    return (FemeRTv3i16){0, 0, 0};
  const unsigned char *Ptr = (const unsigned char *)Desc.Data + ByteOffset;
  FemeRTv3i16 V;
  __builtin_memcpy(&V, Ptr, 6);
  return V;
}

void femeCpuResourceStoreRawV3I16(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, FemeRTv3i16 Value,
    _Bool Mask) asm("feme.cpu.resource.store.raw.v3i16");

__attribute__((always_inline)) void femeCpuResourceStoreRawV3I16(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, FemeRTv3i16 Value, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 6);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 6);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!((OkRaw || OkStructured) && Mask && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 6, 0)))
    return;
  unsigned char *Ptr = (unsigned char *)Desc.Data + ByteOffset;
  // See `femeCpuResourceStoreRawV3F32`'s comment: an explicit-size
  // `__builtin_memcpy` avoids the same out-of-bounds store-widening risk
  // for this odd-width `<3 x i16>` overload.
  __builtin_memcpy(Ptr, &Value, 6);
}

FemeRTv4i16
femeCpuResourceLoadRawV4I16(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                            uint32_t DescriptorIndex, uint64_t ByteOffset,
                            _Bool Mask) asm("feme.cpu.resource.load.raw.v4i16");

__attribute__((always_inline)) FemeRTv4i16 femeCpuResourceLoadRawV4I16(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 8);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 8);
  if (!((OkRaw || OkStructured) && Mask &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 8, 0)))
    return (FemeRTv4i16){0, 0, 0, 0};
  const unsigned char *Ptr = (const unsigned char *)Desc.Data + ByteOffset;
  return *(const FemeRTv4i16Unaligned *)Ptr;
}

void femeCpuResourceStoreRawV4I16(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, FemeRTv4i16 Value,
    _Bool Mask) asm("feme.cpu.resource.store.raw.v4i16");

__attribute__((always_inline)) void femeCpuResourceStoreRawV4I16(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, FemeRTv4i16 Value, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw = femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3,
                                  Desc.SizeInBytes, Desc.Flags, ByteOffset, 8);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, 8);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!((OkRaw || OkStructured) && Mask && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, 8, 0)))
    return;
  unsigned char *Ptr = (unsigned char *)Desc.Data + ByteOffset;
  *(FemeRTv4i16Unaligned *)Ptr = (FemeRTv4i16Unaligned)Value;
}

//--- Images and samplers (roadmap R30) ----------------------------------------

// Mirrors `feme::cpu::FemeImageSubresourceLayout` (RuntimeABI.h): { Offset,
// RowPitch, SlicePitch, SampleStride }.
typedef struct {
  uint64_t Offset;
  uint64_t RowPitch;
  uint64_t SlicePitch;
  uint64_t SampleStride;
} FemeRTImageSubresourceLayout;

// Mirrors `feme::cpu::FemeImageDescriptor` (RuntimeABI.h) field for field.
typedef struct {
  void *Data;
  uint64_t SizeInBytes;
  uint32_t Dimension;
  uint32_t Format;
  uint32_t Width;
  uint32_t Height;
  uint32_t Depth;
  uint32_t MipLevels;
  uint32_t ArrayLayers;
  uint32_t PlaneCount;
  uint32_t SampleCount;
  uint32_t Flags;
  const FemeRTImageSubresourceLayout *MipLayouts;
  uint32_t MipLayoutCount;
  // (Roadmap L125(d)) Packed per-output-channel component swizzle (one
  // byte per channel, mirroring `VK_COMPONENT_SWIZZLE_*`'s own numeric
  // ordering -- see `feme::cpu::ImageComponentSwizzle`'s own comment,
  // RuntimeABI.h): 0=Identity, 1=Zero, 2=One, 3=R, 4=G, 5=B, 6=A. Taken
  // from this struct's own former `Reserved[3]` headroom (now
  // `Reserved[2]`).
  uint32_t Swizzle;
  // (Roadmap L125(w)) Overrides the border-color component mask
  // `femeRTImageFormatComponentMask`/`femeRTImageFormatComponentMaskI32`
  // would otherwise derive from `Format` alone; `0` means "no override".
  // See RuntimeABI.h's own comment on this field for why a
  // block-compressed format's widened decode-target `Format` needs this.
  uint32_t BorderComponentMask;
  uint32_t FirstDepthSlice;
  const FemeRTResourceAccessGuard *AccessGuard;
  // The heap's `const FemeRTTileResidency *`. A loaded copy instead holds
  // the `.status` entry's `FemeRTResidencyCtx *`, or null for plain entries.
  const void *Residency;
} FemeRTImageDescriptor;

__attribute__((always_inline)) static const unsigned char *
femeRTReadImageTexel(const FemeRTImageDescriptor *Img, uint64_t Offset,
                     uint64_t Size, unsigned char Scratch[16]) {
  if (!(Img->Flags & 128u)) // FEME_IMAGE_READ_CALLBACK.
    return (const unsigned char *)Img->Data + Offset;
  const FemeRTImageReadAccessGuard *Guard =
      (const FemeRTImageReadAccessGuard *)Img->AccessGuard;
  int32_t Result = Guard->Read(Guard->Access.Context, Offset, Size, Scratch);
  if (!Result)
    return Scratch;
  Guard->Access.RecordFailure(Guard->Access.Context, Result);
  return (const unsigned char *)0;
}

__attribute__((always_inline)) static uint32_t
femeRTImageDepthCoordinate(const FemeRTImageDescriptor *Img, uint32_t Level,
                           int32_t Z) {
  uint32_t Depth = Img->Depth >> Level;
  if (!Depth)
    Depth = 1;
  if (Z < 0 || Img->FirstDepthSlice >= Depth ||
      (uint32_t)Z >= Depth - Img->FirstDepthSlice)
    return UINT32_MAX;
  return Img->FirstDepthSlice + (uint32_t)Z;
}

// Mirrors `feme::cpu::FemeSamplerDescriptor` (RuntimeABI.h) field for field.
typedef struct {
  uint32_t MinFilter;
  uint32_t MagFilter;
  uint32_t MipFilter;
  uint32_t AddressU;
  uint32_t AddressV;
  uint32_t AddressW;
  float LodBias;
  float MinLod;
  float MaxLod;
  uint32_t CompareFunc;
  float BorderColor[4];
  float MaxAnisotropy;
  uint32_t ReductionMode;
  uint32_t Flags;
  uint32_t Reserved[3];
} FemeRTSamplerDescriptor;

// Loads image descriptor `Index` of `Heap`/`HeapCount`, or an all-zero
// (`Data == NULL`) descriptor if `Index >= HeapCount` -- the same
// "unwritten descriptor reads as empty" rule `femeRTLoadDescriptor` applies
// to buffers (see "Bounds checking"), reusing `FemeImageDescriptor`'s own
// zero-is-empty convention (see RuntimeABI.h) rather than a separate
// `IndexOK` flag.
//
// The loaded copy's `Residency` is the caller's `FemeRTResidencyCtx` when it
// tracks residency and the heap entry has any, and null otherwise; plain
// entries therefore fold every residency check away.
__attribute__((always_inline)) static FemeRTImageDescriptor
femeRTLoadImageDescriptorImpl(const FemeRTImageDescriptor *Heap,
                              uint32_t HeapCount, uint32_t Index,
                              FemeRTResidencyCtx *Ctx) {
  if (Index >= HeapCount) {
    FemeRTImageDescriptor Empty;
    __builtin_memset(&Empty, 0, sizeof(Empty));
    return Empty;
  }
  FemeRTImageDescriptor Img = Heap[Index];
  if (Ctx && Img.Residency) {
    Ctx->Real = (const FemeRTTileResidency *)Img.Residency;
    Img.Residency = Ctx;
  } else {
    Img.Residency = 0;
  }
  return Img;
}

#define femeRTLoadImageDescriptor(Heap, HeapCount, Index)                      \
  femeRTLoadImageDescriptorImpl(Heap, HeapCount, Index, femeRTResidency)

// ANDs the residency of the tile holding texel `(X, Y, Z)` of view level
// `Level`, layer `Layer` into a `.status` entry's context. Like stock WARP, an
// out-of-range level, layer or axis coordinate checks index 0 instead.
__attribute__((always_inline)) static void
femeRTAccumulateResidency(const FemeRTImageDescriptor *Img, uint32_t Level,
                          uint32_t Layer, int32_t X, int32_t Y, int32_t Z) {
  if (!Img->Residency)
    return;
  FemeRTResidencyCtx *Ctx = (FemeRTResidencyCtx *)Img->Residency;
  if (Ctx->SkipTap || Ctx->SkipLevel)
    return;
  const FemeRTTileResidency *R = Ctx->Real;
  if (Level >= Img->MipLevels)
    Level = 0;
  if (Layer >= Img->ArrayLayers)
    Layer = 0;
  uint32_t Width = Img->Width >> Level, Height = Img->Height >> Level,
           Depth = Img->Depth >> Level;
  if (X < 0 || (uint32_t)X >= (Width ? Width : 1))
    X = 0;
  if (Y < 0 || (uint32_t)Y >= (Height ? Height : 1))
    Y = 0;
  if (Z < 0 || (uint32_t)Z >= (Depth ? Depth : 1))
    Z = 0;
  uint64_t Subresource =
      (uint64_t)(R->FirstLayer + Layer) * R->MipStride + R->FirstMip + Level;
  if (Subresource >= R->SubresourceCount || !R->TileWidth || !R->TileHeight ||
      !R->TileDepth) {
    Ctx->Status = 0;
    return;
  }
  const unsigned char *Entry =
      R->Subresources + Subresource * R->SubresourceStride;
  uint64_t FirstTile;
  uint32_t TilesX, TilesY;
  __builtin_memcpy(&FirstTile, Entry, sizeof(FirstTile));
  __builtin_memcpy(&TilesX, Entry + 8, sizeof(TilesX));
  __builtin_memcpy(&TilesY, Entry + 12, sizeof(TilesY));
  uint64_t Tile = FirstTile +
                  ((uint64_t)((uint32_t)Z / R->TileDepth) * TilesY +
                   (uint32_t)Y / R->TileHeight) *
                      TilesX +
                  (uint32_t)X / R->TileWidth;
  if (!femeRTTileMapped(R, Tile))
    Ctx->Status = 0;
}

// Stock WARP quantizes bilinear weights to 8 bits by truncation: the X1 (Y1)
// tap is part of the residency footprint only when its weight is at least
// 1/256. Count selects whether the following fetch counts.
__attribute__((always_inline)) static void
femeRTResidencyTap(const FemeRTImageDescriptor *Img, _Bool Count) {
  if (Img->Residency)
    ((FemeRTResidencyCtx *)Img->Residency)->SkipTap = !Count;
}

__attribute__((always_inline)) static _Bool femeRTResidencyWeight(float W) {
  return W * 256.0f >= 1.0f;
}

// Trilinear mip weights are rounded to the nearest 1/256 (ties to even): the
// lower level counts unless the weight rounds to 1, the upper unless it
// rounds to 0.
__attribute__((always_inline)) static void
femeRTResidencyLevel(const FemeRTImageDescriptor *Img, float Frac,
                     _Bool Upper) {
  if (!Img->Residency)
    return;
  float Q = __builtin_rintf(Frac * 256.0f);
  ((FemeRTResidencyCtx *)Img->Residency)->SkipLevel =
      Upper ? Q <= 0.0f : Q >= 256.0f;
}

// The buffer counterpart: an out-of-range offset checks the view's first
// tile, and only the access's first byte counts.
__attribute__((always_inline)) static uint32_t
femeRTBufferResidency(FemeRTLoaded Desc, uint64_t ByteOffset) {
  const FemeRTTileResidency *R = Desc.Residency;
  if (!R)
    return ~0u;
  if (ByteOffset >= Desc.SizeInBytes)
    ByteOffset = 0;
  return femeRTTileMapped(R, (R->FirstByte >> 16) + (ByteOffset >> 16)) ? ~0u
                                                                        : 0u;
}

// Loads sampler descriptor `Index` of `Heap`/`HeapCount`. Unlike an image
// descriptor, an out-of-range index yields the all-zero sampler
// (`Nearest`/`Repeat` filtering, no comparison or anisotropy) rather than an
// invalid one: a sampler owns no host storage, so its zero value is always
// a legal, if unhelpful, sampler (see RuntimeABI.h's
// `FemeSamplerDescriptor` comment).
__attribute__((always_inline)) static FemeRTSamplerDescriptor
femeRTLoadSamplerDescriptor(const FemeRTSamplerDescriptor *Heap,
                            uint32_t HeapCount, uint32_t Index) {
  if (Index >= HeapCount) {
    FemeRTSamplerDescriptor Default;
    __builtin_memset(&Default, 0, sizeof(Default));
    return Default;
  }
  return Heap[Index];
}

// (Roadmap L125(w)) `VkSamplerCreateInfo::unnormalizedCoordinates` makes
// the shader-supplied coordinate along one axis already a texel-space
// value in `[0, LevelExtent)` (level 0 only -- the Vulkan spec forbids
// mipmapping/anisotropy alongside this bit) rather than the usual
// normalized `[0, 1)` value every addressing-mode/filtering computation
// in this file (`femeRTSamplePoint2D` and friends) assumes. Converting
// once, here, back to the normalized convention -- rather than teaching
// every one of those downstream functions a second unit system -- means
// no other sampling code needs to change. `LevelExtent == 0` (an empty
// image) maps to `0.0f` rather than dividing by zero; the resulting
// out-of-range sample is no worse than what an empty image already
// produces via any other addressing path.
__attribute__((always_inline)) static float
femeRTUnnormalizeCoord(float Coord, uint32_t LevelExtent,
                       _Bool IsUnnormalized) {
  if (!IsUnnormalized)
    return Coord;
  return LevelExtent ? Coord / (float)LevelExtent : 0.0f;
}

// The byte size of one texel of `Format` (`feme::cpu::ResourceFormat`), or 0
// for a format this file does not (yet) decode -- see the file header
// comment's format-table scope note.
//
// Roadmap E25: broadened from the original three-format table
// (`R32G32B32A32_FLOAT`/`R8G8B8A8_UNORM`/`_UNORM_SRGB`) to every other
// non-integer, non-block-compressed, non-depth/stencil format
// `feme::cpu::ResourceFormat` lists.
//
// Roadmap E26: also covers the mandatory-sampled `_UINT`/`_SINT` formats
// (see the file header comment) -- one texel's *byte size* does not
// depend on whether the caller reads it back as `<4 x float>` or
// `<4 x i32>`, so this table is shared by both `femeRTUnpackImageTexel`
// and the new `femeRTUnpackImageTexelI32` below rather than duplicated.
__attribute__((always_inline)) static uint64_t
femeRTImageFormatElementSize(uint32_t Format) {
  switch (Format) {
  case 1:  // R32_FLOAT
  // (Roadmap H19a) `R32_UINT`/`R32_SINT`: mandatory for a storage image
  // (unlike a *sampled* one, so roadmap E26 above never needed them), one
  // 32-bit scalar each, matching `R32_FLOAT`'s own size.
  case 5:  // R32_UINT
  case 9:  // R32_SINT
    return 4;
  case 2:  // R32G32_FLOAT
  // (Roadmap H19n) `R32G32_UINT`/`R32G32_SINT`: the storage-mandatory
  // two-component partial siblings of `R32G32B32A32_{UINT,SINT}`, one
  // 32-bit scalar per lane, matching `R32G32_FLOAT`'s own size.
  case 6:  // R32G32_UINT
  case 10: // R32G32_SINT
    return 8;
  case 3:  // R32G32B32_FLOAT
  case 7:  // R32G32B32_UINT
  case 11: // R32G32B32_SINT
    return 12;
  case 4: // R32G32B32A32_FLOAT
  case 8: // R32G32B32A32_UINT
  case 12: // R32G32B32A32_SINT
    return 16;
  case 13: // R8G8B8A8_UNORM
  case 14: // R8G8B8A8_SNORM
  case 15: // R8G8B8A8_UINT
  case 16: // R8G8B8A8_SINT
  case 17: // R8G8B8A8_UNORM_SRGB
    return 4;
  case 18: // R16G16B16A16_FLOAT
  case 19: // R16G16B16A16_UNORM (roadmap H19h)
  case 20: // R16G16B16A16_SNORM (roadmap H19h)
  case 21: // R16G16B16A16_UINT
  case 22: // R16G16B16A16_SINT
    return 8;
  case 23: // R11G11B10_FLOAT (packed into a single 4-byte word)
  case 24: // R10G10B10A2_UNORM (packed into a single 4-byte word)
  case 25: // R10G10B10A2_UINT (packed into a single 4-byte word)
    return 4;
  case 26: // B8G8R8A8_UNORM
    return 4;
  case 27: // A8_UNORM
    return 1;
  case 28: // A1B5G5R5_UNORM (packed into a single 2-byte word)
    return 2;
  // (Roadmap H8e) `B4G4R4A4_UNORM`/`A1R5G5B5_UNORM`: two more of roadmap
  // H7r's own packed 16-bit formats, now also sampled (like
  // `A1B5G5R5_UNORM` above) rather than only `packClearColor`/
  // `unpackColor`-backed.
  case 79: // B4G4R4A4_UNORM (packed into a single 2-byte word)
    return 2;
  case 84: // A1R5G5B5_UNORM (packed into a single 2-byte word)
  case 29: // A4R4G4B4_UNORM (packed into a single 2-byte word)
  case 78: // R4G4B4A4_UNORM (packed into a single 2-byte word)
    return 2;
  // (Roadmap H8g) `R5G6B5_UNORM`/`B5G6R5_UNORM`: the last two of roadmap
  // H7r's own packed 16-bit formats without a real runtime sampling case,
  // a CTS-confirmed genuine `SAMPLED_IMAGE_BIT` gap (mirroring H8e's own
  // precedent for `B4G4R4A4_UNORM`/`A1R5G5B5_UNORM` above).
  case 80: // R5G6B5_UNORM (packed into a single 2-byte word)
    return 2;
  case 81: // B5G6R5_UNORM (packed into a single 2-byte word)
    return 2;
  // (Roadmap F8b) Single-component depth/stencil formats, as
  // `feme::vulkan::buildSubpassInputHeap` feeds them: a pure depth or
  // pure stencil attachment is one of these, never a combined format (see
  // `feme::graphics::DepthStencilAttachment`'s own comment).
  case 31: // D16_UNORM
    return 2;
  case 32: // D32_FLOAT
    return 4;
  // (Roadmap L308) `D24_UNORM_S8_UINT`/`D32_FLOAT_S8X24_UINT`: unlike the
  // "pure" depth/stencil formats above, a *combined* depth-stencil image
  // can also reach this table directly when sampled through a real
  // `VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER` bound to a depth-aspect
  // `VkImageView` (`CommandBuffer.cpp`'s `materializeImageDescriptor`
  // exposes the image's own combined `ResourceFormat` verbatim via
  // `View->format()` for this path, unlike `buildSubpassInputHeap`'s
  // already-pre-split pure per-aspect attachment views this function's
  // own comment above describes). The element size here must stay this
  // format's own real combined-texel byte stride (4 for `D24_UNORM_
  // S8_UINT`'s one shared word, 8 for `D32_FLOAT_S8X24_UINT`'s two
  // separate words -- see `packDepthClear`'s own comment, ImageFixture.cpp)
  // rather than the narrower pure-depth-format's, since `femeRTFetchTexel2D`
  // derives its X-axis texel stride from this same return value.
  case 33:  // D24_UNORM_S8_UINT
  case 133: // X8_D24_UNORM (roadmap ENV6(e)(1)): same 4-byte word.
    return 4;
  case 34: // D32_FLOAT_S8X24_UINT
    return 8;
  // Packed 4:2:2 pixel pairs: the size of the 4-byte block holding two
  // texels. `femeRTFetchTexel2D` halves X before stepping by it.
  case 136: // R8G8_B8G8_UNORM
  case 137: // G8R8_G8B8_UNORM
    return 4;
  case 35: // S8_UINT
    return 1;
  // (Roadmap H19j) `R8_{UNORM,SNORM,UINT,SINT}`: a single byte each.
  case 85: // R8_UNORM
  case 86: // R8_SNORM
  case 87: // R8_UINT
  case 88: // R8_SINT
    return 1;
  // (Roadmap H19n) `R8G8_{UNORM,SNORM,UINT,SINT}`: two bytes each.
  case 89: // R8G8_UNORM
  case 90: // R8G8_SNORM
  case 91: // R8G8_UINT
  case 92: // R8G8_SINT
    return 2;
  // (Roadmap H19n) `R16_{FLOAT,UNORM,SNORM,UINT,SINT}`: two bytes each.
  case 93: // R16_FLOAT
  case 94: // R16_UNORM
  case 95: // R16_SNORM
  case 96: // R16_UINT
  case 97: // R16_SINT
    return 2;
  // (Roadmap H19n) `R16G16_{FLOAT,UNORM,SNORM,UINT,SINT}`: four bytes
  // each.
  case 98:  // R16G16_FLOAT
  case 99:  // R16G16_UNORM
  case 100: // R16G16_SNORM
  case 101: // R16G16_UINT
  case 102: // R16G16_SINT
    return 4;
  // (Roadmap H19o) `R10G10B10A2_{SNORM,SINT}`: packed into the same
  // single 4-byte word as their unsigned siblings (cases 24/25 above).
  case 103: // R10G10B10A2_SNORM
  case 104: // R10G10B10A2_SINT
    return 4;
  // (Roadmap H8q) `E5B9G9R9_UFLOAT` (`VK_FORMAT_E5B9G9R9_UFLOAT_PACK32`):
  // a shared-exponent RGB9E5 value, also packed into a single 4-byte
  // word like `R11G11B10_FLOAT` (case 23) above.
  case 131: // E5B9G9R9_UFLOAT
    return 4;
  // (Roadmap H8r) `B8G8R8A8_UNORM_SRGB`: the sRGB sibling of
  // `B8G8R8A8_UNORM` (case 26) above, same 4-byte-per-texel layout.
  case 132: // B8G8R8A8_UNORM_SRGB
    return 4;
  default:
    return 0;
  }
}

// Decodes one sRGB-encoded component (`[0, 1]`) to linear light, the IEC
// 61966-2-1 piecewise transfer function "Texture layout and formats" calls
// for ("sRGB decode on sampling"). Alpha is never sRGB-encoded by
// convention, so callers apply this to color channels only.
__attribute__((always_inline)) static float femeRTSRGBToLinear(float C) {
  return C <= 0.04045f ? C / 12.92f
                       : __builtin_powf((C + 0.055f) / 1.055f, 2.4f);
}

// Converts one IEEE 754 binary16 ("half float") bit pattern to a `float`,
// by hand rather than via a hardware/`_Float16` conversion instruction --
// this file is compiled freestanding for whatever host runs the JIT/AOT
// backend (see the file header comment), so it cannot assume the target
// has (or that this build enables) F16C-style hardware half-float support.
// Handles zero, subnormal, normal, infinity and NaN inputs.
__attribute__((always_inline)) static float femeRTHalfToFloat(uint16_t H) {
  uint32_t Sign = (uint32_t)(H & 0x8000u) << 16;
  uint32_t Exp = (H >> 10) & 0x1Fu;
  uint32_t Mant = H & 0x3FFu;
  uint32_t Bits;
  if (Exp == 0) {
    if (Mant == 0) {
      Bits = Sign; // +/- zero.
    } else {
      // Subnormal half: normalize the mantissa into a normal float's
      // implicit-leading-1 form, adjusting the exponent for each shift.
      int32_t E = -1;
      uint32_t M = Mant;
      do {
        M <<= 1;
        ++E;
      } while (!(M & 0x400u));
      M &= 0x3FFu;
      Bits = Sign | ((uint32_t)(127 - 15 - E) << 23) | (M << 13);
    }
  } else if (Exp == 0x1Fu) {
    Bits = Sign | 0x7F800000u | (Mant << 13); // Infinity or NaN.
  } else {
    Bits = Sign | ((Exp - 15u + 127u) << 23) | (Mant << 13);
  }
  float F;
  __builtin_memcpy(&F, &Bits, sizeof(F));
  return F;
}

// Converts a `float` to an IEEE 754 binary16 ("half float") bit pattern,
// the inverse of `femeRTHalfToFloat` above -- written by hand for the same
// freestanding-build reason. Ties round to nearest-even; a magnitude too
// large for binary16 saturates to +/-infinity rather than wrapping, and a
// magnitude too small to represent even as a subnormal flushes to +/-zero
// (matching SPIR-V's own `OpFConvert`-to-half rounding behavior, the
// operation `imageStore` into an `R16G16B16A16_SFLOAT` storage image
// implicitly performs).
__attribute__((always_inline)) static uint16_t femeRTFloatToHalf(float F) {
  uint32_t Bits;
  __builtin_memcpy(&Bits, &F, sizeof(Bits));
  uint32_t Sign = (Bits >> 16) & 0x8000u;
  int32_t Exp = (int32_t)((Bits >> 23) & 0xFFu) - 127 + 15;
  uint32_t Mant = Bits & 0x7FFFFFu;
  if (((Bits >> 23) & 0xFFu) == 0xFFu) {
    // Infinity or NaN: preserve, collapsing any mantissa down to binary16's
    // own 10-bit field (keeping at least one set bit so a NaN stays a NaN).
    return (uint16_t)(Sign | 0x7C00u | (Mant ? (Mant >> 13) | 1u : 0u));
  }
  if (Exp >= 0x1F) {
    return (uint16_t)(Sign | 0x7C00u); // Overflow: saturate to infinity.
  }
  if (Exp <= 0) {
    if (Exp < -10) {
      return (uint16_t)Sign; // Underflow: flush to zero.
    }
    // Subnormal half: shift the implicit-leading-1 mantissa right by the
    // exponent's own shortfall, rounding the bits shifted out to nearest,
    // ties to even.
    Mant |= 0x800000u;
    uint32_t Shift = (uint32_t)(14 - Exp);
    uint32_t Half = Mant >> Shift;
    uint32_t Rem = Mant & ((1u << Shift) - 1u);
    uint32_t RoundBit = 1u << (Shift - 1);
    if (Rem > RoundBit || (Rem == RoundBit && (Half & 1u)))
      ++Half;
    return (uint16_t)(Sign | Half);
  }
  // Normal half: round the 23-bit mantissa down to 10 bits, ties to even.
  uint32_t Half = Mant >> 13;
  uint32_t Rem = Mant & 0x1FFFu;
  if (Rem > 0x1000u || (Rem == 0x1000u && (Half & 1u)))
    ++Half;
  if (Half & 0x400u) { // Mantissa rounded up into the exponent.
    Half = 0;
    ++Exp;
    if (Exp >= 0x1F)
      return (uint16_t)(Sign | 0x7C00u);
  }
  return (uint16_t)(Sign | ((uint32_t)Exp << 10) | Half);
}

// Cooperative matrix multiply-add (SPV_KHR_cooperative_matrix's
// `OpCooperativeMatrixMulAddKHR`, see "Cooperative matrices" in
// feme/docs/FeMeVulkanDesign.md). Every matrix is its whole subgroup's
// row-major `R x C` array, so this runs once per wave, not once per lane:
// `D = A * B + C` with `A` `M x K`, `B` `K x N`, `C`/`D` `M x N`.
//
// `TypeCodes` packs one 4-bit component-type code per matrix (A in bits
// 0-3, B 4-7, C 8-11, D 12-15): 0 f16, 1 f32, 2 f64, 3 bf16, 4 float8 E4M3,
// 5 float8 E5M2, 6 i8, 7 i16, 8 i32, 9 i64. `Flags` is SPIR-V's own
// Cooperative Matrix Operands mask (`0x1`-`0x8` A/B/C/Result signed,
// `0x10` saturating accumulation).
//
// Float products are rounded to `float` and summed in `k` order before `C`
// is added and the sum rounded (to nearest even) to D's type -- the
// reference order the Vulkan CTS checks against at its exact tolerance.
// Integer products and their sum wrap; with saturating accumulation, the
// exact `A * B + C` is clamped to the result type's range instead.

enum {
  FemeRTCMF16 = 0,
  FemeRTCMF32 = 1,
  FemeRTCMF64 = 2,
  FemeRTCMBF16 = 3,
  FemeRTCME4M3 = 4,
  FemeRTCME5M2 = 5,
  FemeRTCMI8 = 6,
  FemeRTCMI16 = 7,
  FemeRTCMI32 = 8,
  FemeRTCMI64 = 9,
};

// Decodes the float8 bit pattern `V` (E4M3 when `IsE4M3`, else E5M2) to the
// exactly equal `float`.
static float femeRTF8ToFloat(uint8_t V, _Bool IsE4M3) {
  uint32_t ExpBits = IsE4M3 ? 4 : 5, MantBits = IsE4M3 ? 3 : 2;
  int32_t Bias = IsE4M3 ? 7 : 15;
  uint32_t Sign = (uint32_t)(V >> 7) << 31;
  uint32_t Exp = (V >> MantBits) & ((1u << ExpBits) - 1);
  uint32_t Mant = V & ((1u << MantBits) - 1);
  uint32_t Bits;
  if (IsE4M3 && (V & 0x7Fu) == 0x7Fu) {
    Bits = Sign | 0x7FC00000u;
  } else if (!IsE4M3 && Exp == 31) {
    Bits = Sign | 0x7F800000u | (Mant << 21);
  } else if (Exp == 0) {
    // The smallest subnormal: 2^-9 for E4M3, 2^-16 for E5M2.
    float F = (float)Mant * (IsE4M3 ? 0x1p-9f : 0x1p-16f);
    __builtin_memcpy(&Bits, &F, sizeof(Bits));
    Bits |= Sign;
  } else {
    Bits =
        Sign | ((Exp + 127 - (uint32_t)Bias) << 23) | (Mant << (23 - MantBits));
  }
  float F;
  __builtin_memcpy(&F, &Bits, sizeof(F));
  return F;
}

// Rounds `F` to nearest even as float8 (E4M3 when `IsE4M3`, else E5M2). An
// out-of-range value becomes infinity (E5M2) or NaN (E4M3, which has no
// infinity), matching an unsaturated `OpFConvert`.
static uint8_t femeRTFloatToF8(float F, _Bool IsE4M3) {
  uint32_t MantBits = IsE4M3 ? 3 : 2;
  int32_t Bias = IsE4M3 ? 7 : 15;
  uint32_t MaxFinite = IsE4M3 ? 0x7Eu : 0x7Bu;
  uint32_t Bits;
  __builtin_memcpy(&Bits, &F, sizeof(Bits));
  uint8_t Sign = (uint8_t)((Bits >> 24) & 0x80u);
  uint32_t Abs = Bits & 0x7FFFFFFFu;
  if (Abs > 0x7F800000u)
    return (uint8_t)(Sign | (IsE4M3 ? 0x7Fu : 0x7Eu));
  float AbsF;
  __builtin_memcpy(&AbsF, &Abs, sizeof(AbsF));
  uint32_t Enc;
  if (AbsF < (IsE4M3 ? 0x1p-6f : 0x1p-14f)) {
    // Scale to units of the smallest subnormal (exact), then round to an
    // integer, to nearest even, by adding and subtracting 2^23. No libcall
    // (`ldexpf`/`roundevenf`) is involved.
    float Scaled = AbsF * (IsE4M3 ? 0x1p9f : 0x1p16f);
    Enc = (uint32_t)((Scaled + 0x1p23f) - 0x1p23f);
  } else {
    uint32_t Shift = 23 - MantBits;
    uint32_t R =
        (Abs + (1u << (Shift - 1)) - 1u + ((Abs >> Shift) & 1u)) >> Shift;
    Enc = R - ((uint32_t)(127 - Bias) << MantBits);
  }
  if (Enc > MaxFinite)
    Enc = IsE4M3 ? 0x7Fu : 0x7Cu;
  return (uint8_t)(Sign | Enc);
}

static float femeRTBF16ToFloat(uint16_t V) {
  uint32_t Bits = (uint32_t)V << 16;
  float F;
  __builtin_memcpy(&F, &Bits, sizeof(F));
  return F;
}

static uint16_t femeRTFloatToBF16(float F) {
  uint32_t Bits;
  __builtin_memcpy(&Bits, &F, sizeof(Bits));
  if ((Bits & 0x7FFFFFFFu) > 0x7F800000u)
    return (uint16_t)((Bits >> 16) | 0x40u);
  return (uint16_t)((Bits + 0x7FFFu + ((Bits >> 16) & 1u)) >> 16);
}

static uint32_t femeRTCMSize(uint32_t Code) {
  switch (Code) {
  case FemeRTCMF16:
  case FemeRTCMBF16:
  case FemeRTCMI16:
    return 2;
  case FemeRTCMF32:
  case FemeRTCMI32:
    return 4;
  case FemeRTCMF64:
  case FemeRTCMI64:
    return 8;
  default:
    return 1;
  }
}

static float femeRTCMLoadFloat(const void *P, uint32_t Code, uint32_t Index) {
  const unsigned char *B = (const unsigned char *)P;
  switch (Code) {
  case FemeRTCMF16: {
    uint16_t V;
    __builtin_memcpy(&V, B + Index * 2, 2);
    return femeRTHalfToFloat(V);
  }
  case FemeRTCMF32: {
    float V;
    __builtin_memcpy(&V, B + Index * 4, 4);
    return V;
  }
  case FemeRTCMF64: {
    double V;
    __builtin_memcpy(&V, B + Index * 8, 8);
    return (float)V;
  }
  case FemeRTCMBF16: {
    uint16_t V;
    __builtin_memcpy(&V, B + Index * 2, 2);
    return femeRTBF16ToFloat(V);
  }
  default:
    return femeRTF8ToFloat(B[Index], Code == FemeRTCME4M3);
  }
}

static void femeRTCMStoreFloat(void *P, uint32_t Code, uint32_t Index,
                               float F) {
  unsigned char *B = (unsigned char *)P;
  switch (Code) {
  case FemeRTCMF16: {
    uint16_t V = femeRTFloatToHalf(F);
    __builtin_memcpy(B + Index * 2, &V, 2);
    return;
  }
  case FemeRTCMF32:
    __builtin_memcpy(B + Index * 4, &F, 4);
    return;
  case FemeRTCMF64: {
    double V = F;
    __builtin_memcpy(B + Index * 8, &V, 8);
    return;
  }
  case FemeRTCMBF16: {
    uint16_t V = femeRTFloatToBF16(F);
    __builtin_memcpy(B + Index * 2, &V, 2);
    return;
  }
  default:
    B[Index] = femeRTFloatToF8(F, Code == FemeRTCME4M3);
    return;
  }
}

static int64_t femeRTCMLoadInt(const void *P, uint32_t Code, uint32_t Index,
                               _Bool Signed) {
  const unsigned char *B = (const unsigned char *)P;
  uint32_t Size = femeRTCMSize(Code);
  uint64_t V = 0;
  __builtin_memcpy(&V, B + Index * Size, Size);
  if (Signed && Size < 8) {
    uint64_t SignBit = 1ull << (Size * 8 - 1);
    V = (V ^ SignBit) - SignBit;
  }
  return (int64_t)V;
}

// Copies a whole cooperative matrix between `Packed`, its `Rows` x `Cols`
// elements of `ElemSize` bytes in row-major order, and memory at address
// `MemAddr` (an integer, see `widenCoopMatCall` in SIMDize.cpp), where
// element (r, c) is at `r * StrideBytes + c * ElemSize` (row-major) or
// `c * StrideBytes + r * ElemSize` (`ColMajor`). `ToMemory` selects the
// direction; nothing is copied unless `Active` (some invocation of the
// subgroup is executing the load or store). An element outside the
// `BoundSize` bytes at `BoundLo` is not stored, and loads as zero.
void femeRTCoopMatCopy(void *Packed, uint64_t MemAddr, int64_t StrideBytes,
                       uint64_t BoundLo, uint64_t BoundSize, uint32_t Rows,
                       uint32_t Cols, uint32_t ColMajor, uint32_t ElemSize,
                       uint32_t ToMemory,
                       uint32_t Active) asm("feme.cpu.rt.coopmat.copy");

__attribute__((noinline)) void
femeRTCoopMatCopy(void *Packed, uint64_t MemAddr, int64_t StrideBytes,
                  uint64_t BoundLo, uint64_t BoundSize, uint32_t Rows,
                  uint32_t Cols, uint32_t ColMajor, uint32_t ElemSize,
                  uint32_t ToMemory, uint32_t Active) {
  if (!Active)
    return;
  unsigned char *P = (unsigned char *)Packed;
  for (uint32_t R = 0; R != Rows; ++R)
    for (uint32_t C = 0; C != Cols; ++C) {
      int64_t Major = ColMajor ? C : R, Minor = ColMajor ? R : C;
      uint64_t Addr =
          MemAddr + (uint64_t)(Major * StrideBytes + Minor * (int64_t)ElemSize);
      unsigned char *E = (unsigned char *)(uintptr_t)Addr;
      unsigned char *Q = P + ((uint64_t)R * Cols + C) * ElemSize;
      if (BoundSize < ElemSize || Addr - BoundLo > BoundSize - ElemSize) {
        if (!ToMemory)
          __builtin_memset(Q, 0, ElemSize);
        continue;
      }
      unsigned char *Dst = ToMemory ? E : Q;
      const unsigned char *Src = ToMemory ? Q : E;
      switch (ElemSize) {
      case 1:
        *Dst = *Src;
        break;
      case 2:
        __builtin_memcpy(Dst, Src, 2);
        break;
      case 4:
        __builtin_memcpy(Dst, Src, 4);
        break;
      default:
        __builtin_memcpy(Dst, Src, 8);
        break;
      }
    }
}

void femeRTCoopMatMulAdd(void *D, const void *A, const void *B, const void *C,
                         uint32_t M, uint32_t N, uint32_t K, uint32_t TypeCodes,
                         uint32_t Flags) asm("feme.cpu.rt.coopmat.muladd");

__attribute__((noinline)) void
femeRTCoopMatMulAdd(void *D, const void *A, const void *B, const void *C,
                    uint32_t M, uint32_t N, uint32_t K, uint32_t TypeCodes,
                    uint32_t Flags) {
#pragma clang fp contract(off)
  uint32_t ACode = TypeCodes & 0xF, BCode = (TypeCodes >> 4) & 0xF;
  uint32_t CCode = (TypeCodes >> 8) & 0xF, DCode = (TypeCodes >> 12) & 0xF;
  if (ACode < FemeRTCMI8) {
    for (uint32_t I = 0; I != M; ++I)
      for (uint32_t J = 0; J != N; ++J) {
        float Sum = 0.0f;
        for (uint32_t Kk = 0; Kk != K; ++Kk) {
          float Prod = femeRTCMLoadFloat(A, ACode, I * K + Kk) *
                       femeRTCMLoadFloat(B, BCode, Kk * N + J);
          Sum += Prod;
        }
        Sum += femeRTCMLoadFloat(C, CCode, I * N + J);
        femeRTCMStoreFloat(D, DCode, I * N + J, Sum);
      }
    return;
  }
  _Bool ASigned = Flags & 0x1u, BSigned = Flags & 0x2u;
  _Bool CSigned = Flags & 0x4u, DSigned = Flags & 0x8u;
  _Bool Saturate = Flags & 0x10u;
  uint32_t DSize = femeRTCMSize(DCode);
  uint32_t DBits = DSize * 8;
  for (uint32_t I = 0; I != M; ++I)
    for (uint32_t J = 0; J != N; ++J) {
      uint64_t Sum = 0;
      for (uint32_t Kk = 0; Kk != K; ++Kk)
        Sum += (uint64_t)femeRTCMLoadInt(A, ACode, I * K + Kk, ASigned) *
               (uint64_t)femeRTCMLoadInt(B, BCode, Kk * N + J, BSigned);
      int64_t CV = femeRTCMLoadInt(C, CCode, I * N + J, CSigned);
      uint64_t Result;
      if (!Saturate || DBits == 64) {
        Result = Sum + (uint64_t)CV;
      } else if (DSigned) {
        uint64_t SignBit = 1ull << (DBits - 1);
        int64_t Max = (int64_t)(SignBit - 1), Min = -(int64_t)SignBit;
        int64_t R = (int64_t)Sum + CV;
        Result = (uint64_t)(R > Max ? Max : R < Min ? Min : R);
      } else {
        uint64_t Mask = (1ull << DBits) - 1;
        uint64_t R = Sum + (uint64_t)CV;
        Result = R > Mask ? Mask : R;
      }
      __builtin_memcpy((unsigned char *)D + (I * N + J) * DSize, &Result,
                       DSize);
    }
}

// Unpacks a `B8G8R8A8_UNORM` value (four normalized `[0, 255]` bytes,
// little-endian: B, G, R, A) into a `<4 x float>` in `[0.0, 1.0]` -- the
// same conversion as `femeRTUnpackR8G8B8A8Unorm`, just with the red and
// blue channels swapped in memory.
__attribute__((always_inline)) static FemeRTv4f32
femeRTUnpackB8G8R8A8Unorm(uint32_t Raw) {
  FemeRTv4f32 V = femeRTUnpackR8G8B8A8Unorm(Raw);
  float R = V[0];
  V[0] = V[2];
  V[2] = R;
  return V;
}

// Unpacks a `R10G10B10A2_UNORM` value (`VK_FORMAT_A2B10G10R10_UNORM_PACK32`:
// from the MSB down, 2 bits of A, 10 bits of B, 10 bits of G, 10 bits of R)
// into a `<4 x float>` in `[0.0, 1.0]`.
__attribute__((always_inline)) static FemeRTv4f32
femeRTUnpackR10G10B10A2Unorm(uint32_t Raw) {
  FemeRTv4f32 V;
  V[0] = (float)(Raw & 0x3FFu) / 1023.0f;
  V[1] = (float)((Raw >> 10) & 0x3FFu) / 1023.0f;
  V[2] = (float)((Raw >> 20) & 0x3FFu) / 1023.0f;
  V[3] = (float)((Raw >> 30) & 0x3u) / 3.0f;
  return V;
}

// (Roadmap H19n) The inverse of `femeRTUnpackR10G10B10A2Unorm` above:
// clamps each component to `[0.0, 1.0]`, scales R/G/B to `[0, 1023]` and A
// to `[0, 3]`, and packs the four rounded fields into one `uint32_t` in
// the same MSB-down `A2B10G10R10` bit layout the unpack side reads.
__attribute__((always_inline)) static uint32_t
femeRTPackR10G10B10A2Unorm(FemeRTv4f32 Value) {
  float C0 = __builtin_fminf(__builtin_fmaxf(Value[0], 0.0f), 1.0f);
  float C1 = __builtin_fminf(__builtin_fmaxf(Value[1], 0.0f), 1.0f);
  float C2 = __builtin_fminf(__builtin_fmaxf(Value[2], 0.0f), 1.0f);
  float C3 = __builtin_fminf(__builtin_fmaxf(Value[3], 0.0f), 1.0f);
  uint32_t I0 = (uint32_t)__builtin_roundf(C0 * 1023.0f);
  uint32_t I1 = (uint32_t)__builtin_roundf(C1 * 1023.0f);
  uint32_t I2 = (uint32_t)__builtin_roundf(C2 * 1023.0f);
  uint32_t I3 = (uint32_t)__builtin_roundf(C3 * 3.0f);
  return (I0 & 0x3FFu) | ((I1 & 0x3FFu) << 10) | ((I2 & 0x3FFu) << 20) |
         ((I3 & 0x3u) << 30);
}

// Unpacks a `R10G10B10A2_SNORM` value (`VK_FORMAT_A2B10G10R10_SNORM_PACK32`:
// same MSB-down `A2B10G10R10` bit layout as `R10G10B10A2_UNORM` above, but
// each field is a signed fixed-point value) into a `<4 x float>` in
// `[-1.0, 1.0]`, per the Vulkan spec's SNORM conversion (the same
// `max(c / (2^(bits-1) - 1), -1.0)` rule `femeRTUnpackR8G8B8A8Snorm` uses,
// just with 10-bit R/G/B fields (sign-extended from bit 9, scaled by 511)
// and a 2-bit A field (sign-extended from bit 1, scaled by 1)) -- roadmap
// H19o, the final mandatory `shaderStorageImageExtendedFormats` format.
__attribute__((always_inline)) static FemeRTv4f32
femeRTUnpackR10G10B10A2Snorm(uint32_t Raw) {
  // Sign-extend each 10-bit field by left-shifting its sign bit to bit 31
  // then arithmetic-shifting back down, the same trick used elsewhere in
  // this file for narrower-than-32-bit signed fields.
  int32_t R10 = ((int32_t)(Raw << 22)) >> 22;
  int32_t G10 = ((int32_t)(Raw << 12)) >> 22;
  int32_t B10 = ((int32_t)(Raw << 2)) >> 22;
  int32_t A2 = ((int32_t)Raw) >> 30;
  FemeRTv4f32 V;
  V[0] = __builtin_fmaxf((float)R10 / 511.0f, -1.0f);
  V[1] = __builtin_fmaxf((float)G10 / 511.0f, -1.0f);
  V[2] = __builtin_fmaxf((float)B10 / 511.0f, -1.0f);
  V[3] = __builtin_fmaxf((float)A2 / 1.0f, -1.0f);
  return V;
}

// (Roadmap H19o) The inverse of `femeRTUnpackR10G10B10A2Snorm` above:
// clamps each component to `[-1.0, 1.0]`, scales R/G/B to `[-511, 511]`
// and A to `[-1, 1]`, and packs the four rounded fields into one
// `uint32_t` in the same MSB-down `A2B10G10R10` bit layout the unpack
// side reads.
__attribute__((always_inline)) static uint32_t
femeRTPackR10G10B10A2Snorm(FemeRTv4f32 Value) {
  float C0 = __builtin_fminf(__builtin_fmaxf(Value[0], -1.0f), 1.0f);
  float C1 = __builtin_fminf(__builtin_fmaxf(Value[1], -1.0f), 1.0f);
  float C2 = __builtin_fminf(__builtin_fmaxf(Value[2], -1.0f), 1.0f);
  float C3 = __builtin_fminf(__builtin_fmaxf(Value[3], -1.0f), 1.0f);
  uint32_t I0 = (uint32_t)(int32_t)__builtin_roundf(C0 * 511.0f);
  uint32_t I1 = (uint32_t)(int32_t)__builtin_roundf(C1 * 511.0f);
  uint32_t I2 = (uint32_t)(int32_t)__builtin_roundf(C2 * 511.0f);
  uint32_t I3 = (uint32_t)(int32_t)__builtin_roundf(C3 * 1.0f);
  return (I0 & 0x3FFu) | ((I1 & 0x3FFu) << 10) | ((I2 & 0x3FFu) << 20) |
         ((I3 & 0x3u) << 30);
}

// Unpacks a `R11G11B10_FLOAT` value (`VK_FORMAT_B10G11R11_UFLOAT_PACK32`:
// from the LSB up, an unsigned 6-bit-mantissa/5-bit-exponent 11-bit float
// for R, another for G, then a 5-bit-mantissa/5-bit-exponent 10-bit float
// for B) into a `<4 x float>`, alpha always `1.0` (this format carries no
// alpha channel).
__attribute__((always_inline)) static FemeRTv4f32
femeRTUnpackR11G11B10Float(uint32_t Raw) {
  // An unsigned 5-bit-exponent minifloat with `MantBits` mantissa bits
  // shares binary16's exponent bias (15) and special-value encoding, so
  // `femeRTHalfToFloat` decodes it once its `5 + MantBits`-bit field (
  // exponent and mantissa together, packed contiguously from the LSB up)
  // is left-shifted by `10 - MantBits` -- placing the mantissa's top bits
  // at binary16's own mantissa field's own top bits (bits `10 - MantBits`
  // through 9) and the exponent right above it (bits 10 through 14),
  // exactly where binary16 expects it. (roadmap H18: this shift was
  // previously `11 - MantBits`, one bit too many -- pushing the exponent's
  // own top bit as high as binary16's *sign* bit and corrupting every
  // non-zero value; e.g. this format's own `1.0` decoded as `32768.0`.
  // Verified against the format's mantissa/exponent field widths this
  // function's own header comment already documented correctly -- only
  // the shift amount itself was wrong.)
  uint32_t R10 = ((Raw & 0x7FFu) << 4) & 0xFFFFu; // 6-bit mantissa -> 10.
  uint32_t G10 = (((Raw >> 11) & 0x7FFu) << 4) & 0xFFFFu;
  uint32_t B10 = (((Raw >> 22) & 0x3FFu) << 5) & 0xFFFFu; // 5-bit mantissa.
  FemeRTv4f32 V;
  V[0] = femeRTHalfToFloat((uint16_t)R10);
  V[1] = femeRTHalfToFloat((uint16_t)G10);
  V[2] = femeRTHalfToFloat((uint16_t)B10);
  V[3] = 1.0f;
  return V;
}

// (Roadmap L411b) Rounds a non-negative \p Value directly to an unsigned
// minifloat field with a 5-bit exponent (binary16's own bias, 15) and
// \p MantissaBits mantissa bits, in a single round-to-nearest-ties-to-
// even step from \p Value's own binary32 bits -- mirrors
// `ImageFixture.cpp`'s `packUnsignedMinifloat`.
//
// This replaces the previous two-step approach `femeRTPackR11G11B10Float`
// used (round to binary16 via `femeRTFloatToHalf`, then right-shift that
// *already-rounded* 10-bit mantissa down to this field's narrower one):
// rounding twice -- once to 10 mantissa bits, again to this field's 5 or
// 6 -- is a classic "double rounding" bug, and can disagree with a
// single correctly-rounded conversion in roughly 1.5-3% of inputs
// (verified with a standalone Python simulation against this project's
// own two-step code before writing this). dEQP-VK's reference renderer
// (`tcuFloat.hpp`'s `Float<..>` template) converts directly from `float`
// in one step, so `b10g11r11_ufloat_pack32`'s multi-pass dual-source-
// blend tests -- which round-trip every pixel through this pack on
// every blended draw via `Executor.cpp`'s `mergeColor` -- can compound a
// handful of these disagreements across four overlapping draws into a
// visible image-comparison Fail, even after the earlier L411 fix (which
// only fixed the *bias direction* of the second rounding step, not the
// double rounding itself).
__attribute__((always_inline)) static uint32_t
femeRTPackUnsignedMinifloat(float Value, uint32_t MantissaBits) {
  const int32_t ExpBits = 5;
  const int32_t Bias = 15;
  if (!(Value > 0.0f)) // Also catches NaN (propagates as 0, same as the
                       // existing `__builtin_fmaxf(X, 0.0f)` callers did).
    return 0u;

  uint32_t Bits;
  __builtin_memcpy(&Bits, &Value, sizeof(Bits));
  int32_t Exp32 = (int32_t)((Bits >> 23) & 0xFFu);
  if (Exp32 == 0xFF) // Infinity or NaN input.
    return ((1u << ExpBits) - 1u) << MantissaBits;
  int32_t Exp = Exp32 - 127;
  uint32_t Mantissa = Bits & 0x7FFFFFu;
  uint32_t Full = (1u << 23) | Mantissa; // 24-bit significand, implicit
                                         // leading 1 included.

  const int32_t EMin = 1 - Bias;
  const int32_t EMax = ((1 << ExpBits) - 2) - Bias;

  int32_t Shift = (Exp < EMin) ? (EMin - Exp) + (23 - (int32_t)MantissaBits)
                               : (23 - (int32_t)MantissaBits);
  if (Shift <= 0) // Overflow: Value's exponent is already far beyond what
                  // any double-rounding could have reached.
    return ((1u << ExpBits) - 1u) << MantissaBits;

  uint32_t Half = 1u << (Shift - 1);
  uint32_t Trunc = Full >> Shift;
  uint32_t Rem = Full & ((1u << Shift) - 1u);
  if (Rem > Half || (Rem == Half && (Trunc & 1u)))
    ++Trunc; // Round to nearest, ties to even.

  uint32_t ExpField, MantField;
  if (Exp < EMin) {
    ExpField = 0u;
    MantField = Trunc;
    if (MantField >= (1u << MantissaBits)) {
      // Rounded up into the smallest normal value.
      ExpField = 1u;
      MantField -= (1u << MantissaBits);
    }
  } else if (Trunc >= (1u << (MantissaBits + 1u))) {
    // Rounding carried past the (already-present) implicit leading 1.
    ExpField = (uint32_t)(Exp + Bias) + 1u;
    MantField = 0u;
  } else {
    ExpField = (uint32_t)(Exp + Bias);
    MantField = Trunc - (1u << MantissaBits);
  }
  if (ExpField > (uint32_t)(EMax + Bias))
    return ((1u << ExpBits) - 1u) << MantissaBits; // Overflow to infinity.
  return (ExpField << MantissaBits) | MantField;
}

// (Roadmap H19n) The inverse of `femeRTUnpackR11G11B10Float` above: clamps
// each of R/G/B to `[0.0, +inf)` (this format is unsigned, no sign bit),
// then rounds each directly to that field's own 6- or 5-bit mantissa via
// `femeRTPackUnsignedMinifloat` (Roadmap L411b), and packs the three
// fields LSB-up into one `uint32_t`.
__attribute__((always_inline)) static uint32_t
femeRTPackR11G11B10Float(FemeRTv4f32 Value) {
  float C0 = __builtin_fmaxf(Value[0], 0.0f);
  float C1 = __builtin_fmaxf(Value[1], 0.0f);
  float C2 = __builtin_fmaxf(Value[2], 0.0f);
  uint32_t R11 = femeRTPackUnsignedMinifloat(C0, 6u);
  uint32_t G11 = femeRTPackUnsignedMinifloat(C1, 6u);
  uint32_t B10 = femeRTPackUnsignedMinifloat(C2, 5u);
  return R11 | (G11 << 11) | (B10 << 22);
}

// (Roadmap H8q) Returns `2^Exp` as a `float`, built directly from its
// IEEE 754 bit pattern (an exponent field of `Exp + 127`, zero mantissa)
// rather than via `__builtin_powf` -- exact for every `Exp` this file's
// own `E5B9G9R9_UFLOAT` callers below pass it (that format's bounded
// exponent range keeps the result comfortably inside binary32's normal
// range), and cheaper.
__attribute__((always_inline)) static float femeRTExp2(int32_t Exp) {
  uint32_t Bits = (uint32_t)(Exp + 127) << 23;
  float F;
  __builtin_memcpy(&F, &Bits, sizeof(F));
  return F;
}

// (Roadmap H8q) Returns `floor(log2(X))` for a normalized, positive
// `float` `X` -- reads the IEEE 754 exponent field directly (valid since
// `1.0 <= mantissa < 2.0` for any normalized value, so the stored
// exponent field minus its 127 bias already equals the floor) rather
// than computing a real logarithm, matching the Khronos
// `EXT_texture_shared_exponent` spec's own reference "FloorLog2" helper's
// own bit-trick definition.
__attribute__((always_inline)) static int32_t femeRTFloorLog2(float X) {
  uint32_t Bits;
  __builtin_memcpy(&Bits, &X, sizeof(Bits));
  return (int32_t)((Bits >> 23) & 0xFFu) - 127;
}

// (Roadmap H8q) Unpacks an `E5B9G9R9_UFLOAT` value
// (`VK_FORMAT_E5B9G9R9_UFLOAT_PACK32`): from the LSB up, a 9-bit R
// mantissa, a 9-bit G mantissa, a 9-bit B mantissa, then a 5-bit shared
// exponent (bias 15) at the top -- each channel's real value is
// `mantissa * 2^(exponent - 15 - 9)`, per the Khronos
// `EXT_texture_shared_exponent` spec's own reference decode. Unlike
// `femeRTUnpackR11G11B10Float` above, all three channels share one
// exponent field rather than each carrying its own. Alpha is always
// `1.0` (this format carries no alpha channel).
__attribute__((always_inline)) static FemeRTv4f32
femeRTUnpackRGB9E5(uint32_t Raw) {
  uint32_t ExpBits = (Raw >> 27) & 0x1Fu;
  float Scale = femeRTExp2((int32_t)ExpBits - 15 - 9);
  FemeRTv4f32 V;
  V[0] = (float)(Raw & 0x1FFu) * Scale;
  V[1] = (float)((Raw >> 9) & 0x1FFu) * Scale;
  V[2] = (float)((Raw >> 18) & 0x1FFu) * Scale;
  V[3] = 1.0f;
  return V;
}

// (Roadmap H8q) The inverse of `femeRTUnpackRGB9E5` above: chooses the
// smallest shared exponent that can represent the single largest of
// R/G/B without mantissa overflow, then rounds each channel to that
// exponent's own 9-bit mantissa -- the real "range reduction" this
// format's shared exponent needs, unlike `femeRTPackR11G11B10Float`'s
// three independent per-channel exponents above. Mirrors the Khronos
// `EXT_texture_shared_exponent` spec's own reference `FloatsToRGB9E5`
// algorithm (clamp to `[0, MAX_RGB9E5]`, choose `exp_shared = max(-bias -
// 1, FloorLog2(maxrgb)) + 1 + bias`, round each channel to that
// exponent's own mantissa, then bump the exponent once more and re-round
// if rounding overflowed the 9-bit mantissa).
__attribute__((always_inline)) static uint32_t
femeRTPackRGB9E5(FemeRTv4f32 Value) {
  const int32_t Bias = 15;
  const int32_t MantissaBits = 9;
  const int32_t MaxExp = 31; // 5-bit field, max biased exponent.
  const float MaxValue = (511.0f / 512.0f) * femeRTExp2(MaxExp - Bias);
  float R = __builtin_fminf(__builtin_fmaxf(Value[0], 0.0f), MaxValue);
  float G = __builtin_fminf(__builtin_fmaxf(Value[1], 0.0f), MaxValue);
  float B = __builtin_fminf(__builtin_fmaxf(Value[2], 0.0f), MaxValue);
  float MaxRGB = __builtin_fmaxf(__builtin_fmaxf(R, G), B);
  int32_t ExpShared;
  if (MaxRGB <= 0.0f) {
    ExpShared = 0;
  } else {
    int32_t Floor = femeRTFloorLog2(MaxRGB);
    if (Floor < -Bias - 1)
      Floor = -Bias - 1;
    ExpShared = Floor + 1 + Bias;
    if (ExpShared > MaxExp)
      ExpShared = MaxExp;
  }
  float Denom = femeRTExp2(ExpShared - Bias - MantissaBits);
  uint32_t Rm = (uint32_t)__builtin_roundf(R / Denom);
  uint32_t Gm = (uint32_t)__builtin_roundf(G / Denom);
  uint32_t Bm = (uint32_t)__builtin_roundf(B / Denom);
  uint32_t MaxM = Rm > Gm ? Rm : Gm;
  MaxM = MaxM > Bm ? MaxM : Bm;
  if (MaxM > 511u && ExpShared < MaxExp) {
    // Rounding pushed the mantissa one bit too wide for this exponent --
    // bump the shared exponent once more and re-round every channel, per
    // the reference algorithm's own overflow handling.
    ++ExpShared;
    Denom = femeRTExp2(ExpShared - Bias - MantissaBits);
    Rm = (uint32_t)__builtin_roundf(R / Denom);
    Gm = (uint32_t)__builtin_roundf(G / Denom);
    Bm = (uint32_t)__builtin_roundf(B / Denom);
  }
  if (Rm > 511u)
    Rm = 511u;
  if (Gm > 511u)
    Gm = 511u;
  if (Bm > 511u)
    Bm = 511u;
  return (Rm & 0x1FFu) | ((Gm & 0x1FFu) << 9) | ((Bm & 0x1FFu) << 18) |
         ((uint32_t)ExpShared << 27);
}

// Unpacks an `A8_UNORM` value (a single normalized `[0, 255]` alpha byte,
// no color channels at all) into a `<4 x float>`, color channels `0.0`.
__attribute__((always_inline)) static FemeRTv4f32
femeRTUnpackA8Unorm(uint8_t Raw) {
  FemeRTv4f32 V = {0.0f, 0.0f, 0.0f, (float)Raw / 255.0f};
  return V;
}

// Unpacks an `A1B5G5R5_UNORM` value
// (`VK_FORMAT_A1B5G5R5_UNORM_PACK16`: from the MSB down, 1 bit of A, 5
// bits of B, 5 bits of G, 5 bits of R) into a `<4 x float>` in
// `[0.0, 1.0]`.
__attribute__((always_inline)) static FemeRTv4f32
femeRTUnpackA1B5G5R5Unorm(uint16_t Raw) {
  FemeRTv4f32 V;
  V[0] = (float)(Raw & 0x1Fu) / 31.0f;
  V[1] = (float)((Raw >> 5) & 0x1Fu) / 31.0f;
  V[2] = (float)((Raw >> 10) & 0x1Fu) / 31.0f;
  V[3] = (float)((Raw >> 15) & 0x1u);
  return V;
}

// (Roadmap H8e) Unpacks a `B4G4R4A4_UNORM` value
// (`VK_FORMAT_B4G4R4A4_UNORM_PACK16`: from the MSB down, 4 bits of B, 4
// bits of G, 4 bits of R, 4 bits of A) into a `<4 x float>` in
// `[0.0, 1.0]`.
__attribute__((always_inline)) static FemeRTv4f32
femeRTUnpackB4G4R4A4Unorm(uint16_t Raw) {
  FemeRTv4f32 V;
  V[3] = (float)(Raw & 0xFu) / 15.0f;
  V[0] = (float)((Raw >> 4) & 0xFu) / 15.0f;
  V[1] = (float)((Raw >> 8) & 0xFu) / 15.0f;
  V[2] = (float)((Raw >> 12) & 0xFu) / 15.0f;
  return V;
}

// Unpacks an `A4R4G4B4_UNORM` (`VK_FORMAT_A4R4G4B4_UNORM_PACK16`, DXGI's
// `B4G4R4A4_UNORM`) or `R4G4B4A4_UNORM`
// (`VK_FORMAT_R4G4B4A4_UNORM_PACK16`, DXGI's `A4B4G4R4_UNORM`) value whose
// R, G, B and A fields start at the given bit offsets.
__attribute__((always_inline)) static FemeRTv4f32
femeRTUnpack4444Unorm(uint16_t Raw, unsigned RShift, unsigned GShift,
                      unsigned BShift, unsigned AShift) {
  FemeRTv4f32 V;
  V[0] = (float)((Raw >> RShift) & 0xFu) / 15.0f;
  V[1] = (float)((Raw >> GShift) & 0xFu) / 15.0f;
  V[2] = (float)((Raw >> BShift) & 0xFu) / 15.0f;
  V[3] = (float)((Raw >> AShift) & 0xFu) / 15.0f;
  return V;
}

// Clamps \p Value to `[0.0, 1.0]` (NaN becomes `0.0`) and rounds it onto an
// unsigned-normalized field whose largest code is \p Max.
__attribute__((always_inline)) static uint32_t femeRTPackUnormField(float Value,
                                                                    float Max) {
  float C = __builtin_fminf(__builtin_fmaxf(Value, 0.0f), 1.0f);
  return (uint32_t)__builtin_roundf(C * Max);
}

// (Roadmap H8e) Unpacks an `A1R5G5B5_UNORM` value
// (`VK_FORMAT_A1R5G5B5_UNORM_PACK16`: from the MSB down, 1 bit of A, 5
// bits of R, 5 bits of G, 5 bits of B) into a `<4 x float>` in
// `[0.0, 1.0]`.
__attribute__((always_inline)) static FemeRTv4f32
femeRTUnpackA1R5G5B5Unorm(uint16_t Raw) {
  FemeRTv4f32 V;
  V[2] = (float)(Raw & 0x1Fu) / 31.0f;
  V[1] = (float)((Raw >> 5) & 0x1Fu) / 31.0f;
  V[0] = (float)((Raw >> 10) & 0x1Fu) / 31.0f;
  V[3] = (float)((Raw >> 15) & 0x1u);
  return V;
}

// (Roadmap H8g) Unpacks an `R5G6B5_UNORM`/`B5G6R5_UNORM` value
// (`VK_FORMAT_R5G6B5_UNORM_PACK16`/`VK_FORMAT_B5G6R5_UNORM_PACK16`: from
// the MSB down, 5 bits of the first channel, 6 bits of G, 5 bits of the
// third channel, no alpha) into a `<4 x float>` in `[0.0, 1.0]`, alpha
// padding an implicit, unwritable `1.0` (this pair has no alpha channel
// at all, unlike every other packed 16-bit format above). `FirstIsRed`
// selects which channel order (`R5G6B5` vs `B5G6R5`) to decode into.
__attribute__((always_inline)) static FemeRTv4f32
femeRTUnpackR5G6B5Unorm(uint16_t Raw, int FirstIsRed) {
  FemeRTv4f32 V;
  float First = (float)((Raw >> 11) & 0x1Fu) / 31.0f;
  float G = (float)((Raw >> 5) & 0x3Fu) / 63.0f;
  float Third = (float)(Raw & 0x1Fu) / 31.0f;
  V[0] = FirstIsRed ? First : Third;
  V[1] = G;
  V[2] = FirstIsRed ? Third : First;
  V[3] = 1.0f;
  return V;
}

// Unpacks one texel of `Format` at `Ptr` into a linear-light `<4 x float>`,
// or all-zero for a format `femeRTImageFormatElementSize` doesn't know
// (guarded by that function's 0 return at every call site below, so this
// default is unreachable in practice, but kept total rather than partial).
//
// Roadmap E25: extended alongside `femeRTImageFormatElementSize` above --
// see that function's comment for the scope this row does (and does not)
// cover. A format with fewer than four logical components (`R32_FLOAT`,
// `R32G32_FLOAT`, `R32G32B32_FLOAT`) pads the missing components the same
// way SPIR-V's own `OpImageFetch`/`OpImageSampleImplicitLod` do for a
// partial-component image format: an unread color channel reads `0.0`, an
// unread alpha channel reads `1.0`.
__attribute__((noinline)) static FemeRTv4f32
femeRTUnpackImageTexel(uint32_t Format, const unsigned char *Ptr) {
  FemeRTv4f32 Zero = {0.0f, 0.0f, 0.0f, 0.0f};
  switch (Format) {
  case 1: { // R32_FLOAT
    float R;
    __builtin_memcpy(&R, Ptr, sizeof(R));
    FemeRTv4f32 V = {R, 0.0f, 0.0f, 1.0f};
    return V;
  }
  case 2: { // R32G32_FLOAT
    float RG[2];
    __builtin_memcpy(RG, Ptr, sizeof(RG));
    FemeRTv4f32 V = {RG[0], RG[1], 0.0f, 1.0f};
    return V;
  }
  case 3: { // R32G32B32_FLOAT
    float RGB[3];
    __builtin_memcpy(RGB, Ptr, sizeof(RGB));
    FemeRTv4f32 V = {RGB[0], RGB[1], RGB[2], 1.0f};
    return V;
  }
  case 4: { // R32G32B32A32_FLOAT: identity format, no conversion.
    return (FemeRTv4f32) * (const FemeRTv4f32Unaligned *)Ptr;
  }
  case 13: { // R8G8B8A8_UNORM
    uint32_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    return femeRTUnpackR8G8B8A8Unorm(Raw);
  }
  case 14: { // R8G8B8A8_SNORM
    uint32_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    return femeRTUnpackR8G8B8A8Snorm(Raw);
  }
  case 17: { // R8G8B8A8_UNORM_SRGB
    uint32_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    FemeRTv4f32 V = femeRTUnpackR8G8B8A8Unorm(Raw);
    V[0] = femeRTSRGBToLinear(V[0]);
    V[1] = femeRTSRGBToLinear(V[1]);
    V[2] = femeRTSRGBToLinear(V[2]);
    return V;
  }
  case 18: { // R16G16B16A16_FLOAT
    uint16_t Raw[4];
    __builtin_memcpy(Raw, Ptr, sizeof(Raw));
    FemeRTv4f32 V = {femeRTHalfToFloat(Raw[0]), femeRTHalfToFloat(Raw[1]),
                     femeRTHalfToFloat(Raw[2]), femeRTHalfToFloat(Raw[3])};
    return V;
  }
  case 19: { // R16G16B16A16_UNORM (roadmap H19h)
    uint16_t Raw[4];
    __builtin_memcpy(Raw, Ptr, sizeof(Raw));
    return femeRTUnpackR16G16B16A16Unorm(Raw);
  }
  case 20: { // R16G16B16A16_SNORM (roadmap H19h)
    uint16_t Raw[4];
    __builtin_memcpy(Raw, Ptr, sizeof(Raw));
    return femeRTUnpackR16G16B16A16Snorm(Raw);
  }
  case 23: { // R11G11B10_FLOAT
    uint32_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    return femeRTUnpackR11G11B10Float(Raw);
  }
  case 131: { // E5B9G9R9_UFLOAT (roadmap H8q)
    uint32_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    return femeRTUnpackRGB9E5(Raw);
  }
  case 24: { // R10G10B10A2_UNORM
    uint32_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    return femeRTUnpackR10G10B10A2Unorm(Raw);
  }
  case 103: { // R10G10B10A2_SNORM (roadmap H19o)
    uint32_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    return femeRTUnpackR10G10B10A2Snorm(Raw);
  }
  case 26: { // B8G8R8A8_UNORM
    uint32_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    return femeRTUnpackB8G8R8A8Unorm(Raw);
  }
  case 132: { // B8G8R8A8_UNORM_SRGB (roadmap H8r)
    uint32_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    FemeRTv4f32 V = femeRTUnpackB8G8R8A8Unorm(Raw);
    V[0] = femeRTSRGBToLinear(V[0]);
    V[1] = femeRTSRGBToLinear(V[1]);
    V[2] = femeRTSRGBToLinear(V[2]);
    return V;
  }
  case 27: { // A8_UNORM
    return femeRTUnpackA8Unorm(*Ptr);
  }
  case 28: { // A1B5G5R5_UNORM
    uint16_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    return femeRTUnpackA1B5G5R5Unorm(Raw);
  }
  case 79: { // B4G4R4A4_UNORM (roadmap H8e)
    uint16_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    return femeRTUnpackB4G4R4A4Unorm(Raw);
  }
  case 84: { // A1R5G5B5_UNORM (roadmap H8e)
    uint16_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    return femeRTUnpackA1R5G5B5Unorm(Raw);
  }
  case 29: { // A4R4G4B4_UNORM
    uint16_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    return femeRTUnpack4444Unorm(Raw, 8, 4, 0, 12);
  }
  case 78: { // R4G4B4A4_UNORM
    uint16_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    return femeRTUnpack4444Unorm(Raw, 12, 8, 4, 0);
  }
  case 80: { // R5G6B5_UNORM (roadmap H8g)
    uint16_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    return femeRTUnpackR5G6B5Unorm(Raw, /*FirstIsRed=*/1);
  }
  case 81: { // B5G6R5_UNORM (roadmap H8g)
    uint16_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    return femeRTUnpackR5G6B5Unorm(Raw, /*FirstIsRed=*/0);
  }
  case 31: { // D16_UNORM (roadmap F8b)
    uint16_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    FemeRTv4f32 V = {(float)Raw / 65535.0f, 0.0f, 0.0f, 1.0f};
    return V;
  }
  case 32: { // D32_FLOAT (roadmap F8b): the identity case, like R32_FLOAT.
    float F;
    __builtin_memcpy(&F, Ptr, sizeof(F));
    FemeRTv4f32 V = {F, 0.0f, 0.0f, 1.0f};
    return V;
  }
  // (Roadmap L308) A combined depth-stencil image sampled through its
  // depth aspect (see `femeRTImageFormatElementSize`'s own comment above
  // for why this format can reach here at all): decode only the depth
  // component, same bit layout `Executor.cpp`'s `readDepth`/
  // `packDepthClear` (ImageFixture.cpp) already use for this format's
  // depth half, never the stencil half -- there is no way for this
  // unpack path alone to know whether the view that produced this
  // descriptor named `VK_IMAGE_ASPECT_DEPTH_BIT` or `_STENCIL_BIT` (see
  // this row's roadmap entry), so a stencil-aspect sample of a combined
  // format is a known, separate, not-yet-handled case.
  case 133: // X8_D24_UNORM (roadmap ENV6(e)(1)): high byte unused.
  case 33: { // D24_UNORM_S8_UINT: low 24 bits are depth, high byte stencil.
    uint32_t Word;
    __builtin_memcpy(&Word, Ptr, sizeof(Word));
    FemeRTv4f32 V = {(float)(Word & 0x00FFFFFFu) / 16777215.0f, 0.0f, 0.0f,
                     1.0f};
    return V;
  }
  case 34: { // D32_FLOAT_S8X24_UINT: depth is the first separate 4-byte word.
    float F;
    __builtin_memcpy(&F, Ptr, sizeof(F));
    FemeRTv4f32 V = {F, 0.0f, 0.0f, 1.0f};
    return V;
  }
  case 35: { // S8_UINT (roadmap F8b)
    FemeRTv4f32 V = {(float)*Ptr / 255.0f, 0.0f, 0.0f, 1.0f};
    return V;
  }
  case 85: // R8_UNORM (roadmap H19j)
    return femeRTUnpackR8Unorm(*Ptr);
  case 86: // R8_SNORM (roadmap H19j)
    return femeRTUnpackR8Snorm(*Ptr);
  case 89: { // R8G8_UNORM (roadmap H19n)
    uint16_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    return femeRTUnpackR8G8Unorm(Raw);
  }
  case 90: { // R8G8_SNORM (roadmap H19n)
    uint16_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    return femeRTUnpackR8G8Snorm(Raw);
  }
  case 93: { // R16_FLOAT (roadmap H19n)
    uint16_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    FemeRTv4f32 V = {femeRTHalfToFloat(Raw), 0.0f, 0.0f, 1.0f};
    return V;
  }
  case 94: { // R16_UNORM (roadmap H19n)
    uint16_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    return femeRTUnpackR16Unorm(Raw);
  }
  case 95: { // R16_SNORM (roadmap H19n)
    uint16_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    return femeRTUnpackR16Snorm(Raw);
  }
  case 98: { // R16G16_FLOAT (roadmap H19n)
    uint16_t Raw[2];
    __builtin_memcpy(Raw, Ptr, sizeof(Raw));
    FemeRTv4f32 V = {femeRTHalfToFloat(Raw[0]), femeRTHalfToFloat(Raw[1]),
                     0.0f, 1.0f};
    return V;
  }
  case 99: { // R16G16_UNORM (roadmap H19n)
    uint16_t Raw[2];
    __builtin_memcpy(Raw, Ptr, sizeof(Raw));
    return femeRTUnpackR16G16Unorm(Raw);
  }
  case 100: { // R16G16_SNORM (roadmap H19n)
    uint16_t Raw[2];
    __builtin_memcpy(Raw, Ptr, sizeof(Raw));
    return femeRTUnpackR16G16Snorm(Raw);
  }
  default:
    return Zero;
  }
}

// Unpacks a `R16G16B16A16_UINT` value (four unsigned 16-bit words,
// little-endian) into a `<4 x i32>` by zero-extending each word.
__attribute__((always_inline)) static FemeRTv4i32
femeRTUnpackR16G16B16A16Uint(const uint16_t Raw[4]) {
  FemeRTv4i32 V;
  V[0] = (int32_t)Raw[0];
  V[1] = (int32_t)Raw[1];
  V[2] = (int32_t)Raw[2];
  V[3] = (int32_t)Raw[3];
  return V;
}

// Unpacks a `R16G16B16A16_SINT` value (four signed 16-bit words,
// little-endian) into a `<4 x i32>` by sign-extending each word.
__attribute__((always_inline)) static FemeRTv4i32
femeRTUnpackR16G16B16A16Sint(const uint16_t Raw[4]) {
  FemeRTv4i32 V;
  V[0] = (int32_t)(int16_t)Raw[0];
  V[1] = (int32_t)(int16_t)Raw[1];
  V[2] = (int32_t)(int16_t)Raw[2];
  V[3] = (int32_t)(int16_t)Raw[3];
  return V;
}

// Unpacks a `R10G10B10A2_UINT` value
// (`VK_FORMAT_A2B10G10R10_UINT_PACK32`: from the MSB down, 2 bits of A, 10
// bits of B, 10 bits of G, 10 bits of R) into a `<4 x i32>` by
// zero-extending each field -- the integer counterpart of
// `femeRTUnpackR10G10B10A2Unorm`, with no `[0, 1]` normalization.
__attribute__((always_inline)) static FemeRTv4i32
femeRTUnpackR10G10B10A2Uint(uint32_t Raw) {
  FemeRTv4i32 V;
  V[0] = (int32_t)(Raw & 0x3FFu);
  V[1] = (int32_t)((Raw >> 10) & 0x3FFu);
  V[2] = (int32_t)((Raw >> 20) & 0x3FFu);
  V[3] = (int32_t)((Raw >> 30) & 0x3u);
  return V;
}

// (Roadmap H19n) The inverse of `femeRTUnpackR10G10B10A2Uint` above:
// truncates R/G/B down to 10 bits and A down to 2 bits, packing the four
// fields into one `uint32_t` in the same MSB-down `A2B10G10R10` bit
// layout the unpack side reads.
__attribute__((always_inline)) static uint32_t
femeRTPackR10G10B10A2Uint(FemeRTv4i32 Texel) {
  uint32_t I0 = (uint32_t)Texel[0];
  uint32_t I1 = (uint32_t)Texel[1];
  uint32_t I2 = (uint32_t)Texel[2];
  uint32_t I3 = (uint32_t)Texel[3];
  return (I0 & 0x3FFu) | ((I1 & 0x3FFu) << 10) | ((I2 & 0x3FFu) << 20) |
         ((I3 & 0x3u) << 30);
}

// Unpacks a `R10G10B10A2_SINT` value
// (`VK_FORMAT_A2B10G10R10_SINT_PACK32`: same MSB-down `A2B10G10R10` bit
// layout as `R10G10B10A2_UINT` above, but each field is a signed integer)
// into a `<4 x i32>` by sign-extending each field -- roadmap H19o. Unlike
// `femeRTPackR10G10B10A2Uint`'s pack side below (shared as-is by both
// formats, since truncating a two's-complement value to N bits produces
// the same bit pattern regardless of signedness), the *unpack* side does
// need its own signed variant here: zero-extending a field whose top bit
// is set would silently produce the wrong (positive rather than
// negative) value, exactly the same `_UINT`/`_SINT` asymmetry
// `femeRTUnpackR8G8B8A8Uint`/`Sint` already show above (sign-extend using
// the same left-shift/arithmetic-right-shift technique
// `femeRTUnpackR10G10B10A2Snorm` uses, just without that function's own
// `[-1.0, 1.0]` float scaling).
__attribute__((always_inline)) static FemeRTv4i32
femeRTUnpackR10G10B10A2Sint(uint32_t Raw) {
  FemeRTv4i32 V;
  V[0] = ((int32_t)(Raw << 22)) >> 22;
  V[1] = ((int32_t)(Raw << 12)) >> 22;
  V[2] = ((int32_t)(Raw << 2)) >> 22;
  V[3] = ((int32_t)Raw) >> 30;
  return V;
}

// The inverse of `femeRTUnpackR10G10B10A2Sint`: truncating a two's-
// complement value to its field width produces the same bit pattern
// `femeRTPackR10G10B10A2Uint` already computes, so this shares that
// implementation exactly -- kept as a separate, identically named-per-
// format entry point for symmetry with the unpack side above, where the
// sign extension does differ (mirroring `femeRTPackR8G8B8A8Sint`'s own
// wrapper-around-`Uint` precedent).
__attribute__((always_inline)) static uint32_t
femeRTPackR10G10B10A2Sint(FemeRTv4i32 Texel) {
  return femeRTPackR10G10B10A2Uint(Texel);
}

// Unpacks one texel of `Format` at `Ptr` into a `<4 x i32>`, or all-zero
// for a format this table doesn't know (guarded by
// `femeRTImageFormatElementSize`'s own 0 return at every call site, so this
// default is unreachable in practice, but kept total rather than partial).
//
// Roadmap E26: the integer counterpart of `femeRTUnpackImageTexel` above,
// covering exactly the mandatory-sampled `_UINT`/`_SINT` formats -- see the
// file header comment's scope note for why this list is narrower than
// `femeRTUnpackImageTexel`'s own. `R32G32B32A32_UINT`/`_SINT` need no
// scalar conversion: the four 32-bit lanes are reinterpreted directly, the
// same identity-format shortcut `femeCpuResourceLoadTypedV4I32` already
// takes for the typed-buffer view.
__attribute__((noinline)) static FemeRTv4i32
femeRTUnpackImageTexelI32(uint32_t Format, const unsigned char *Ptr) {
  FemeRTv4i32 Zero = {0, 0, 0, 0};
  switch (Format) {
  case 8:  // R32G32B32A32_UINT
  case 12: // R32G32B32A32_SINT: identity format, no conversion.
    return (FemeRTv4i32) * (const FemeRTv4i32Unaligned *)Ptr;
  // (Roadmap H19a) `R32_UINT`/`R32_SINT`: a single 32-bit scalar,
  // reinterpreted directly like `R32G32B32A32_{UINT,SINT}` above; the
  // unread G/B components pad `0`, alpha pads `1`, matching
  // `femeRTUnpackImageTexel`'s own partial-component convention
  // (`R32_FLOAT` et al.).
  case 5:  // R32_UINT
  case 9: { // R32_SINT
    int32_t R;
    __builtin_memcpy(&R, Ptr, sizeof(R));
    FemeRTv4i32 V = {R, 0, 0, 1};
    return V;
  }
  // (Roadmap H19n) `R32G32_UINT`/`R32G32_SINT`: the two-component
  // identity siblings of `R32_{UINT,SINT}` above; the unread B component
  // pads `0`, alpha pads `1`, matching `femeRTUnpackImageTexel`'s own
  // partial-component convention (`R32G32_FLOAT` et al.).
  case 6:  // R32G32_UINT
  case 10: { // R32G32_SINT
    int32_t RG[2];
    __builtin_memcpy(RG, Ptr, sizeof(RG));
    FemeRTv4i32 V = {RG[0], RG[1], 0, 1};
    return V;
  }
  case 7:    // R32G32B32_UINT
  case 11: { // R32G32B32_SINT
    int32_t RGB[3];
    __builtin_memcpy(RGB, Ptr, sizeof(RGB));
    return (FemeRTv4i32){RGB[0], RGB[1], RGB[2], 1};
  }
  case 15: { // R8G8B8A8_UINT
    uint32_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    return femeRTUnpackR8G8B8A8Uint(Raw);
  }
  case 16: { // R8G8B8A8_SINT
    uint32_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    return femeRTUnpackR8G8B8A8Sint(Raw);
  }
  case 21: { // R16G16B16A16_UINT
    uint16_t Raw[4];
    __builtin_memcpy(Raw, Ptr, sizeof(Raw));
    return femeRTUnpackR16G16B16A16Uint(Raw);
  }
  case 22: { // R16G16B16A16_SINT
    uint16_t Raw[4];
    __builtin_memcpy(Raw, Ptr, sizeof(Raw));
    return femeRTUnpackR16G16B16A16Sint(Raw);
  }
  case 25: { // R10G10B10A2_UINT
    uint32_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    return femeRTUnpackR10G10B10A2Uint(Raw);
  }
  case 104: { // R10G10B10A2_SINT (roadmap H19o): unlike the pack side
              // below, the unpack side needs real sign-extension, not a
              // reuse of `R10G10B10A2_UINT`'s own zero-extending unpack
              // (see `femeRTUnpackR10G10B10A2Sint`'s own comment for why).
    uint32_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    return femeRTUnpackR10G10B10A2Sint(Raw);
  }
  case 87: // R8_UINT (roadmap H19j)
    return femeRTUnpackR8Uint(*Ptr);
  case 88: // R8_SINT (roadmap H19j)
    return femeRTUnpackR8Sint(*Ptr);
  case 91: { // R8G8_UINT (roadmap H19n)
    uint16_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    return femeRTUnpackR8G8Uint(Raw);
  }
  case 92: { // R8G8_SINT (roadmap H19n)
    uint16_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    return femeRTUnpackR8G8Sint(Raw);
  }
  case 96: { // R16_UINT (roadmap H19n)
    uint16_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    return femeRTUnpackR16Uint(Raw);
  }
  case 97: { // R16_SINT (roadmap H19n)
    uint16_t Raw;
    __builtin_memcpy(&Raw, Ptr, sizeof(Raw));
    return femeRTUnpackR16Sint(Raw);
  }
  case 101: { // R16G16_UINT (roadmap H19n)
    uint16_t Raw[2];
    __builtin_memcpy(Raw, Ptr, sizeof(Raw));
    return femeRTUnpackR16G16Uint(Raw);
  }
  case 102: { // R16G16_SINT (roadmap H19n)
    uint16_t Raw[2];
    __builtin_memcpy(Raw, Ptr, sizeof(Raw));
    return femeRTUnpackR16G16Sint(Raw);
  }
  // (Roadmap L330) `S8_UINT`/`D24_UNORM_S8_UINT`/`D32_FLOAT_S8X24_UINT`:
  // unlike `femeRTUnpackImageTexel` above, whose combined-format cases
  // always mean "the depth aspect, read as float" (a depth-stencil
  // image's depth aspect is the only one Vulkan ever lets a shader read
  // through a float-typed `subpassInput`/sampler), an *integer*-typed
  // read (`usubpassInput`/`isubpassInput`, or an integer-format combined
  // sampler) of one of these three formats can only ever mean "the
  // stencil aspect, read as uint" -- a depth aspect is never bound to an
  // integer-typed descriptor, so there is no aspect ambiguity here the
  // way there is on the float side. Byte layout matches `ImageFixture.
  // cpp`'s own `unpackStencil`: `S8_UINT`'s single byte directly;
  // `D24_UNORM_S8_UINT`'s shared 4-byte word's high byte; `D32_FLOAT_
  // S8X24_UINT`'s *second* 4-byte word's low byte (its first word is the
  // depth aspect's own float, never read here).
  case 35: // S8_UINT
    return (FemeRTv4i32){*Ptr, 0, 0, 1};
  case 33: { // D24_UNORM_S8_UINT: stencil is the shared word's high byte.
    uint32_t Word;
    __builtin_memcpy(&Word, Ptr, sizeof(Word));
    return (FemeRTv4i32){(int32_t)(Word >> 24), 0, 0, 1};
  }
  case 34: { // D32_FLOAT_S8X24_UINT: stencil is the second word's low byte.
    uint32_t Word;
    __builtin_memcpy(&Word, Ptr + 4, sizeof(Word));
    return (FemeRTv4i32){(int32_t)(Word & 0xFFu), 0, 0, 1};
  }
  default:
    return Zero;
  }
}

// Packs \p Texel back into `Format`'s own bytes at \p Ptr -- the write-side
// mirror of `femeRTUnpackImageTexel` above, for `feme.cpu.image.store.2d.
// v4f32` (roadmap H19a, widened by H19f/H19h). Originally scoped to
// exactly the two float-channel formats the Vulkan spec's own mandatory
// storage-image format floor requires: `R32_FLOAT` and
// `R32G32B32A32_FLOAT`, both the identity case (no scalar conversion).
// Roadmap H19f added `R16G16B16A16_FLOAT`, encoding each lane with
// `femeRTFloatToHalf`; roadmap H19h adds `R16G16B16A16_UNORM`/`_SNORM`,
// quantizing each lane with `femeRTPackR16G16B16A16Unorm`/`Snorm` -- still
// only a step towards the full `shaderStorageImageExtendedFormats` list
// (see that roadmap row and `Format.cpp`'s own updated scope comment for
// what remains). A write through any other format -- reachable only if a
// future row widens `Format.cpp`'s own `VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT`
// gate beyond this floor without widening this switch to match -- is
// silently dropped, mirroring `femeRTUnpackImageTexel`'s own "all-zero for
// an unmodeled format" default rather than trapping.
__attribute__((always_inline)) static void
femeRTPackImageTexel(uint32_t Format, unsigned char *Ptr, FemeRTv4f32 Texel) {
  switch (Format) {
  case 1: { // R32_FLOAT: only the first component is stored.
    float R = Texel[0];
    __builtin_memcpy(Ptr, &R, sizeof(R));
    return;
  }
  case 4: // R32G32B32A32_FLOAT: identity format, no conversion.
    *(FemeRTv4f32Unaligned *)Ptr = (FemeRTv4f32Unaligned)Texel;
    return;
  case 2: { // R32G32_FLOAT (roadmap H8d): the two-component identity
            // sibling of `R32G32B32A32_FLOAT` above, only the first two
            // components are stored -- newly needed so a
            // `VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT` texel-buffer
            // write through this format (Format.cpp's
            // `isStorageTexelBufferFormatSupported`) is real, not
            // silently dropped.
    float RG[2] = {Texel[0], Texel[1]};
    __builtin_memcpy(Ptr, RG, sizeof(RG));
    return;
  }
  case 18: { // R16G16B16A16_FLOAT (roadmap H19f).
    uint16_t Raw[4] = {femeRTFloatToHalf(Texel[0]), femeRTFloatToHalf(Texel[1]),
                       femeRTFloatToHalf(Texel[2]), femeRTFloatToHalf(Texel[3])};
    __builtin_memcpy(Ptr, Raw, sizeof(Raw));
    return;
  }
  case 19: { // R16G16B16A16_UNORM (roadmap H19h).
    uint16_t Raw[4];
    femeRTPackR16G16B16A16Unorm(Texel, Raw);
    __builtin_memcpy(Ptr, Raw, sizeof(Raw));
    return;
  }
  case 20: { // R16G16B16A16_SNORM (roadmap H19h).
    uint16_t Raw[4];
    femeRTPackR16G16B16A16Snorm(Texel, Raw);
    __builtin_memcpy(Ptr, Raw, sizeof(Raw));
    return;
  }
  case 85: // R8_UNORM (roadmap H19j).
    *Ptr = femeRTPackR8Unorm(Texel);
    return;
  case 86: // R8_SNORM (roadmap H19j).
    *Ptr = femeRTPackR8Snorm(Texel);
    return;
  case 89: { // R8G8_UNORM (roadmap H19n).
    uint16_t Raw = femeRTPackR8G8Unorm(Texel);
    __builtin_memcpy(Ptr, &Raw, sizeof(Raw));
    return;
  }
  case 90: { // R8G8_SNORM (roadmap H19n).
    uint16_t Raw = femeRTPackR8G8Snorm(Texel);
    __builtin_memcpy(Ptr, &Raw, sizeof(Raw));
    return;
  }
  case 93: { // R16_FLOAT (roadmap H19n).
    uint16_t Raw = femeRTFloatToHalf(Texel[0]);
    __builtin_memcpy(Ptr, &Raw, sizeof(Raw));
    return;
  }
  case 94: { // R16_UNORM (roadmap H19n).
    uint16_t Raw = femeRTPackR16Unorm(Texel);
    __builtin_memcpy(Ptr, &Raw, sizeof(Raw));
    return;
  }
  case 95: { // R16_SNORM (roadmap H19n).
    uint16_t Raw = femeRTPackR16Snorm(Texel);
    __builtin_memcpy(Ptr, &Raw, sizeof(Raw));
    return;
  }
  case 98: { // R16G16_FLOAT (roadmap H19n).
    uint16_t Raw[2] = {femeRTFloatToHalf(Texel[0]), femeRTFloatToHalf(Texel[1])};
    __builtin_memcpy(Ptr, Raw, sizeof(Raw));
    return;
  }
  case 99: { // R16G16_UNORM (roadmap H19n).
    uint16_t Raw[2];
    femeRTPackR16G16Unorm(Texel, Raw);
    __builtin_memcpy(Ptr, Raw, sizeof(Raw));
    return;
  }
  case 100: { // R16G16_SNORM (roadmap H19n).
    uint16_t Raw[2];
    femeRTPackR16G16Snorm(Texel, Raw);
    __builtin_memcpy(Ptr, Raw, sizeof(Raw));
    return;
  }
  case 23: { // R11G11B10_FLOAT (roadmap H19n, packed into one 4-byte word).
    uint32_t Raw = femeRTPackR11G11B10Float(Texel);
    __builtin_memcpy(Ptr, &Raw, sizeof(Raw));
    return;
  }
  case 131: { // E5B9G9R9_UFLOAT (roadmap H8q, packed into one 4-byte word).
    uint32_t Raw = femeRTPackRGB9E5(Texel);
    __builtin_memcpy(Ptr, &Raw, sizeof(Raw));
    return;
  }
  case 24: { // R10G10B10A2_UNORM (roadmap H19n, packed into one 4-byte
             // word).
    uint32_t Raw = femeRTPackR10G10B10A2Unorm(Texel);
    __builtin_memcpy(Ptr, &Raw, sizeof(Raw));
    return;
  }
  case 103: { // R10G10B10A2_SNORM (roadmap H19o, packed into one 4-byte
              // word).
    uint32_t Raw = femeRTPackR10G10B10A2Snorm(Texel);
    __builtin_memcpy(Ptr, &Raw, sizeof(Raw));
    return;
  }
  case 14: { // R8G8B8A8_SNORM (roadmap H19n): a real mandatory
             // `shaderStorageImageExtendedFormats` entry, not just
             // covered by this project's own texel-buffer conversion
             // path -- reuses `femeRTPackR8G8B8A8Snorm` (already defined
             // for that other path).
    uint32_t Raw = femeRTPackR8G8B8A8Snorm(Texel);
    __builtin_memcpy(Ptr, &Raw, sizeof(Raw));
    return;
  }
  case 13: { // R8G8B8A8_UNORM (roadmap H8d): needed so
             // `femeCpuResourceStoreTypedV4F32`'s new generic-table
             // dispatch keeps writing this format identically to its old
             // hard-coded special case -- reuses `femeRTPackR8G8B8A8Unorm`
             // (already defined for the texel-buffer path).
    uint32_t Raw = femeRTPackR8G8B8A8Unorm(Texel);
    __builtin_memcpy(Ptr, &Raw, sizeof(Raw));
    return;
  }
  case 26: { // B8G8R8A8_UNORM
    FemeRTv4f32 Swapped = {Texel[2], Texel[1], Texel[0], Texel[3]};
    uint32_t Raw = femeRTPackR8G8B8A8Unorm(Swapped);
    __builtin_memcpy(Ptr, &Raw, sizeof(Raw));
    return;
  }
  case 27: // A8_UNORM
    *Ptr = (unsigned char)femeRTPackUnormField(Texel[3], 255.0f);
    return;
  case 29: { // A4R4G4B4_UNORM
    uint16_t Raw = (uint16_t)((femeRTPackUnormField(Texel[0], 15.0f) << 8) |
                              (femeRTPackUnormField(Texel[1], 15.0f) << 4) |
                              femeRTPackUnormField(Texel[2], 15.0f) |
                              (femeRTPackUnormField(Texel[3], 15.0f) << 12));
    __builtin_memcpy(Ptr, &Raw, sizeof(Raw));
    return;
  }
  case 78: { // R4G4B4A4_UNORM
    uint16_t Raw = (uint16_t)((femeRTPackUnormField(Texel[0], 15.0f) << 12) |
                              (femeRTPackUnormField(Texel[1], 15.0f) << 8) |
                              (femeRTPackUnormField(Texel[2], 15.0f) << 4) |
                              femeRTPackUnormField(Texel[3], 15.0f));
    __builtin_memcpy(Ptr, &Raw, sizeof(Raw));
    return;
  }
  case 80: { // R5G6B5_UNORM
    uint16_t Raw = (uint16_t)((femeRTPackUnormField(Texel[0], 31.0f) << 11) |
                              (femeRTPackUnormField(Texel[1], 63.0f) << 5) |
                              femeRTPackUnormField(Texel[2], 31.0f));
    __builtin_memcpy(Ptr, &Raw, sizeof(Raw));
    return;
  }
  case 84: { // A1R5G5B5_UNORM
    uint16_t Raw = (uint16_t)((femeRTPackUnormField(Texel[0], 31.0f) << 10) |
                              (femeRTPackUnormField(Texel[1], 31.0f) << 5) |
                              femeRTPackUnormField(Texel[2], 31.0f) |
                              (femeRTPackUnormField(Texel[3], 1.0f) << 15));
    __builtin_memcpy(Ptr, &Raw, sizeof(Raw));
    return;
  }
  default:
    return;
  }
}

// The integer counterpart of `femeRTPackImageTexel` above, originally
// covering the mandatory storage-image format floor's two integer-channel
// formats, `R32_UINT`/`R32_SINT` and `R32G32B32A32_UINT`/`_SINT` -- both
// identity formats (a signed/unsigned 32-bit scalar's bit pattern is
// stored as-is either way), mirroring `femeRTUnpackImageTexelI32`'s own
// read-side treatment of the same four formats. Roadmap H19f adds
// `R16G16B16A16_UINT`/`_SINT`, truncating each 32-bit lane down to its
// own 16-bit word (matching SPIR-V's own `OpUConvert`/`OpSConvert`-to-i16
// truncation an `imageStore` into this format implicitly performs).
__attribute__((always_inline)) static void
femeRTPackImageTexelI32(uint32_t Format, unsigned char *Ptr,
                        FemeRTv4i32 Texel) {
  switch (Format) {
  case 5:  // R32_UINT
  case 9: { // R32_SINT: only the first component is stored.
    int32_t R = Texel[0];
    __builtin_memcpy(Ptr, &R, sizeof(R));
    return;
  }
  // (Roadmap H19n) `R32G32_UINT`/`R32G32_SINT`: the two-component
  // identity siblings of `R32_{UINT,SINT}` above; only the first two
  // components are stored.
  case 6:  // R32G32_UINT
  case 10: { // R32G32_SINT
    int32_t RG[2] = {Texel[0], Texel[1]};
    __builtin_memcpy(Ptr, RG, sizeof(RG));
    return;
  }
  case 8:  // R32G32B32A32_UINT
  case 12: // R32G32B32A32_SINT: identity format, no conversion.
    *(FemeRTv4i32Unaligned *)Ptr = (FemeRTv4i32Unaligned)Texel;
    return;
  case 21: // R16G16B16A16_UINT
  case 22: { // R16G16B16A16_SINT (roadmap H19f): truncate to 16 bits.
    uint16_t Raw[4] = {(uint16_t)Texel[0], (uint16_t)Texel[1],
                       (uint16_t)Texel[2], (uint16_t)Texel[3]};
    __builtin_memcpy(Ptr, Raw, sizeof(Raw));
    return;
  }
  case 87: // R8_UINT (roadmap H19j).
    *Ptr = femeRTPackR8Uint(Texel);
    return;
  case 88: // R8_SINT (roadmap H19j).
    *Ptr = femeRTPackR8Sint(Texel);
    return;
  case 91: { // R8G8_UINT (roadmap H19n).
    uint16_t Raw = femeRTPackR8G8Uint(Texel);
    __builtin_memcpy(Ptr, &Raw, sizeof(Raw));
    return;
  }
  case 92: { // R8G8_SINT (roadmap H19n).
    uint16_t Raw = femeRTPackR8G8Sint(Texel);
    __builtin_memcpy(Ptr, &Raw, sizeof(Raw));
    return;
  }
  case 96: { // R16_UINT (roadmap H19n).
    uint16_t Raw = femeRTPackR16Uint(Texel);
    __builtin_memcpy(Ptr, &Raw, sizeof(Raw));
    return;
  }
  case 97: { // R16_SINT (roadmap H19n).
    uint16_t Raw = femeRTPackR16Sint(Texel);
    __builtin_memcpy(Ptr, &Raw, sizeof(Raw));
    return;
  }
  case 101: { // R16G16_UINT (roadmap H19n).
    uint16_t Raw[2];
    femeRTPackR16G16Uint(Texel, Raw);
    __builtin_memcpy(Ptr, Raw, sizeof(Raw));
    return;
  }
  case 102: { // R16G16_SINT (roadmap H19n).
    uint16_t Raw[2];
    femeRTPackR16G16Sint(Texel, Raw);
    __builtin_memcpy(Ptr, Raw, sizeof(Raw));
    return;
  }
  case 25: { // R10G10B10A2_UINT (roadmap H19n, packed into one 4-byte
             // word).
    uint32_t Raw = femeRTPackR10G10B10A2Uint(Texel);
    __builtin_memcpy(Ptr, &Raw, sizeof(Raw));
    return;
  }
  case 104: { // R10G10B10A2_SINT (roadmap H19o): pack truncates to the
              // same bit pattern regardless of signedness, so this uses
              // `femeRTPackR10G10B10A2Sint` (itself a thin wrapper
              // around `Uint`'s implementation) -- see
              // `femeRTUnpackR10G10B10A2Sint`'s own comment for why the
              // *unpack* side above does need a real, separate helper.
    uint32_t Raw = femeRTPackR10G10B10A2Sint(Texel);
    __builtin_memcpy(Ptr, &Raw, sizeof(Raw));
    return;
  }
  case 16: { // R8G8B8A8_SINT (roadmap H19n): a real mandatory
             // `shaderStorageImageExtendedFormats` entry; reuses
             // `femeRTPackR8G8B8A8Sint` (already defined for the
             // texel-buffer conversion path).
    uint32_t Raw = femeRTPackR8G8B8A8Sint(Texel);
    __builtin_memcpy(Ptr, &Raw, sizeof(Raw));
    return;
  }
  case 15: { // R8G8B8A8_UINT (roadmap H8d): needed so
             // `femeCpuResourceStoreTypedV4I32`'s new generic-table
             // dispatch keeps writing this format identically to its old
             // hard-coded special case -- reuses `femeRTPackR8G8B8A8Uint`
             // (already defined for the texel-buffer path).
    uint32_t Raw = femeRTPackR8G8B8A8Uint(Texel);
    __builtin_memcpy(Ptr, &Raw, sizeof(Raw));
    return;
  }
  default:
    return;
  }
}

__attribute__((always_inline)) static void
femeRTPackTypedTexelI32(uint32_t Format, unsigned char *Ptr, FemeRTv4i32 Texel,
                        uint32_t Flags) {
  // Buffer and image descriptors share the integer-store saturation bit.
  if (Flags & 16u) {
    unsigned Bits = 0;
    _Bool Signed = 0;
    switch (Format) {
    case 15: // R8G8B8A8_UINT.
    case 87: // R8_UINT.
    case 91: // R8G8_UINT.
      Bits = 8;
      break;
    case 16: // R8G8B8A8_SINT.
    case 88: // R8_SINT.
    case 92: // R8G8_SINT.
      Bits = 8;
      Signed = 1;
      break;
    case 21:  // R16G16B16A16_UINT.
    case 96:  // R16_UINT.
    case 101: // R16G16_UINT.
      Bits = 16;
      break;
    case 22:  // R16G16B16A16_SINT.
    case 97:  // R16_SINT.
    case 102: // R16G16_SINT.
      Bits = 16;
      Signed = 1;
      break;
    default:
      break;
    }
    if (Format == 25) { // R10G10B10A2_UINT.
      for (unsigned Channel = 0; Channel < 4; ++Channel) {
        uint32_t Value = (uint32_t)Texel[Channel],
                 Max = Channel == 3 ? 3u : 1023u;
        Texel[Channel] = (int32_t)(Value > Max ? Max : Value);
      }
    }
    if (Bits)
      for (unsigned Channel = 0; Channel < 4; ++Channel) {
        if (Signed) {
          int32_t Min = -(1 << (Bits - 1)), Max = (1 << (Bits - 1)) - 1;
          Texel[Channel] = Texel[Channel] < Min   ? Min
                           : Texel[Channel] > Max ? Max
                                                  : Texel[Channel];
        } else {
          uint32_t Value = (uint32_t)Texel[Channel], Max = (1u << Bits) - 1;
          Texel[Channel] = (int32_t)(Value > Max ? Max : Value);
        }
      }
  }
  femeRTPackImageTexelI32(Format, Ptr, Texel);
}

//--- Typed-buffer scalar (single-channel format) view -------------------

// `feme.cpu.resource.load.typed.f32` (roadmap L9): reads a scalar `float`
// element through a bindless typed-buffer descriptor whose real bound
// format has only one shader-visible channel (e.g. `R32_FLOAT`) -- the
// shape a single-channel `RWBuffer<float>`/`Buffer<float>` declares (see
// `isSupportedTexelElementType`'s own comment, SPIRVResourceLowering.cpp,
// for why this needs its own scalar entry point distinct from
// `femeCpuResourceLoadTypedV4F32` above). Reuses this file's own
// `femeRTImageFormatElementSize`/`femeRTUnpackImageTexel` per-format
// conversion tables (roadmap E25/E26) rather than duplicating a second,
// narrower one here, so this correctly decodes every format those tables
// already do, not just the `R32_FLOAT` identity case roadmap L9 was
// scoped from. Valid only when the bound format is genuinely
// single-channel, matching Vulkan's own format-compatibility requirement
// between a texel buffer view and the shader type that accesses it; a
// mismatched multi-channel format is not specially guarded against here
// any more than a real driver would specially guard against invalid API
// usage. `ResourceKind::Typed == 1`. An inactive lane, a failing
// bounds/kind check, or an unrecognized format (`ElemSize == 0`) reads as
// zero, matching every other typed-buffer load's own "reads zero" rule
// (see "Bounds checking").
float femeCpuResourceLoadTypedF32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex,
    _Bool Mask) asm("feme.cpu.resource.load.typed.f32");

__attribute__((always_inline)) float femeCpuResourceLoadTypedF32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  uint64_t ElemSize = femeRTImageFormatElementSize(Desc.Format);
  uint64_t ByteOffset = ElementIndex * ElemSize;
  _Bool AccessOK = femeRTCheckTypedAccess(Desc, ElementIndex, ElemSize);
  if (!(AccessOK && Mask &&
        femeRTValidateBufferAccess(Desc, ByteOffset, ElemSize, 0)))
    return 0.0f;
  const unsigned char *Ptr = (const unsigned char *)Desc.Data + ByteOffset;
  return femeRTApplyImageSwizzle(femeRTUnpackImageTexel(Desc.Format, Ptr),
                                 Desc.Swizzle)[0];
}

// `feme.cpu.resource.store.typed.f32` (roadmap L9): the store counterpart
// of `femeCpuResourceLoadTypedF32` above, with the same UAV check every
// typed-buffer store requires (see `femeCpuResourceStoreTypedV4F32`). Only
// the first component of the `<4 x float>` `femeRTPackImageTexel` expects
// is ever meaningful for a genuinely single-channel format -- see that
// function's own per-format "only the first component is stored" cases.
void femeCpuResourceStoreTypedF32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, float Value,
    _Bool Mask) asm("feme.cpu.resource.store.typed.f32");

__attribute__((always_inline)) void
femeCpuResourceStoreTypedF32(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                             uint32_t DescriptorIndex, uint64_t ElementIndex,
                             float Value, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  uint64_t ElemSize = femeRTImageFormatElementSize(Desc.Format);
  uint64_t ByteOffset = ElementIndex * ElemSize;
  _Bool AccessOK = femeRTCheckTypedAccess(Desc, ElementIndex, ElemSize);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!(AccessOK && Mask && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, ElemSize, 0)))
    return;
  unsigned char *Ptr = (unsigned char *)Desc.Data + ByteOffset;
  FemeRTv4f32 Texel = {Value, 0.0f, 0.0f, 1.0f};
  femeRTPackImageTexel(Desc.Format, Ptr, Texel);
}

// `feme.cpu.resource.load.typed.i32` (roadmap L9): the integer counterpart
// of `femeCpuResourceLoadTypedF32` above, for a single-channel
// `RWBuffer<int>`/`RWBuffer<uint>`/`Buffer<int>`/`Buffer<uint>` (e.g.
// `R32_UINT`/`R32_SINT`) -- the exact shape this milestone's own
// `Basic/Matrix/*.test` reduction hit. Reuses
// `femeRTUnpackImageTexelI32` the same way the float view above reuses
// `femeRTUnpackImageTexel`.
int32_t femeCpuResourceLoadTypedI32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex,
    _Bool Mask) asm("feme.cpu.resource.load.typed.i32");

__attribute__((always_inline)) int32_t femeCpuResourceLoadTypedI32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  uint64_t ElemSize = femeRTImageFormatElementSize(Desc.Format);
  uint64_t ByteOffset = ElementIndex * ElemSize;
  _Bool AccessOK = femeRTCheckTypedAccess(Desc, ElementIndex, ElemSize);
  if (!(AccessOK && Mask &&
        femeRTValidateBufferAccess(Desc, ByteOffset, ElemSize, 0)))
    return 0;
  const unsigned char *Ptr = (const unsigned char *)Desc.Data + ByteOffset;
  return femeRTApplyImageSwizzleI32(femeRTUnpackImageTexelI32(Desc.Format, Ptr),
                                    Desc.Swizzle)[0];
}

// `feme.cpu.resource.store.typed.i32` (roadmap L9): the store counterpart
// of `femeCpuResourceLoadTypedI32` above, mirroring
// `femeCpuResourceStoreTypedF32`'s own UAV check and single-component
// scope.
void femeCpuResourceStoreTypedI32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, int32_t Value,
    _Bool Mask) asm("feme.cpu.resource.store.typed.i32");

__attribute__((always_inline)) void
femeCpuResourceStoreTypedI32(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                             uint32_t DescriptorIndex, uint64_t ElementIndex,
                             int32_t Value, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  uint64_t ElemSize = femeRTImageFormatElementSize(Desc.Format);
  uint64_t ByteOffset = ElementIndex * ElemSize;
  _Bool AccessOK = femeRTCheckTypedAccess(Desc, ElementIndex, ElemSize);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!(AccessOK && Mask && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, ElemSize, 0)))
    return;
  unsigned char *Ptr = (unsigned char *)Desc.Data + ByteOffset;
  FemeRTv4i32 Texel = {Value, 0, 0, 1};
  femeRTPackTypedTexelI32(Desc.Format, Ptr, Texel, Desc.Flags);
}

// `feme.cpu.resource.load.typed.v2f32` (roadmap L7a): reads a `<2 x
// float>` element through a bindless typed-buffer descriptor whose real
// bound format has exactly two shader-visible channels (e.g.
// `R32G32_FLOAT`) -- the shape a genuinely 2-channel `RWBuffer<float2>`/
// `Buffer<float2>` declares (see `isSupportedTexelElementType`'s own
// comment, SPIRVResourceLowering.cpp, for the real IR reduction --
// `Basic/Matrix/matrix_m-based_getter.test`'s own `RWBuffer<float2>
// OutVec2` -- that found this shape genuinely reachable, unlike this
// file's prior "never narrower than 4 or exactly 1" assumption). Reuses
// `femeRTImageFormatElementSize`/`femeRTUnpackImageTexel` the same way
// `femeCpuResourceLoadTypedV4F32` above does; only the first two lanes of
// the `<4 x float>` those tables always decode are kept. Like V4's own
// read side, `OpImageRead`/`OpImageFetch` never actually narrows to this
// shape in practice (SPIR-V's Image Instructions always return a full
// 4-component vector), so this load counterpart exists mainly for
// symmetry with the store below and for any narrower vector shape a
// future frontend might legitimately emit.
FemeRTv2f32 femeCpuResourceLoadTypedV2F32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex,
    _Bool Mask) asm("feme.cpu.resource.load.typed.v2f32");

__attribute__((always_inline)) FemeRTv2f32 femeCpuResourceLoadTypedV2F32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  uint64_t ElemSize = femeRTImageFormatElementSize(Desc.Format);
  if (ElemSize == 0)
    ElemSize = 16;
  uint64_t ByteOffset = ElementIndex * ElemSize;
  _Bool AccessOK = femeRTCheckTypedAccess(Desc, ElementIndex, ElemSize);
  if (!(AccessOK && Mask &&
        femeRTValidateBufferAccess(Desc, ByteOffset, ElemSize, 0)))
    return (FemeRTv2f32){0.0f, 0.0f};
  const unsigned char *Ptr = (const unsigned char *)Desc.Data + ByteOffset;
  FemeRTv4f32 Texel = femeRTApplyImageSwizzle(
      femeRTUnpackImageTexel(Desc.Format, Ptr), Desc.Swizzle);
  return (FemeRTv2f32){Texel[0], Texel[1]};
}

// `feme.cpu.resource.store.typed.v2f32` (roadmap L7a): the store
// counterpart of `femeCpuResourceLoadTypedV2F32` above, with the same UAV
// check every typed-buffer store requires (see
// `femeCpuResourceStoreTypedV4F32`). Widens \p Value to the full `<4 x
// float>` `femeRTPackImageTexel` expects, matching that function's own
// "only the bound format's real channel count is ever read back" padding
// convention (the padding B/A lanes here are never observed for a
// genuinely 2-channel format).
void femeCpuResourceStoreTypedV2F32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, FemeRTv2f32 Value,
    _Bool Mask) asm("feme.cpu.resource.store.typed.v2f32");

__attribute__((always_inline)) void
femeCpuResourceStoreTypedV2F32(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                               uint32_t DescriptorIndex, uint64_t ElementIndex,
                               FemeRTv2f32 Value, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  uint64_t ElemSize = femeRTImageFormatElementSize(Desc.Format);
  if (ElemSize == 0)
    ElemSize = 16;
  uint64_t ByteOffset = ElementIndex * ElemSize;
  _Bool AccessOK = femeRTCheckTypedAccess(Desc, ElementIndex, ElemSize);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!(AccessOK && Mask && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, ElemSize, 0)))
    return;
  unsigned char *Ptr = (unsigned char *)Desc.Data + ByteOffset;
  FemeRTv4f32 Texel = {Value[0], Value[1], 0.0f, 1.0f};
  femeRTPackImageTexel(Desc.Format, Ptr, Texel);
}

// `feme.cpu.resource.load.typed.v2i32` (roadmap L7a): the integer
// counterpart of `femeCpuResourceLoadTypedV2F32` above, for a genuinely
// 2-channel `RWBuffer<int2>`/`RWBuffer<uint2>` (e.g. `R32G32_UINT`/
// `R32G32_SINT`). Reuses `femeRTUnpackImageTexelI32` the same way the
// float view above reuses `femeRTUnpackImageTexel`.
FemeRTv2i32 femeCpuResourceLoadTypedV2I32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex,
    _Bool Mask) asm("feme.cpu.resource.load.typed.v2i32");

__attribute__((always_inline)) FemeRTv2i32 femeCpuResourceLoadTypedV2I32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  uint64_t ElemSize = femeRTImageFormatElementSize(Desc.Format);
  if (ElemSize == 0)
    ElemSize = 16;
  uint64_t ByteOffset = ElementIndex * ElemSize;
  _Bool AccessOK = femeRTCheckTypedAccess(Desc, ElementIndex, ElemSize);
  if (!(AccessOK && Mask &&
        femeRTValidateBufferAccess(Desc, ByteOffset, ElemSize, 0)))
    return (FemeRTv2i32){0, 0};
  const unsigned char *Ptr = (const unsigned char *)Desc.Data + ByteOffset;
  FemeRTv4i32 Texel = femeRTApplyImageSwizzleI32(
      femeRTUnpackImageTexelI32(Desc.Format, Ptr), Desc.Swizzle);
  return (FemeRTv2i32){Texel[0], Texel[1]};
}

// `feme.cpu.resource.store.typed.v2i32` (roadmap L7a): the store
// counterpart of `femeCpuResourceLoadTypedV2I32` above, mirroring
// `femeCpuResourceStoreTypedV2F32`'s own UAV check and widening.
void femeCpuResourceStoreTypedV2I32(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, FemeRTv2i32 Value,
    _Bool Mask) asm("feme.cpu.resource.store.typed.v2i32");

__attribute__((always_inline)) void
femeCpuResourceStoreTypedV2I32(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                               uint32_t DescriptorIndex, uint64_t ElementIndex,
                               FemeRTv2i32 Value, _Bool Mask) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  uint64_t ElemSize = femeRTImageFormatElementSize(Desc.Format);
  if (ElemSize == 0)
    ElemSize = 16;
  uint64_t ByteOffset = ElementIndex * ElemSize;
  _Bool AccessOK = femeRTCheckTypedAccess(Desc, ElementIndex, ElemSize);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!(AccessOK && Mask && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, ElemSize, 0)))
    return;
  unsigned char *Ptr = (unsigned char *)Desc.Data + ByteOffset;
  FemeRTv4i32 Texel = {Value[0], Value[1], 0, 1};
  femeRTPackTypedTexelI32(Desc.Format, Ptr, Texel, Desc.Flags);
}

// Bounds-checked address helper for `feme.cpu.resource.atomic.*.typed.i32`
// (roadmap H8w): the storage-texel-buffer counterpart of
// `femeRTAtomicTexelAddress2D` above (`feme.cpu.image.atomic.*.2d.i32`,
// roadmap H8v) -- same real-hardware-atomic rationale (a real atomic
// needs a genuine pointer to operate on directly, unlike an ordinary
// store), same single-32-bit-scalar-format restriction (SPIR-V only ever
// allows a texel-buffer atomic against `R32_SINT`/`R32_UINT`, enforced
// upstream by `hasOnlySupportedPointerUses`, `SPIRVResourceLowering.cpp`),
// but addressed by descriptor index + element index like every other
// typed-buffer access (`femeCpuResourceLoadTypedI32`) rather than an
// image's own `(X, Y)` coordinate. Returns `NULL` on any failure
// (unbound/wrong-kind descriptor, non-UAV, out-of-bounds element, or an
// unexpected format), mirroring `femeRTAtomicTexelAddress2D`'s own
// fail-safe convention.
__attribute__((always_inline)) static int32_t *
femeRTAtomicResourceAddress(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                           uint32_t DescriptorIndex, uint64_t ElementIndex) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  uint64_t ElemSize = femeRTImageFormatElementSize(Desc.Format);
  if (ElemSize != sizeof(int32_t))
    return (int32_t *)0;
  uint64_t ByteOffset = ElementIndex * ElemSize;
  _Bool AccessOK = femeRTCheckTypedAccess(Desc, ElementIndex, ElemSize);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!(AccessOK && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, ElemSize, 0)))
    return (int32_t *)0;
  return (int32_t *)((unsigned char *)Desc.Data + ByteOffset);
}

// `feme.cpu.resource.atomic.add.typed.i32` (roadmap H8w): `OpAtomicIAdd`
// against a storage texel buffer (`R32_SINT`/`R32_UINT`) -- adds \p Value
// to the element at \p ElementIndex through descriptor \p DescriptorIndex,
// returning the pre-op value. See `femeCpuImageAtomicAdd2D`'s own doc
// (roadmap H8v) for the shared real-hardware-atomic/threading rationale;
// an unbound resource or an out-of-bounds/masked-off access returns 0,
// mirroring every other typed-buffer access's own "reads/no-ops as zero"
// rule.
int32_t femeCpuResourceAtomicAddTyped(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, int32_t Value,
    _Bool Mask) asm("feme.cpu.resource.atomic.add.typed.i32");

__attribute__((always_inline)) int32_t femeCpuResourceAtomicAddTyped(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  int32_t *Addr =
      femeRTAtomicResourceAddress(Heap, HeapCount, DescriptorIndex, ElementIndex);
  if (!Addr)
    return 0;
  return __atomic_fetch_add(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.resource.atomic.sub.typed.i32` (roadmap H8w): `OpAtomicISub`'s
// counterpart to `feme.cpu.resource.atomic.add.typed.i32` above.
int32_t femeCpuResourceAtomicSubTyped(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, int32_t Value,
    _Bool Mask) asm("feme.cpu.resource.atomic.sub.typed.i32");

__attribute__((always_inline)) int32_t femeCpuResourceAtomicSubTyped(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  int32_t *Addr =
      femeRTAtomicResourceAddress(Heap, HeapCount, DescriptorIndex, ElementIndex);
  if (!Addr)
    return 0;
  return __atomic_fetch_sub(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.resource.atomic.and.typed.i32` (roadmap H8w): `OpAtomicAnd`'s
// counterpart to `feme.cpu.resource.atomic.add.typed.i32` above.
int32_t femeCpuResourceAtomicAndTyped(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, int32_t Value,
    _Bool Mask) asm("feme.cpu.resource.atomic.and.typed.i32");

__attribute__((always_inline)) int32_t femeCpuResourceAtomicAndTyped(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  int32_t *Addr =
      femeRTAtomicResourceAddress(Heap, HeapCount, DescriptorIndex, ElementIndex);
  if (!Addr)
    return 0;
  return __atomic_fetch_and(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.resource.atomic.or.typed.i32` (roadmap H8w): `OpAtomicOr`'s
// counterpart to `feme.cpu.resource.atomic.add.typed.i32` above.
int32_t femeCpuResourceAtomicOrTyped(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, int32_t Value,
    _Bool Mask) asm("feme.cpu.resource.atomic.or.typed.i32");

__attribute__((always_inline)) int32_t femeCpuResourceAtomicOrTyped(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  int32_t *Addr =
      femeRTAtomicResourceAddress(Heap, HeapCount, DescriptorIndex, ElementIndex);
  if (!Addr)
    return 0;
  return __atomic_fetch_or(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.resource.atomic.xor.typed.i32` (roadmap H8w): `OpAtomicXor`'s
// counterpart to `feme.cpu.resource.atomic.add.typed.i32` above.
int32_t femeCpuResourceAtomicXorTyped(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, int32_t Value,
    _Bool Mask) asm("feme.cpu.resource.atomic.xor.typed.i32");

__attribute__((always_inline)) int32_t femeCpuResourceAtomicXorTyped(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  int32_t *Addr =
      femeRTAtomicResourceAddress(Heap, HeapCount, DescriptorIndex, ElementIndex);
  if (!Addr)
    return 0;
  return __atomic_fetch_xor(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.resource.atomic.smax.typed.i32` (roadmap H8w): `OpAtomicSMax`'s
// counterpart to `feme.cpu.resource.atomic.add.typed.i32` above -- a
// signed maximum, using GCC/Clang's `__atomic_fetch_max` builtin on a
// signed `int32_t` operand (matching how `femeCpuImageAtomicSMax2D`,
// roadmap H8v, gets a signed max from the identical builtin).
int32_t femeCpuResourceAtomicSMaxTyped(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, int32_t Value,
    _Bool Mask) asm("feme.cpu.resource.atomic.smax.typed.i32");

__attribute__((always_inline)) int32_t femeCpuResourceAtomicSMaxTyped(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  int32_t *Addr =
      femeRTAtomicResourceAddress(Heap, HeapCount, DescriptorIndex, ElementIndex);
  if (!Addr)
    return 0;
  return __atomic_fetch_max(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.resource.atomic.smin.typed.i32` (roadmap H8w): `OpAtomicSMin`'s
// counterpart to `feme.cpu.resource.atomic.add.typed.i32` above -- a
// signed minimum, using `__atomic_fetch_min` on a signed `int32_t`
// operand.
int32_t femeCpuResourceAtomicSMinTyped(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, int32_t Value,
    _Bool Mask) asm("feme.cpu.resource.atomic.smin.typed.i32");

__attribute__((always_inline)) int32_t femeCpuResourceAtomicSMinTyped(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  int32_t *Addr =
      femeRTAtomicResourceAddress(Heap, HeapCount, DescriptorIndex, ElementIndex);
  if (!Addr)
    return 0;
  return __atomic_fetch_min(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.resource.atomic.umax.typed.i32` (roadmap H8w): `OpAtomicUMax`'s
// counterpart to `feme.cpu.resource.atomic.add.typed.i32` above -- an
// unsigned maximum, reinterpreting the same `int32_t` storage as
// `uint32_t` for the comparison (mirroring
// `femeCpuImageAtomicUMax2D`'s own identical reinterpretation, roadmap
// H8v).
int32_t femeCpuResourceAtomicUMaxTyped(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, int32_t Value,
    _Bool Mask) asm("feme.cpu.resource.atomic.umax.typed.i32");

__attribute__((always_inline)) int32_t femeCpuResourceAtomicUMaxTyped(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  int32_t *Addr =
      femeRTAtomicResourceAddress(Heap, HeapCount, DescriptorIndex, ElementIndex);
  if (!Addr)
    return 0;
  uint32_t *UAddr = (uint32_t *)Addr;
  return (int32_t)__atomic_fetch_max(UAddr, (uint32_t)Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.resource.atomic.umin.typed.i32` (roadmap H8w): `OpAtomicUMin`'s
// counterpart to `feme.cpu.resource.atomic.add.typed.i32` above -- an
// unsigned minimum, see `femeCpuResourceAtomicUMaxTyped`'s own
// reinterpretation doc.
int32_t femeCpuResourceAtomicUMinTyped(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, int32_t Value,
    _Bool Mask) asm("feme.cpu.resource.atomic.umin.typed.i32");

__attribute__((always_inline)) int32_t femeCpuResourceAtomicUMinTyped(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  int32_t *Addr =
      femeRTAtomicResourceAddress(Heap, HeapCount, DescriptorIndex, ElementIndex);
  if (!Addr)
    return 0;
  uint32_t *UAddr = (uint32_t *)Addr;
  return (int32_t)__atomic_fetch_min(UAddr, (uint32_t)Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.resource.atomic.exchange.typed.i32` (roadmap H8w):
// `OpAtomicExchange`'s counterpart to
// `feme.cpu.resource.atomic.add.typed.i32` above -- an unconditional
// swap.
int32_t femeCpuResourceAtomicExchangeTyped(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, int32_t Value,
    _Bool Mask) asm("feme.cpu.resource.atomic.exchange.typed.i32");

__attribute__((always_inline)) int32_t femeCpuResourceAtomicExchangeTyped(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  int32_t *Addr =
      femeRTAtomicResourceAddress(Heap, HeapCount, DescriptorIndex, ElementIndex);
  if (!Addr)
    return 0;
  return __atomic_exchange_n(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.resource.atomic.compare_exchange.typed.i32` (roadmap H8w):
// `OpAtomicCompareExchange`'s counterpart to
// `feme.cpu.resource.atomic.add.typed.i32` above -- replaces the element
// at \p ElementIndex with \p Value only if it currently equals
// \p Comparator, always returning the pre-op value either way (matching
// `femeCpuImageAtomicCompareExchange2D`'s own identical semantics,
// roadmap H8v).
int32_t femeCpuResourceAtomicCompareExchangeTyped(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, int32_t Comparator, int32_t Value,
    _Bool Mask) asm("feme.cpu.resource.atomic.compare_exchange.typed.i32");

__attribute__((always_inline)) int32_t
femeCpuResourceAtomicCompareExchangeTyped(const FemeRTDescriptor *Heap,
                                         uint32_t HeapCount,
                                         uint32_t DescriptorIndex,
                                         uint64_t ElementIndex,
                                         int32_t Comparator, int32_t Value,
                                         _Bool Mask) {
  if (!Mask)
    return 0;
  int32_t *Addr =
      femeRTAtomicResourceAddress(Heap, HeapCount, DescriptorIndex, ElementIndex);
  if (!Addr)
    return 0;
  int32_t Expected = Comparator;
  __atomic_compare_exchange_n(Addr, &Expected, Value, /*weak=*/0,
                              __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
  return Expected;
}

// Bounds-checked address helper for `feme.cpu.resource.atomic.*.raw.i32`
// (roadmap H8x): the ordinary-storage-buffer counterpart of
// `femeRTAtomicResourceAddress` above -- same real-hardware-atomic
// rationale, but addressed by descriptor index + *byte offset* like every
// other raw/structured-buffer access (`femeCpuResourceLoadRawI32`) rather
// than an element index into a per-format size table (an ordinary
// storage buffer has no format at all). Both `ResourceKind::Raw == 3` and
// `ResourceKind::Structured == 2` are accepted, mirroring
// `femeCpuResourceLoadRawI32`'s own identical acceptance of either kind.
// Returns `NULL` on any failure (unbound/wrong-kind descriptor, non-UAV,
// or out-of-bounds byte offset), mirroring `femeRTAtomicResourceAddress`'s
// own fail-safe convention.
__attribute__((always_inline)) static void *femeRTAtomicResourceAddressRawSized(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, uint32_t Size) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  _Bool OkRaw =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Raw=*/3, Desc.SizeInBytes,
                        Desc.Flags, ByteOffset, Size);
  _Bool OkStructured =
      femeRTCheckAccess(Desc.Kind, /*ResourceKind::Structured=*/2,
                        Desc.SizeInBytes, Desc.Flags, ByteOffset, Size);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!((OkRaw || OkStructured) && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, Size, 0)))
    return (void *)0;
  return (unsigned char *)Desc.Data + ByteOffset;
}

__attribute__((always_inline)) static int32_t *
femeRTAtomicResourceAddressRaw(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                               uint32_t DescriptorIndex, uint64_t ByteOffset) {
  return (int32_t *)femeRTAtomicResourceAddressRawSized(
      Heap, HeapCount, DescriptorIndex, ByteOffset, sizeof(int32_t));
}

int32_t femeCpuResourceAtomicUpdateCounter(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t Offset, int32_t Delta,
    _Bool Mask) asm("feme.cpu.resource.atomic.updatecounter.i32");

__attribute__((always_inline)) int32_t femeCpuResourceAtomicUpdateCounter(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t Offset, int32_t Delta, _Bool Mask) {
  if (!Mask || Offset || (Delta != 1 && Delta != -1))
    return 0;
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  // Validate an executed counter operation even when its non-null UAV lacks
  // counter storage. Null UAVs and unguarded callers retain zero/no-op
  // behavior.
  if (Desc.Kind != 2 || !(Desc.Flags & 1u))
    return 0;
  uint32_t *Counter = (uint32_t *)Heap[DescriptorIndex].Counter;
  if (!Desc.Data && !Counter)
    return 0;
  if (!femeRTValidateBufferAccess(Desc, 0, sizeof(uint32_t), 1))
    return 0;
  if (!(Desc.Flags & 4u) || !Counter || (uintptr_t)Counter % sizeof(uint32_t))
    return 0;
  uint32_t Old = __atomic_fetch_add(Counter, (uint32_t)Delta, __ATOMIC_SEQ_CST);
  return (int32_t)(Delta == 1 ? Old : Old - 1u);
}

// `feme.cpu.resource.atomic.add.raw.i32` (roadmap H8x): `OpAtomicIAdd`
// against an ordinary storage buffer/direct-field storage block -- adds
// \p Value to the word at \p ByteOffset through descriptor
// \p DescriptorIndex, returning the pre-op value. See
// `femeCpuResourceAtomicAddTyped`'s own doc (roadmap H8w) for the shared
// real-hardware-atomic rationale; an unbound resource or an
// out-of-bounds/masked-off access returns 0, mirroring every other
// raw-buffer access's own "reads/no-ops as zero" rule.
int32_t femeCpuResourceAtomicAddRaw(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, int32_t Value,
    _Bool Mask) asm("feme.cpu.resource.atomic.add.raw.i32");

__attribute__((always_inline)) int32_t femeCpuResourceAtomicAddRaw(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  int32_t *Addr = femeRTAtomicResourceAddressRaw(Heap, HeapCount,
                                                 DescriptorIndex, ByteOffset);
  if (!Addr)
    return 0;
  return __atomic_fetch_add(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.resource.atomic.sub.raw.i32` (roadmap H8x): `OpAtomicISub`'s
// counterpart to `feme.cpu.resource.atomic.add.raw.i32` above.
int32_t femeCpuResourceAtomicSubRaw(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, int32_t Value,
    _Bool Mask) asm("feme.cpu.resource.atomic.sub.raw.i32");

__attribute__((always_inline)) int32_t femeCpuResourceAtomicSubRaw(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  int32_t *Addr = femeRTAtomicResourceAddressRaw(Heap, HeapCount,
                                                 DescriptorIndex, ByteOffset);
  if (!Addr)
    return 0;
  return __atomic_fetch_sub(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.resource.atomic.and.raw.i32` (roadmap H8x): `OpAtomicAnd`'s
// counterpart to `feme.cpu.resource.atomic.add.raw.i32` above.
int32_t femeCpuResourceAtomicAndRaw(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, int32_t Value,
    _Bool Mask) asm("feme.cpu.resource.atomic.and.raw.i32");

__attribute__((always_inline)) int32_t femeCpuResourceAtomicAndRaw(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  int32_t *Addr = femeRTAtomicResourceAddressRaw(Heap, HeapCount,
                                                 DescriptorIndex, ByteOffset);
  if (!Addr)
    return 0;
  return __atomic_fetch_and(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.resource.atomic.or.raw.i32` (roadmap H8x): `OpAtomicOr`'s
// counterpart to `feme.cpu.resource.atomic.add.raw.i32` above.
int32_t femeCpuResourceAtomicOrRaw(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, int32_t Value,
    _Bool Mask) asm("feme.cpu.resource.atomic.or.raw.i32");

__attribute__((always_inline)) int32_t femeCpuResourceAtomicOrRaw(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  int32_t *Addr = femeRTAtomicResourceAddressRaw(Heap, HeapCount,
                                                 DescriptorIndex, ByteOffset);
  if (!Addr)
    return 0;
  return __atomic_fetch_or(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.resource.atomic.xor.raw.i32` (roadmap H8x): `OpAtomicXor`'s
// counterpart to `feme.cpu.resource.atomic.add.raw.i32` above.
int32_t femeCpuResourceAtomicXorRaw(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, int32_t Value,
    _Bool Mask) asm("feme.cpu.resource.atomic.xor.raw.i32");

__attribute__((always_inline)) int32_t femeCpuResourceAtomicXorRaw(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  int32_t *Addr = femeRTAtomicResourceAddressRaw(Heap, HeapCount,
                                                 DescriptorIndex, ByteOffset);
  if (!Addr)
    return 0;
  return __atomic_fetch_xor(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.resource.atomic.smax.raw.i32` (roadmap H8x): `OpAtomicSMax`'s
// counterpart to `feme.cpu.resource.atomic.add.raw.i32` above -- a signed
// maximum, using GCC/Clang's `__atomic_fetch_max` builtin on a signed
// `int32_t` operand (matching how `femeCpuResourceAtomicSMaxTyped`,
// roadmap H8w, gets a signed max from the identical builtin).
int32_t femeCpuResourceAtomicSMaxRaw(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, int32_t Value,
    _Bool Mask) asm("feme.cpu.resource.atomic.smax.raw.i32");

__attribute__((always_inline)) int32_t femeCpuResourceAtomicSMaxRaw(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  int32_t *Addr = femeRTAtomicResourceAddressRaw(Heap, HeapCount,
                                                 DescriptorIndex, ByteOffset);
  if (!Addr)
    return 0;
  return __atomic_fetch_max(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.resource.atomic.smin.raw.i32` (roadmap H8x): `OpAtomicSMin`'s
// counterpart to `feme.cpu.resource.atomic.add.raw.i32` above -- a signed
// minimum, using `__atomic_fetch_min` on a signed `int32_t` operand.
int32_t femeCpuResourceAtomicSMinRaw(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, int32_t Value,
    _Bool Mask) asm("feme.cpu.resource.atomic.smin.raw.i32");

__attribute__((always_inline)) int32_t femeCpuResourceAtomicSMinRaw(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  int32_t *Addr = femeRTAtomicResourceAddressRaw(Heap, HeapCount,
                                                 DescriptorIndex, ByteOffset);
  if (!Addr)
    return 0;
  return __atomic_fetch_min(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.resource.atomic.umax.raw.i32` (roadmap H8x): `OpAtomicUMax`'s
// counterpart to `feme.cpu.resource.atomic.add.raw.i32` above -- an
// unsigned maximum, reinterpreting the same `int32_t` storage as
// `uint32_t` for the comparison (mirroring
// `femeCpuResourceAtomicUMaxTyped`'s own identical reinterpretation,
// roadmap H8w).
int32_t femeCpuResourceAtomicUMaxRaw(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, int32_t Value,
    _Bool Mask) asm("feme.cpu.resource.atomic.umax.raw.i32");

__attribute__((always_inline)) int32_t femeCpuResourceAtomicUMaxRaw(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  int32_t *Addr = femeRTAtomicResourceAddressRaw(Heap, HeapCount,
                                                 DescriptorIndex, ByteOffset);
  if (!Addr)
    return 0;
  uint32_t *UAddr = (uint32_t *)Addr;
  return (int32_t)__atomic_fetch_max(UAddr, (uint32_t)Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.resource.atomic.umin.raw.i32` (roadmap H8x): `OpAtomicUMin`'s
// counterpart to `feme.cpu.resource.atomic.add.raw.i32` above -- an
// unsigned minimum, see `femeCpuResourceAtomicUMaxRaw`'s own
// reinterpretation doc.
int32_t femeCpuResourceAtomicUMinRaw(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, int32_t Value,
    _Bool Mask) asm("feme.cpu.resource.atomic.umin.raw.i32");

__attribute__((always_inline)) int32_t femeCpuResourceAtomicUMinRaw(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  int32_t *Addr = femeRTAtomicResourceAddressRaw(Heap, HeapCount,
                                                 DescriptorIndex, ByteOffset);
  if (!Addr)
    return 0;
  uint32_t *UAddr = (uint32_t *)Addr;
  return (int32_t)__atomic_fetch_min(UAddr, (uint32_t)Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.resource.atomic.exchange.raw.i32` (roadmap H8x):
// `OpAtomicExchange`'s counterpart to `feme.cpu.resource.atomic.add.raw.i32`
// above -- an unconditional swap.
int32_t femeCpuResourceAtomicExchangeRaw(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, int32_t Value,
    _Bool Mask) asm("feme.cpu.resource.atomic.exchange.raw.i32");

__attribute__((always_inline)) int32_t femeCpuResourceAtomicExchangeRaw(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  int32_t *Addr = femeRTAtomicResourceAddressRaw(Heap, HeapCount,
                                                 DescriptorIndex, ByteOffset);
  if (!Addr)
    return 0;
  return __atomic_exchange_n(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.resource.atomic.compare_exchange.raw.i32` (roadmap H8x):
// `OpAtomicCompareExchange`'s counterpart to
// `feme.cpu.resource.atomic.add.raw.i32` above -- replaces the word at
// \p ByteOffset with \p Value only if it currently equals \p Comparator,
// always returning the pre-op value either way (matching
// `femeCpuResourceAtomicCompareExchangeTyped`'s own identical semantics,
// roadmap H8w).
int32_t femeCpuResourceAtomicCompareExchangeRaw(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, int32_t Comparator, int32_t Value,
    _Bool Mask) asm("feme.cpu.resource.atomic.compare_exchange.raw.i32");

__attribute__((always_inline)) int32_t
femeCpuResourceAtomicCompareExchangeRaw(const FemeRTDescriptor *Heap,
                                        uint32_t HeapCount,
                                        uint32_t DescriptorIndex,
                                        uint64_t ByteOffset,
                                        int32_t Comparator, int32_t Value,
                                        _Bool Mask) {
  if (!Mask)
    return 0;
  int32_t *Addr = femeRTAtomicResourceAddressRaw(Heap, HeapCount,
                                                 DescriptorIndex, ByteOffset);
  if (!Addr)
    return 0;
  int32_t Expected = Comparator;
  __atomic_compare_exchange_n(Addr, &Expected, Value, /*weak=*/0,
                              __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
  return Expected;
}

// The SM 6.6 64-bit counterparts of the `feme.cpu.resource.atomic.*.raw.i32`
// helpers above, for `InterlockedAdd64`-style operations on raw and
// structured buffers. They share the same bounds, kind and UAV checks, over
// an 8-byte access.
#define FEME_RT_ATOMIC_RAW_I64(Name, Suffix, Type, Builtin)                    \
  int64_t femeCpuResourceAtomic##Name##RawI64(                                 \
      const FemeRTDescriptor *Heap, uint32_t HeapCount,                        \
      uint32_t DescriptorIndex, uint64_t ByteOffset, int64_t Value,            \
      _Bool Mask) asm("feme.cpu.resource.atomic." Suffix ".raw.i64");          \
  __attribute__((always_inline)) int64_t femeCpuResourceAtomic##Name##RawI64(  \
      const FemeRTDescriptor *Heap, uint32_t HeapCount,                        \
      uint32_t DescriptorIndex, uint64_t ByteOffset, int64_t Value,            \
      _Bool Mask) {                                                            \
    if (!Mask)                                                                 \
      return 0;                                                                \
    Type *Addr = (Type *)femeRTAtomicResourceAddressRawSized(                  \
        Heap, HeapCount, DescriptorIndex, ByteOffset, sizeof(int64_t));        \
    if (!Addr)                                                                 \
      return 0;                                                                \
    return (int64_t)Builtin(Addr, (Type)Value, __ATOMIC_SEQ_CST);              \
  }

FEME_RT_ATOMIC_RAW_I64(Add, "add", int64_t, __atomic_fetch_add)
FEME_RT_ATOMIC_RAW_I64(Sub, "sub", int64_t, __atomic_fetch_sub)
FEME_RT_ATOMIC_RAW_I64(And, "and", int64_t, __atomic_fetch_and)
FEME_RT_ATOMIC_RAW_I64(Or, "or", int64_t, __atomic_fetch_or)
FEME_RT_ATOMIC_RAW_I64(Xor, "xor", int64_t, __atomic_fetch_xor)
FEME_RT_ATOMIC_RAW_I64(SMax, "smax", int64_t, __atomic_fetch_max)
FEME_RT_ATOMIC_RAW_I64(SMin, "smin", int64_t, __atomic_fetch_min)
FEME_RT_ATOMIC_RAW_I64(UMax, "umax", uint64_t, __atomic_fetch_max)
FEME_RT_ATOMIC_RAW_I64(UMin, "umin", uint64_t, __atomic_fetch_min)
FEME_RT_ATOMIC_RAW_I64(Exchange, "exchange", int64_t, __atomic_exchange_n)
#undef FEME_RT_ATOMIC_RAW_I64

int64_t femeCpuResourceAtomicCompareExchangeRawI64(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, int64_t Comparator, int64_t Value,
    _Bool Mask) asm("feme.cpu.resource.atomic.compare_exchange.raw.i64");

__attribute__((always_inline)) int64_t
femeCpuResourceAtomicCompareExchangeRawI64(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ByteOffset, int64_t Comparator, int64_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  int64_t *Addr = (int64_t *)femeRTAtomicResourceAddressRawSized(
      Heap, HeapCount, DescriptorIndex, ByteOffset, sizeof(int64_t));
  if (!Addr)
    return 0;
  int64_t Expected = Comparator;
  __atomic_compare_exchange_n(Addr, &Expected, Value, /*weak=*/0,
                              __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
  return Expected;
}

// `Size`. Sets `*UseBorder` if the result should be replaced by the
// sampler's border color instead of a real texel (only possible for
// `ClampToBorder`, mode 3); every other mode always returns an in-range
// index. This is dimension-agnostic -- called once per axis -- so it is
// the shared building block for 1D and 2D addressing alike (see the file
// header comment's scope note).
__attribute__((always_inline)) static int32_t
femeRTApplyAddressMode(int32_t Coord, int32_t Size, uint32_t Mode,
                       _Bool *UseBorder) {
  if (Size <= 0) {
    *UseBorder = 1;
    return 0;
  }
  switch (Mode) {
  case 0: { // Repeat
    int32_t M = Coord % Size;
    return M < 0 ? M + Size : M;
  }
  case 1: { // MirroredRepeat
    int32_t Period = 2 * Size;
    int32_t M = Coord % Period;
    if (M < 0)
      M += Period;
    return M < Size ? M : (Period - 1 - M);
  }
  case 3: { // ClampToBorder
    if (Coord < 0 || Coord >= Size) {
      *UseBorder = 1;
      return 0;
    }
    return Coord;
  }
  case 4: { // MirrorClampToEdge
    int32_t M = Coord < 0 ? -1 - Coord : Coord;
    return M >= Size ? Size - 1 : M;
  }
  case 2: // ClampToEdge
  default:
    return Coord < 0 ? 0 : (Coord >= Size ? Size - 1 : Coord);
  }
}

// Applies a packed `FemeRTImageDescriptor::Swizzle` word (see its own
// comment) to `Color`, returning one output channel per byte of `Swizzle`
// in R/G/B/A order. `Identity` (0) reads the same-named input channel
// (e.g. output G reads input G), `Zero`/`One` (1/2) are constants, and
// `R`/`G`/`B`/`A` (3..6) read a specific input channel regardless of
// output position.
//
// Roadmap L125(d): used to apply an image view's own component swizzle to
// a synthesized border color (`SamplerAddressMode::ClampToBorder`
// resolving out of range) the same way core Vulkan requires it be applied
// to `VK_BORDER_COLOR_*_TRANSPARENT_BLACK`/`*_OPAQUE_WHITE` (a "well-known"
// border color, always well-defined regardless of
// `VK_EXT_border_color_swizzle` support -- unlike `*_OPAQUE_BLACK`/custom
// border colors, which need that extension for a non-identity swizzle,
// per `vktPipelineSamplerBorderSwizzleTests.cpp`'s own gating). Roadmap
// L125(f) widened this to also cover an ordinary in-bounds texel fetch
// (`femeRTFetchTexel2D`/`femeRTFetchTexel3D`'s own `ApplySwizzle`
// parameter) for the float-sampled path. The integer-sampled (`*I32`)
// path has its own counterpart, `femeRTApplyImageSwizzleI32` below
// (roadmap L125(h)) -- kept as a separate function rather than a shared
// one since `FemeRTv4f32`/`FemeRTv4i32` are distinct vector types with
// different "Zero"/"One" fill values (`0.0f`/`1.0f` vs. `0`/`1`).
__attribute__((always_inline)) static FemeRTv4f32
femeRTApplyImageSwizzle(FemeRTv4f32 Color, uint32_t Swizzle) {
  FemeRTv4f32 Result = {0.0f, 0.0f, 0.0f, 0.0f};
  for (int I = 0; I != 4; ++I) {
    uint32_t Channel = (Swizzle >> (I * 8)) & 0xffu;
    switch (Channel) {
    case 0: // Identity: this output channel reads its own same-named
            // input channel.
      Result[I] = Color[I];
      break;
    case 1: // Zero
      Result[I] = 0.0f;
      break;
    case 2: // One
      Result[I] = 1.0f;
      break;
    default: // R, G, B, A (3..6).
      Result[I] = Color[Channel - 3 < 4 ? Channel - 3 : 0];
      break;
    }
  }
  return Result;
}

// The integer counterpart of `femeRTApplyImageSwizzle` above, for
// `feme.cpu.image.sample.*.v4i32` (roadmap L125(h)). Identical channel
// semantics, just over `FemeRTv4i32` with integer `0`/`1` fill values
// instead of `0.0f`/`1.0f`.
__attribute__((always_inline)) static FemeRTv4i32
femeRTApplyImageSwizzleI32(FemeRTv4i32 Color, uint32_t Swizzle) {
  FemeRTv4i32 Result = {0, 0, 0, 0};
  for (int I = 0; I != 4; ++I) {
    uint32_t Channel = (Swizzle >> (I * 8)) & 0xffu;
    switch (Channel) {
    case 0: // Identity: this output channel reads its own same-named
            // input channel.
      Result[I] = Color[I];
      break;
    case 1: // Zero
      Result[I] = 0;
      break;
    case 2: // One
      Result[I] = 1;
      break;
    default: // R, G, B, A (3..6).
      Result[I] = Color[Channel - 3 < 4 ? Channel - 3 : 0];
      break;
    }
  }
  return Result;
}

// Returns a 4-bit mask (bit 0 = R, bit 1 = G, bit 2 = B, bit 3 = A) of
// which components of `Format` are actually backed by real texel data, as
// opposed to a fixed fill value `femeRTUnpackImageTexel` supplies for a
// component the format doesn't store (`0.0` for a missing R/G/B, `1.0`
// for a missing A -- mirror the exact per-case fill values that function
// already returns, one entry per case in its own switch). `A8_UNORM`
// (case 27) is the one format whose single real channel is A, not R --
// every other partial format's real channels start from R and extend
// rightward, matching `femeRTUnpackImageTexel`'s own per-case literal
// list. An unrecognized format conservatively returns "all four present"
// (`0xf`), the same as this function not existing, so it never narrows an
// already-correct border color for a format this switch doesn't know.
//
// Roadmap L125(e): used to re-expand a `Sampler`'s format-independent
// baked `BorderColor` per the *sampled image's own* format before
// `femeRTApplyImageSwizzle` runs, mirroring core Vulkan's border-color
// "conversion to RGBA" rule (a component the image format doesn't store
// is not read from the border-color value at all, and instead gets the
// same fixed fill an in-bounds texel of that format would get) --
// `VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK`'s nominal `(0,0,0,0)`
// therefore actually samples as `(0,0,0,1)` through an alpha-less format
// like `R32G32B32_FLOAT`, exactly like a real in-bounds texel of that
// format would.
__attribute__((always_inline)) static uint32_t
femeRTImageFormatComponentMask(uint32_t Format) {
  switch (Format) {
  case 1:  // R32_FLOAT
  case 31: // D16_UNORM
  case 32: // D32_FLOAT
  case 35: // S8_UINT
  case 85: // R8_UNORM
  case 86: // R8_SNORM
  case 93: // R16_FLOAT
  case 94: // R16_UNORM
  case 95: // R16_SNORM
    return 0x1u; // R only.
  case 2:  // R32G32_FLOAT
  case 89: // R8G8_UNORM
  case 90: // R8G8_SNORM
  case 98: // R16G16_FLOAT
  case 99: // R16G16_UNORM
  case 100: // R16G16_SNORM
    return 0x3u; // R, G.
  case 3:   // R32G32B32_FLOAT
  case 23:  // R11G11B10_FLOAT
  case 80:  // R5G6B5_UNORM
  case 81:  // B5G6R5_UNORM
  case 131: // E5B9G9R9_UFLOAT
  case 136: // R8G8_B8G8_UNORM
  case 137: // G8R8_G8B8_UNORM
    return 0x7u; // R, G, B.
  case 27: // A8_UNORM
    return 0x8u; // A only.
  case 4:   // R32G32B32A32_FLOAT
  case 13:  // R8G8B8A8_UNORM
  case 14:  // R8G8B8A8_SNORM
  case 17:  // R8G8B8A8_UNORM_SRGB
  case 18:  // R16G16B16A16_FLOAT
  case 19:  // R16G16B16A16_UNORM
  case 20:  // R16G16B16A16_SNORM
  case 24:  // R10G10B10A2_UNORM
  case 26:  // B8G8R8A8_UNORM
  case 28:  // A1B5G5R5_UNORM
  case 79:  // B4G4R4A4_UNORM
  case 84:  // A1R5G5B5_UNORM
  case 103: // R10G10B10A2_SNORM
  case 132: // B8G8R8A8_UNORM_SRGB
    return 0xfu; // R, G, B, A.
  default:
    return 0xfu;
  }
}

// Re-expands `BorderColor` per `femeRTImageFormatComponentMask(Format)`:
// a component the format doesn't store is replaced with the same fixed
// fill `femeRTUnpackImageTexel` would supply for it (`0.0` for R/G/B,
// `1.0` for A), rather than trusting `Sampler`'s own format-independent
// baked value for that component -- see `femeRTImageFormatComponentMask`'s
// own roadmap L125(e) comment above for why this is needed at fetch time,
// not sampler-creation time.
//
// (Roadmap L125(w)) \p BorderComponentMaskOverride wins over
// `femeRTImageFormatComponentMask(Format)` whenever nonzero -- needed for
// a block-compressed image, whose `Format` here is the wider uncompressed
// decode target (e.g. `R8G8B8A8_UNORM`), not the original format's own
// (possibly narrower) channel count `FemeRTImageDescriptor::
// BorderComponentMask` was populated from at materialization time. See
// that field's own RuntimeABI.h comment for why `Format` alone can no
// longer answer this question for such an image.
__attribute__((always_inline)) static FemeRTv4f32
femeRTExpandBorderColorForFormat(const float BorderColor[4], uint32_t Format,
                                 uint32_t BorderComponentMaskOverride) {
  uint32_t Mask = BorderComponentMaskOverride
                      ? BorderComponentMaskOverride
                      : femeRTImageFormatComponentMask(Format);
  FemeRTv4f32 Result;
  for (int I = 0; I != 4; ++I)
    Result[I] = (Mask & (1u << I)) ? BorderColor[I] : (I == 3 ? 1.0f : 0.0f);
  return Result;
}

__attribute__((always_inline)) static FemeRTv4f32
femeRTImageBorderColor(const FemeRTImageDescriptor *Img,
                       const float BorderColor[4]) {
  FemeRTv4f32 Border = femeRTExpandBorderColorForFormat(
      BorderColor, Img->Format, Img->BorderComponentMask);
  if (!(Img->Flags & 64u)) // FEME_IMAGE_D3D_BORDER_CONVERSION.
    return Border;
  if (Img->Format == 13) // R8G8B8A8_UNORM; sRGB border colors stay linear.
    return femeRTUnpackR8G8B8A8Unorm(femeRTPackR8G8B8A8Unorm(Border));
  return Border;
}

// The integer-format (`_UINT`/`_SINT`) counterpart of
// `femeRTImageFormatComponentMask` above, covering exactly the format
// codes `femeRTUnpackImageTexelI32` itself decodes (the two switches
// necessarily differ, since the same numeric `Format` code means a
// different `VkFormat` in the two switches' respective float/int
// contexts -- e.g. code 1 is `R32_FLOAT` in the float switch above, but
// is never reached by this one, while code 5 (`R32_UINT`) is only
// meaningful here). An unrecognized format conservatively returns "all
// four present" (`0xf`), the same policy as the float-format switch's own
// default.
//
// Roadmap L125(v): needed by `femeRTExpandBorderColorForFormatI32` below,
// mirroring `femeRTImageFormatComponentMask`'s own role for the float
// path.
__attribute__((always_inline)) static uint32_t
femeRTImageFormatComponentMaskI32(uint32_t Format) {
  switch (Format) {
  case 5:  // R32_UINT
  case 9:  // R32_SINT
  case 87: // R8_UINT
  case 88: // R8_SINT
  case 96: // R16_UINT
  case 97: // R16_SINT
    return 0x1u; // R only.
  case 6:   // R32G32_UINT
  case 10:  // R32G32_SINT
  case 91:  // R8G8_UINT
  case 92:  // R8G8_SINT
  case 101: // R16G16_UINT
  case 102: // R16G16_SINT
    return 0x3u; // R, G.
  case 7:        // R32G32B32_UINT
  case 11:       // R32G32B32_SINT
    return 0x7u; // R, G, B.
  case 8:   // R32G32B32A32_UINT
  case 12:  // R32G32B32A32_SINT
  case 15:  // R8G8B8A8_UINT
  case 16:  // R8G8B8A8_SINT
  case 21:  // R16G16B16A16_UINT
  case 22:  // R16G16B16A16_SINT
  case 25:  // R10G10B10A2_UINT
  case 104: // R10G10B10A2_SINT
    return 0xfu; // R, G, B, A.
  default:
    return 0xfu;
  }
}

// (Roadmap L125(v)) The integer-sampled (`v4i32`) counterpart of
// `femeRTExpandBorderColorForFormat` above, used by every
// `femeCpuImage{Sample,Gather}*V4I32` `CLAMP_TO_BORDER` fallback in place
// of the fixed `{0, 0, 0, 1}` literal those functions used before this
// roadmap entry: `mapBorderColor` (Image.cpp) only ever bakes a `Sampler`'s
// `BorderColor[4]` to exactly `0.0f`/`1.0f` per component (this ICD
// advertises no `VK_EXT_custom_border_color`, so every `VkBorderColor`
// enumerator it accepts -- `..._TRANSPARENT_BLACK`/`..._OPAQUE_BLACK`/
// `..._OPAQUE_WHITE`, float or int variants alike -- is representable as a
// binary 0/1-per-channel pattern), so truncating that same already-baked
// float value to `int32_t` recovers the identical `VkClearColorValue`
// `int32[4]` an integer-sampled image's own border color would have,
// without needing any new integer-typed storage on `FemeRTSamplerDescriptor`
// itself. The result is then masked per `Format` via
// `femeRTImageFormatComponentMaskI32` (not the float-only
// `femeRTImageFormatComponentMask`, whose switch does not cover any
// `_UINT`/`_SINT` format code), since Vulkan's border-color "conversion to
// RGBA" rule (a component the image format doesn't store reads as a fixed
// `0`/`1`, not the border color's own nominal value for that channel)
// applies identically to an integer-sampled image.
__attribute__((always_inline)) static FemeRTv4i32
femeRTExpandBorderColorForFormatI32(const float BorderColor[4],
                                    uint32_t Format) {
  uint32_t Mask = femeRTImageFormatComponentMaskI32(Format);
  FemeRTv4i32 Result;
  for (int I = 0; I != 4; ++I)
    Result[I] =
        (Mask & (1u << I)) ? (int32_t)BorderColor[I] : (I == 3 ? 1 : 0);
  return Result;
}

// The integer border of \p Samp for an integer-sampled image of \p Format:
// the raw bits of an integer border color
// (`FEME_SAMPLER_INTEGER_BORDER_COLOR`), else the truncated float color.
__attribute__((always_inline)) static FemeRTv4i32
femeRTSamplerBorderI32(const FemeRTSamplerDescriptor *Samp, uint32_t Format) {
  if (!(Samp->Flags & 8u))
    return femeRTExpandBorderColorForFormatI32(Samp->BorderColor, Format);
  uint32_t Mask = femeRTImageFormatComponentMaskI32(Format);
  FemeRTv4i32 Result;
  for (int I = 0; I != 4; ++I) {
    int32_t Bits;
    __builtin_memcpy(&Bits, &Samp->BorderColor[I], sizeof(Bits));
    Result[I] = (Mask & (1u << I)) ? Bits : (I == 3 ? 1 : 0);
  }
  return Result;
}

__attribute__((always_inline)) static FemeRTv4f32
femeRTImageOOBValue(const FemeRTImageDescriptor *Img) {
  FemeRTv4f32 Zero = {0, 0, 0, 0};
  const float Border[4] = {0, 0, 0, 0};
  return Img->Data && (Img->Flags & 32u)
             ? femeRTExpandBorderColorForFormat(Border, Img->Format,
                                                Img->BorderComponentMask)
             : Zero;
}

__attribute__((always_inline)) static FemeRTv4i32
femeRTImageOOBValueI32(const FemeRTImageDescriptor *Img) {
  FemeRTv4i32 Zero = {0, 0, 0, 0};
  const float Border[4] = {0, 0, 0, 0};
  return Img->Data && (Img->Flags & 32u)
             ? femeRTExpandBorderColorForFormatI32(Border, Img->Format)
             : Zero;
}

// Decodes texel \p Odd of a packed 4:2:2 pixel-pair block: both texels share
// the block's red and blue bytes, each has its own green, and alpha is one.
__attribute__((noinline)) static FemeRTv4f32
femeRTUnpackPairTexel(uint32_t Format, const unsigned char *Ptr, uint32_t Odd) {
  // R8G8_B8G8 stores R, G0, B, G1; G8R8_G8B8 stores G0, R, G1, B.
  _Bool GreenFirst = Format == 137;
  unsigned R = Ptr[GreenFirst ? 1 : 0];
  unsigned B = Ptr[GreenFirst ? 3 : 2];
  unsigned G = Ptr[(GreenFirst ? 0 : 1) + (Odd ? 2 : 0)];
  FemeRTv4f32 V = {(float)R / 255.0f, (float)G / 255.0f, (float)B / 255.0f,
                   1.0f};
  return V;
}

// Reads one texel at integer coordinates `(X, Y)`, array layer `Layer`,
// sample `Sample`, of mip level `Level` of `Img`, or `BorderColor` if
// `UseBorder` is set (a `ClampToBorder` axis resolved out of range), or
// all-zero for any other unreadable access (no image bound, `Level` beyond
// `MipLayoutCount`, `Layer` at or beyond `Img->ArrayLayers`, an
// unrecognized format, or an access `femeRTImageFormatElementSize`/the mip
// layout's own `SizeInBytes` bound rejects) -- the same "out-of-range reads
// zero" rule buffers use (see "Bounds checking").
//
// Roadmap H7b-a: `Layer` selects one of `Img->ArrayLayers` array layers via
// `Layer * Layout->SlicePitch`, the same per-layer addressing
// `Image::texelPointer` (Image.cpp) and roadmap H7b's own descriptor-
// materialization widening already use -- a `TextureCube`/`TextureCubeArray`
// descriptor addresses its six-faces-per-array-element the identical way a
// plain `Texture2DArray` addresses its layers (see FeMeVulkanDesign.md's
// "cube(array) is a view-level addressing convention" note), so this one
// widening covers every arrayed 2D-shaped dimension uniformly. Every caller
// that reads a non-arrayed image (plain `Texture2D`) still passes a
// constant `0`, exactly like the roadmap F8c `Sample` parameter's own
// "every non-multisampled caller passes 0" convention.
//
// Roadmap F8b/F8c: a multisampled `Img` (`SampleCount > 1`) packs every
// sample of one texel contiguously (`Layout->SampleStride == ElemSize`, see
// Image.cpp's `computeSubresourceLayouts`), so stepping to the next texel
// along a row has to skip `SampleCount` samples, not one, and `Sample`
// (out of range for `Img->SampleCount`, the caller's responsibility to
// bound -- every caller today either passes a constant `0` or a
// `subpassLoad`-supplied index already checked against the bound
// attachment's own real sample count) selects which of those contiguous
// samples this fetch reads, via `Sample * Layout->SampleStride`.
//
// Roadmap L125(f): `ApplySwizzle` distinguishes the two Vulkan semantics
// this one shared helper serves -- a sampled-image fetch (`OpImageSample*`/
// `OpImageFetch`, reached only from the `femeRT{Sample,SampleCmp}*`
// family) has its image view's own `VkComponentMapping` applied to the
// texel per spec, while a storage-image load (`OpImageRead`, reached only
// from `feme.cpu.image.load.*`'s own `femeCpuImageLoad*` wrappers) must
// not be swizzled at all. Every `Sample*`/`SampleCmp*` caller passes `1`;
// every `Load*`-family caller passes `0`. The border branch above already
// only ever executes for a `Sample*`-family caller (`UseBorder` requires a
// real `VkSampler`'s addressing mode, never present for a `Load*` access),
// so gating it by the same flag is safe and never observably changes its
// already-CTS-verified L125(d)/(e) behavior.
__attribute__((noinline)) static FemeRTv4f32
femeRTFetchTexel2D(const FemeRTImageDescriptor *Img, uint32_t Level,
                   uint32_t Layer, int32_t X, int32_t Y, uint32_t Sample,
                   _Bool UseBorder, const float BorderColor[4],
                   _Bool ApplySwizzle) {
  femeRTAccumulateResidency(Img, Level, Layer, X, Y, 0);
  FemeRTv4f32 Zero = femeRTImageOOBValue(Img);
  if (UseBorder) {
    FemeRTv4f32 Border = femeRTImageBorderColor(Img, BorderColor);
    return ApplySwizzle ? femeRTApplyImageSwizzle(Border, Img->Swizzle)
                        : Border;
  }
  if (!Img->Data || Level >= Img->MipLayoutCount || Layer >= Img->ArrayLayers)
    return Zero;
  uint64_t ElemSize = femeRTImageFormatElementSize(Img->Format);
  if (ElemSize == 0)
    return Zero;
  const FemeRTImageSubresourceLayout *Layout = &Img->MipLayouts[Level];
  uint64_t TexelStride = Layout->SampleStride != 0
                             ? (uint64_t)Img->SampleCount * Layout->SampleStride
                             : ElemSize;
  _Bool Pair = Img->Format == 136 || Img->Format == 137;
  uint32_t PairOdd = 0;
  if (Pair) {
    PairOdd = (uint32_t)X & 1u;
    X >>= 1;
  }
  uint64_t SampleOffset = (uint64_t)Sample * Layout->SampleStride;
  uint64_t Offset = Layout->Offset + (uint64_t)Layer * Layout->SlicePitch +
                    (uint64_t)Y * Layout->RowPitch +
                    (uint64_t)X * TexelStride + SampleOffset;
  if (Offset + ElemSize > Img->SizeInBytes ||
      !femeRTValidateResourceAccess(Img->AccessGuard, Offset, ElemSize, 0))
    return Zero;
  _Alignas(16) unsigned char Scratch[16];
  const unsigned char *Ptr =
      femeRTReadImageTexel(Img, Offset, ElemSize, Scratch);
  if (!Ptr)
    return Zero;
  FemeRTv4f32 Texel = Pair ? femeRTUnpackPairTexel(Img->Format, Ptr, PairOdd)
                           : femeRTUnpackImageTexel(Img->Format, Ptr);
  return ApplySwizzle ? femeRTApplyImageSwizzle(Texel, Img->Swizzle) : Texel;
}

// The integer counterpart of `femeRTFetchTexel2D` above, for
// `feme.cpu.image.load.2d.v4i32` (roadmap E26). Takes no border color: an
// integer-channel image is only ever reached through `Load2D`/
// `OpImageFetch` (see ImageCalls.h's `Load2DI32` comment), which -- like
// its float counterpart -- addresses no sampler and therefore no address
// mode, so there is no `ClampToBorder` case to honor here either. Shares
// `femeRTFetchTexel2D`'s roadmap F8b multisample-stride fix and roadmap
// H7b-a array-layer widening (see that function's own comments). Takes a
// `Sample` operand (roadmap H19g), like `femeRTFetchTexel2D`'s own --
// `Sample` is `0` for every caller before this row (a single-sample image,
// or a caller with no per-sample index of its own). Roadmap L125(h) added
// the `ApplySwizzle` parameter, mirroring `femeRTFetchTexel2D`'s own
// L125(f) parameter of the same name and for the same reason: this helper
// is shared between `femeCpuImageSample*V4I32` (an `OpImageSample*`/
// `OpImageFetch`-lowered call, which must apply the image view's own
// `VkComponentMapping`) and `femeCpuImageLoad*V4I32` (an `OpImageRead`
// storage-image load, which must not) -- see `femeRTFetchTexel2D`'s own
// comment for the full rationale, identical here.
__attribute__((noinline)) static FemeRTv4i32
femeRTFetchTexel2DI32(const FemeRTImageDescriptor *Img, uint32_t Level,
                      uint32_t Layer, int32_t X, int32_t Y, uint32_t Sample,
                      _Bool ApplySwizzle) {
  femeRTAccumulateResidency(Img, Level, Layer, X, Y, 0);
  FemeRTv4i32 Zero = femeRTImageOOBValueI32(Img);
  if (!Img->Data || Level >= Img->MipLayoutCount || Layer >= Img->ArrayLayers)
    return Zero;
  uint64_t ElemSize = femeRTImageFormatElementSize(Img->Format);
  if (ElemSize == 0)
    return Zero;
  const FemeRTImageSubresourceLayout *Layout = &Img->MipLayouts[Level];
  uint64_t TexelStride = Layout->SampleStride != 0
                             ? (uint64_t)Img->SampleCount * Layout->SampleStride
                             : ElemSize;
  uint64_t SampleOffset = (uint64_t)Sample * Layout->SampleStride;
  uint64_t Offset = Layout->Offset + (uint64_t)Layer * Layout->SlicePitch +
                    (uint64_t)Y * Layout->RowPitch +
                    (uint64_t)X * TexelStride + SampleOffset;
  if (Offset + ElemSize > Img->SizeInBytes ||
      !femeRTValidateResourceAccess(Img->AccessGuard, Offset, ElemSize, 0))
    return Zero;
  _Alignas(16) unsigned char Scratch[16];
  const unsigned char *Ptr =
      femeRTReadImageTexel(Img, Offset, ElemSize, Scratch);
  if (!Ptr)
    return Zero;
  FemeRTv4i32 Texel = femeRTUnpackImageTexelI32(Img->Format, Ptr);
  return ApplySwizzle ? femeRTApplyImageSwizzleI32(Texel, Img->Swizzle)
                      : Texel;
}

// A border tap still checks the residency of the index-0 texel its
// address resolved to, matching stock WARP.
__attribute__((always_inline)) static FemeRTv4i32
femeRTResidentBorderI32(const FemeRTImageDescriptor *Img, uint32_t Level,
                        uint32_t Layer, int32_t X, int32_t Y,
                        FemeRTv4i32 Border) {
  femeRTAccumulateResidency(Img, Level, Layer, X, Y, 0);
  return Border;
}

// Writes \p Texel to the texel at integer coordinates `(X, Y)`, mip level
// 0, array layer 0, sample 0 of \p Img -- the write-side mirror of
// `femeRTFetchTexel2D` above, for `feme.cpu.image.store.2d.v4f32` (roadmap
// H19a). Scoped to a plain, non-arrayed, single-sample storage image (see
// `classifyStorageImage2DHandle`'s own comment, `SPIRVResourceLowering.cpp`),
// so unlike `femeRTFetchTexel2D` there is no `Level`/`Layer`/`Sample`
// parameter to take -- every write this row's own shader-side lowering
// produces addresses exactly one image, one mip, one layer, one sample. A
// write past the image's own bounds, an unrecognized format
// (`femeRTImageFormatElementSize` returning 0), or an empty (never bound)
// descriptor is silently dropped rather than trapping, mirroring
// `femeRTFetchTexel2D`'s own out-of-range read returning zero rather than
// erroring.
__attribute__((always_inline)) static void
femeRTStoreTexel2D(const FemeRTImageDescriptor *Img, int32_t X, int32_t Y,
                   FemeRTv4f32 Texel) {
  if (!Img->Data || Img->MipLayoutCount == 0 || Img->ArrayLayers == 0)
    return;
  if (X < 0 || Y < 0 || (uint32_t)X >= Img->Width || (uint32_t)Y >= Img->Height)
    return;
  uint64_t ElemSize = femeRTImageFormatElementSize(Img->Format);
  if (ElemSize == 0)
    return;
  const FemeRTImageSubresourceLayout *Layout = &Img->MipLayouts[0];
  uint64_t TexelStride = Layout->SampleStride != 0
                             ? (uint64_t)Img->SampleCount * Layout->SampleStride
                             : ElemSize;
  uint64_t Offset =
      Layout->Offset + (uint64_t)Y * Layout->RowPitch + (uint64_t)X * TexelStride;
  if (Offset + ElemSize > Img->SizeInBytes ||
      !femeRTValidateResourceAccess(Img->AccessGuard, Offset, ElemSize, 0))
    return;
  unsigned char *Ptr = (unsigned char *)Img->Data + Offset;
  femeRTPackImageTexel(Img->Format, Ptr, Texel);
}

// The integer counterpart of `femeRTStoreTexel2D` above, for
// `feme.cpu.image.store.2d.v4i32` (roadmap H19a).
__attribute__((always_inline)) static void
femeRTStoreTexel2DI32(const FemeRTImageDescriptor *Img, int32_t X, int32_t Y,
                      FemeRTv4i32 Texel) {
  if (!Img->Data || Img->MipLayoutCount == 0 || Img->ArrayLayers == 0)
    return;
  if (X < 0 || Y < 0 || (uint32_t)X >= Img->Width || (uint32_t)Y >= Img->Height)
    return;
  uint64_t ElemSize = femeRTImageFormatElementSize(Img->Format);
  if (ElemSize == 0)
    return;
  const FemeRTImageSubresourceLayout *Layout = &Img->MipLayouts[0];
  uint64_t TexelStride = Layout->SampleStride != 0
                             ? (uint64_t)Img->SampleCount * Layout->SampleStride
                             : ElemSize;
  uint64_t Offset =
      Layout->Offset + (uint64_t)Y * Layout->RowPitch + (uint64_t)X * TexelStride;
  if (Offset + ElemSize > Img->SizeInBytes ||
      !femeRTValidateResourceAccess(Img->AccessGuard, Offset, ElemSize, 0))
    return;
  unsigned char *Ptr = (unsigned char *)Img->Data + Offset;
  femeRTPackTypedTexelI32(Img->Format, Ptr, Texel, Img->Flags);
}

// Bounds-checked address helper for `feme.cpu.image.atomic.*.2d.i32`
// (roadmap H8v): shares `femeRTStoreTexel2DI32`'s own layer-0/mip-0/
// sample-0 addressing, but returns a raw `int32_t *` into the image's own
// backing store rather than packing a texel value through it, since a real
// atomic (`__atomic_fetch_add`/etc.) needs a genuine pointer to operate on
// directly -- unlike an ordinary store, which only ever needs to write
// through the address once. Additionally rejects any format whose element
// size isn't exactly 4 bytes: SPIR-V (and this project's own
// `hasOnlySupportedStorageImageUses`, `SPIRVResourceLowering.cpp`) only
// ever allows an image atomic against a single-32-bit-scalar storage
// image format (`R32_SINT`/`R32_UINT`), so every other format is
// unreachable here in practice, but the check is kept as defense in depth
// (mirroring every other `femeRT*` helper's own habit of failing safe on
// an unexpected shape rather than assuming the caller validated it).
// Returns `NULL` on any failure, exactly like every other `femeRT*` helper
// that can fail (see `femeRTFetchTexel2DI32`'s own `NULL`-descriptor
// check).
__attribute__((always_inline)) static int32_t *
femeRTAtomicTexelAddress2D(const FemeRTImageDescriptor *Img, int32_t X,
                          int32_t Y) {
  if (!Img->Data || Img->MipLayoutCount == 0 || Img->ArrayLayers == 0)
    return (int32_t *)0;
  if (X < 0 || Y < 0 || (uint32_t)X >= Img->Width || (uint32_t)Y >= Img->Height)
    return (int32_t *)0;
  uint64_t ElemSize = femeRTImageFormatElementSize(Img->Format);
  if (ElemSize != sizeof(int32_t))
    return (int32_t *)0;
  const FemeRTImageSubresourceLayout *Layout = &Img->MipLayouts[0];
  uint64_t TexelStride = Layout->SampleStride != 0
                             ? (uint64_t)Img->SampleCount * Layout->SampleStride
                             : ElemSize;
  uint64_t Offset =
      Layout->Offset + (uint64_t)Y * Layout->RowPitch + (uint64_t)X * TexelStride;
  if (Offset + ElemSize > Img->SizeInBytes ||
      !femeRTValidateResourceAccess(Img->AccessGuard, Offset, ElemSize, 0))
    return (int32_t *)0;
  return (int32_t *)((unsigned char *)Img->Data + Offset);
}

// The plain-1D counterpart of `femeRTAtomicTexelAddress2D` above, for
// `feme.cpu.image.atomic.*.1d.i32` (roadmap L244): a thin wrapper with
// `Y == 0`, mirroring `femeRTStoreTexel1D`'s own identical reuse of the 2D
// address/store helper.
__attribute__((always_inline)) static int32_t *
femeRTAtomicTexelAddress1D(const FemeRTImageDescriptor *Img, int32_t X) {
  return femeRTAtomicTexelAddress2D(Img, X, /*Y=*/0);
}

// The arrayed counterpart of `femeRTAtomicTexelAddress2D` above, for
// `feme.cpu.image.atomic.*.2darray.i32` (roadmap L244): shares
// `femeRTStoreTexel2DArray`'s own per-layer addressing
// (`Layer * Layout->SlicePitch`), but returns a raw `int32_t *` rather
// than packing a texel value through it, exactly like
// `femeRTAtomicTexelAddress2D`'s own relationship to `femeRTStoreTexel2D`.
// Also serves a genuine storage cube array's own atomic (roadmap L232's
// `StorageCubeArray` shape): its already-flattened `layer * 6 + face`
// value is passed as \p Layer unchanged, needing no dedicated address
// helper of its own -- identical to `femeRTStoreTexel2DArray`'s own reuse
// for that shape (`SPIRVResourceLowering.cpp`'s store-dispatch switch).
__attribute__((always_inline)) static int32_t *
femeRTAtomicTexelAddress2DArray(const FemeRTImageDescriptor *Img, int32_t X,
                               int32_t Y, uint32_t Layer) {
  if (!Img->Data || Img->MipLayoutCount == 0 || Layer >= Img->ArrayLayers)
    return (int32_t *)0;
  if (X < 0 || Y < 0 || (uint32_t)X >= Img->Width || (uint32_t)Y >= Img->Height)
    return (int32_t *)0;
  uint64_t ElemSize = femeRTImageFormatElementSize(Img->Format);
  if (ElemSize != sizeof(int32_t))
    return (int32_t *)0;
  const FemeRTImageSubresourceLayout *Layout = &Img->MipLayouts[0];
  uint64_t Offset = Layout->Offset + (uint64_t)Layer * Layout->SlicePitch +
                    (uint64_t)Y * Layout->RowPitch + (uint64_t)X * ElemSize;
  if (Offset + ElemSize > Img->SizeInBytes ||
      !femeRTValidateResourceAccess(Img->AccessGuard, Offset, ElemSize, 0))
    return (int32_t *)0;
  return (int32_t *)((unsigned char *)Img->Data + Offset);
}

// The arrayed-1D counterpart of `femeRTAtomicTexelAddress1D` above, for
// `feme.cpu.image.atomic.*.1darray.i32` (roadmap L244): a thin wrapper
// over `femeRTAtomicTexelAddress2DArray` with `Y == 0`, mirroring
// `femeRTStoreTexel1DArray`'s own identical reuse of the 2D-array
// address/store helper.
__attribute__((always_inline)) static int32_t *
femeRTAtomicTexelAddress1DArray(const FemeRTImageDescriptor *Img, int32_t X,
                               uint32_t Layer) {
  return femeRTAtomicTexelAddress2DArray(Img, X, /*Y=*/0, Layer);
}

// The plain-3D counterpart of `femeRTAtomicTexelAddress2D` above, for
// `feme.cpu.image.atomic.*.3d.i32` (roadmap L244): shares
// `femeRTStoreTexel3D`'s own depth-extent bounds check (`Img->Depth`
// directly, always mip level 0 -- see that function's own comment), but
// returns a raw `int32_t *` rather than packing a texel value through it.
__attribute__((always_inline)) static int32_t *
femeRTAtomicTexelAddress3D(const FemeRTImageDescriptor *Img, int32_t X,
                          int32_t Y, int32_t Z) {
  if (!Img->Data || Img->MipLayoutCount == 0)
    return (int32_t *)0;
  if (X < 0 || Y < 0 || Z < 0 || (uint32_t)X >= Img->Width ||
      (uint32_t)Y >= Img->Height || (uint32_t)Z >= Img->Depth)
    return (int32_t *)0;
  uint32_t Slice = femeRTImageDepthCoordinate(Img, 0, Z);
  if (Slice == UINT32_MAX)
    return (int32_t *)0;
  uint64_t ElemSize = femeRTImageFormatElementSize(Img->Format);
  if (ElemSize != sizeof(int32_t))
    return (int32_t *)0;
  const FemeRTImageSubresourceLayout *Layout = &Img->MipLayouts[0];
  uint64_t Offset = Layout->Offset + (uint64_t)Slice * Layout->SlicePitch +
                    (uint64_t)Y * Layout->RowPitch + (uint64_t)X * ElemSize;
  if (Offset + ElemSize > Img->SizeInBytes ||
      !femeRTValidateResourceAccess(Img->AccessGuard, Offset, ElemSize, 0))
    return (int32_t *)0;
  return (int32_t *)((unsigned char *)Img->Data + Offset);
}

// The multisampled-2D counterpart of `femeRTAtomicTexelAddress2D` above, for
// `feme.cpu.image.atomic.*.2dms.i32` (roadmap L415): shares
// `femeRTStoreTexel2DMS`'s own per-sample addressing (`Sample *
// Layout->SampleStride`), but returns a raw `int32_t *` rather than
// packing a texel value through it, exactly like
// `femeRTAtomicTexelAddress2D`'s own relationship to `femeRTStoreTexel2D`.
// `Sample >= Img->SampleCount` returns `NULL`, mirroring
// `femeRTStoreTexel2DMS`'s own out-of-bounds handling.
__attribute__((always_inline)) static int32_t *
femeRTAtomicTexelAddress2DMS(const FemeRTImageDescriptor *Img, int32_t X,
                             int32_t Y, uint32_t Sample) {
  if (!Img->Data || Img->MipLayoutCount == 0 || Img->ArrayLayers == 0 ||
      Sample >= Img->SampleCount)
    return (int32_t *)0;
  if (X < 0 || Y < 0 || (uint32_t)X >= Img->Width || (uint32_t)Y >= Img->Height)
    return (int32_t *)0;
  uint64_t ElemSize = femeRTImageFormatElementSize(Img->Format);
  if (ElemSize != sizeof(int32_t))
    return (int32_t *)0;
  const FemeRTImageSubresourceLayout *Layout = &Img->MipLayouts[0];
  uint64_t TexelStride = Layout->SampleStride != 0
                             ? (uint64_t)Img->SampleCount * Layout->SampleStride
                             : ElemSize;
  uint64_t SampleOffset = (uint64_t)Sample * Layout->SampleStride;
  uint64_t Offset = Layout->Offset + (uint64_t)Y * Layout->RowPitch +
                    (uint64_t)X * TexelStride + SampleOffset;
  if (Offset + ElemSize > Img->SizeInBytes ||
      !femeRTValidateResourceAccess(Img->AccessGuard, Offset, ElemSize, 0))
    return (int32_t *)0;
  return (int32_t *)((unsigned char *)Img->Data + Offset);
}

// The arrayed-*and*-multisampled counterpart of `femeRTAtomicTexelAddress2D`
// above, for `feme.cpu.image.atomic.*.2darrayms.i32` (roadmap L415):
// shares `femeRTStoreTexel2DArrayMS`'s own combined per-layer
// (`Layer * Layout->SlicePitch`) and per-sample
// (`Sample * Layout->SampleStride`) addressing, but returns a raw
// `int32_t *` rather than packing a texel value through it. `Layer >=
// Img->ArrayLayers` or `Sample >= Img->SampleCount` returns `NULL`,
// mirroring `femeRTStoreTexel2DArrayMS`'s own out-of-bounds handling.
__attribute__((always_inline)) static int32_t *
femeRTAtomicTexelAddress2DArrayMS(const FemeRTImageDescriptor *Img, int32_t X,
                                  int32_t Y, uint32_t Layer, uint32_t Sample) {
  if (!Img->Data || Img->MipLayoutCount == 0 || Layer >= Img->ArrayLayers ||
      Sample >= Img->SampleCount)
    return (int32_t *)0;
  if (X < 0 || Y < 0 || (uint32_t)X >= Img->Width || (uint32_t)Y >= Img->Height)
    return (int32_t *)0;
  uint64_t ElemSize = femeRTImageFormatElementSize(Img->Format);
  if (ElemSize != sizeof(int32_t))
    return (int32_t *)0;
  const FemeRTImageSubresourceLayout *Layout = &Img->MipLayouts[0];
  uint64_t TexelStride = Layout->SampleStride != 0
                             ? (uint64_t)Img->SampleCount * Layout->SampleStride
                             : ElemSize;
  uint64_t SampleOffset = (uint64_t)Sample * Layout->SampleStride;
  uint64_t Offset = Layout->Offset + (uint64_t)Layer * Layout->SlicePitch +
                    (uint64_t)Y * Layout->RowPitch +
                    (uint64_t)X * TexelStride + SampleOffset;
  if (Offset + ElemSize > Img->SizeInBytes ||
      !femeRTValidateResourceAccess(Img->AccessGuard, Offset, ElemSize, 0))
    return (int32_t *)0;
  return (int32_t *)((unsigned char *)Img->Data + Offset);
}

// The arrayed counterpart of `femeRTStoreTexel2D` above, for
// `feme.cpu.image.store.2darray.v4f32` (roadmap H19b): writes \p Texel to
// the texel at integer coordinates `(X, Y)`, array layer \p Layer, mip
// level 0, sample 0 of \p Img, addressing the layer via
// `Layer * Layout->SlicePitch` -- the same per-layer addressing
// `femeRTFetchTexel2D`'s own roadmap H7b-a widening already uses on the
// read side. `Layer >= Img->ArrayLayers` is silently dropped, mirroring
// `femeRTStoreTexel2D`'s own out-of-bounds-X/Y handling.
__attribute__((always_inline)) static void
femeRTStoreTexel2DArray(const FemeRTImageDescriptor *Img, int32_t X, int32_t Y,
                        uint32_t Layer, FemeRTv4f32 Texel) {
  if (!Img->Data || Img->MipLayoutCount == 0 || Layer >= Img->ArrayLayers)
    return;
  if (X < 0 || Y < 0 || (uint32_t)X >= Img->Width || (uint32_t)Y >= Img->Height)
    return;
  uint64_t ElemSize = femeRTImageFormatElementSize(Img->Format);
  if (ElemSize == 0)
    return;
  const FemeRTImageSubresourceLayout *Layout = &Img->MipLayouts[0];
  uint64_t TexelStride = Layout->SampleStride != 0
                             ? (uint64_t)Img->SampleCount * Layout->SampleStride
                             : ElemSize;
  uint64_t Offset = Layout->Offset + (uint64_t)Layer * Layout->SlicePitch +
                    (uint64_t)Y * Layout->RowPitch + (uint64_t)X * TexelStride;
  if (Offset + ElemSize > Img->SizeInBytes ||
      !femeRTValidateResourceAccess(Img->AccessGuard, Offset, ElemSize, 0))
    return;
  unsigned char *Ptr = (unsigned char *)Img->Data + Offset;
  femeRTPackImageTexel(Img->Format, Ptr, Texel);
}

// The integer counterpart of `femeRTStoreTexel2DArray` above, for
// `feme.cpu.image.store.2darray.v4i32` (roadmap H19b).
__attribute__((always_inline)) static void
femeRTStoreTexel2DArrayI32(const FemeRTImageDescriptor *Img, int32_t X,
                          int32_t Y, uint32_t Layer, FemeRTv4i32 Texel) {
  if (!Img->Data || Img->MipLayoutCount == 0 || Layer >= Img->ArrayLayers)
    return;
  if (X < 0 || Y < 0 || (uint32_t)X >= Img->Width || (uint32_t)Y >= Img->Height)
    return;
  uint64_t ElemSize = femeRTImageFormatElementSize(Img->Format);
  if (ElemSize == 0)
    return;
  const FemeRTImageSubresourceLayout *Layout = &Img->MipLayouts[0];
  uint64_t TexelStride = Layout->SampleStride != 0
                             ? (uint64_t)Img->SampleCount * Layout->SampleStride
                             : ElemSize;
  uint64_t Offset = Layout->Offset + (uint64_t)Layer * Layout->SlicePitch +
                    (uint64_t)Y * Layout->RowPitch + (uint64_t)X * TexelStride;
  if (Offset + ElemSize > Img->SizeInBytes ||
      !femeRTValidateResourceAccess(Img->AccessGuard, Offset, ElemSize, 0))
    return;
  unsigned char *Ptr = (unsigned char *)Img->Data + Offset;
  femeRTPackTypedTexelI32(Img->Format, Ptr, Texel, Img->Flags);
}

// The multisampled counterpart of `femeRTStoreTexel2D` above, for
// `feme.cpu.image.store.2dms.v4f32` (roadmap H19g): writes \p Texel to the
// texel at integer coordinates `(X, Y)`, sample \p Sample, mip level 0 of
// \p Img -- a plain (non-arrayed) multisampled 2D storage image. Addresses
// the sample via `Sample * Layout->SampleStride`, the same per-sample
// addressing `femeRTFetchTexel2D`'s own roadmap F8c widening already uses
// on the read side (see that function's own comment for why
// `Layout->SampleStride` is populated for every multisampled image by
// `computeSubresourceLayouts`, `Image.cpp`). `Sample >= Img->SampleCount`
// is silently dropped, mirroring `femeRTStoreTexel2D`'s own
// out-of-bounds-X/Y handling.
__attribute__((always_inline)) static void
femeRTStoreTexel2DMS(const FemeRTImageDescriptor *Img, int32_t X, int32_t Y,
                    uint32_t Sample, FemeRTv4f32 Texel) {
  if (!Img->Data || Img->MipLayoutCount == 0 || Img->ArrayLayers == 0 ||
      Sample >= Img->SampleCount)
    return;
  if (X < 0 || Y < 0 || (uint32_t)X >= Img->Width || (uint32_t)Y >= Img->Height)
    return;
  uint64_t ElemSize = femeRTImageFormatElementSize(Img->Format);
  if (ElemSize == 0)
    return;
  const FemeRTImageSubresourceLayout *Layout = &Img->MipLayouts[0];
  uint64_t TexelStride = Layout->SampleStride != 0
                             ? (uint64_t)Img->SampleCount * Layout->SampleStride
                             : ElemSize;
  uint64_t SampleOffset = (uint64_t)Sample * Layout->SampleStride;
  uint64_t Offset = Layout->Offset + (uint64_t)Y * Layout->RowPitch +
                    (uint64_t)X * TexelStride + SampleOffset;
  if (Offset + ElemSize > Img->SizeInBytes ||
      !femeRTValidateResourceAccess(Img->AccessGuard, Offset, ElemSize, 0))
    return;
  unsigned char *Ptr = (unsigned char *)Img->Data + Offset;
  femeRTPackImageTexel(Img->Format, Ptr, Texel);
}

// The integer counterpart of `femeRTStoreTexel2DMS` above, for
// `feme.cpu.image.store.2dms.v4i32` (roadmap H19g).
__attribute__((always_inline)) static void
femeRTStoreTexel2DMSI32(const FemeRTImageDescriptor *Img, int32_t X, int32_t Y,
                       uint32_t Sample, FemeRTv4i32 Texel) {
  if (!Img->Data || Img->MipLayoutCount == 0 || Img->ArrayLayers == 0 ||
      Sample >= Img->SampleCount)
    return;
  if (X < 0 || Y < 0 || (uint32_t)X >= Img->Width || (uint32_t)Y >= Img->Height)
    return;
  uint64_t ElemSize = femeRTImageFormatElementSize(Img->Format);
  if (ElemSize == 0)
    return;
  const FemeRTImageSubresourceLayout *Layout = &Img->MipLayouts[0];
  uint64_t TexelStride = Layout->SampleStride != 0
                             ? (uint64_t)Img->SampleCount * Layout->SampleStride
                             : ElemSize;
  uint64_t SampleOffset = (uint64_t)Sample * Layout->SampleStride;
  uint64_t Offset = Layout->Offset + (uint64_t)Y * Layout->RowPitch +
                    (uint64_t)X * TexelStride + SampleOffset;
  if (Offset + ElemSize > Img->SizeInBytes ||
      !femeRTValidateResourceAccess(Img->AccessGuard, Offset, ElemSize, 0))
    return;
  unsigned char *Ptr = (unsigned char *)Img->Data + Offset;
  femeRTPackTypedTexelI32(Img->Format, Ptr, Texel, Img->Flags);
}

// The arrayed-*and*-multisampled counterpart of `femeRTStoreTexel2D`
// above, for `feme.cpu.image.store.2darrayms.v4f32` (roadmap H19m): writes
// \p Texel to the texel at integer coordinates `(X, Y)`, array layer
// \p Layer, sample \p Sample, mip level 0 of \p Img -- combining
// `femeRTStoreTexel2DArray`'s own per-layer addressing and
// `femeRTStoreTexel2DMS`'s own per-sample addressing in one offset, the
// same combined formula `femeRTFetchTexel2D`'s own independent `Layer`/
// `Sample` parameters already compute on the read side (see that
// function's own comment). `Layer >= Img->ArrayLayers` or
// `Sample >= Img->SampleCount` is silently dropped, mirroring
// `femeRTStoreTexel2DArray`/`femeRTStoreTexel2DMS`'s own out-of-bounds
// handling.
__attribute__((always_inline)) static void
femeRTStoreTexel2DArrayMS(const FemeRTImageDescriptor *Img, int32_t X,
                         int32_t Y, uint32_t Layer, uint32_t Sample,
                         FemeRTv4f32 Texel) {
  if (!Img->Data || Img->MipLayoutCount == 0 || Layer >= Img->ArrayLayers ||
      Sample >= Img->SampleCount)
    return;
  if (X < 0 || Y < 0 || (uint32_t)X >= Img->Width || (uint32_t)Y >= Img->Height)
    return;
  uint64_t ElemSize = femeRTImageFormatElementSize(Img->Format);
  if (ElemSize == 0)
    return;
  const FemeRTImageSubresourceLayout *Layout = &Img->MipLayouts[0];
  uint64_t TexelStride = Layout->SampleStride != 0
                             ? (uint64_t)Img->SampleCount * Layout->SampleStride
                             : ElemSize;
  uint64_t SampleOffset = (uint64_t)Sample * Layout->SampleStride;
  uint64_t Offset = Layout->Offset + (uint64_t)Layer * Layout->SlicePitch +
                    (uint64_t)Y * Layout->RowPitch +
                    (uint64_t)X * TexelStride + SampleOffset;
  if (Offset + ElemSize > Img->SizeInBytes ||
      !femeRTValidateResourceAccess(Img->AccessGuard, Offset, ElemSize, 0))
    return;
  unsigned char *Ptr = (unsigned char *)Img->Data + Offset;
  femeRTPackImageTexel(Img->Format, Ptr, Texel);
}

// The integer counterpart of `femeRTStoreTexel2DArrayMS` above, for
// `feme.cpu.image.store.2darrayms.v4i32` (roadmap H19m).
__attribute__((always_inline)) static void
femeRTStoreTexel2DArrayMSI32(const FemeRTImageDescriptor *Img, int32_t X,
                            int32_t Y, uint32_t Layer, uint32_t Sample,
                            FemeRTv4i32 Texel) {
  if (!Img->Data || Img->MipLayoutCount == 0 || Layer >= Img->ArrayLayers ||
      Sample >= Img->SampleCount)
    return;
  if (X < 0 || Y < 0 || (uint32_t)X >= Img->Width || (uint32_t)Y >= Img->Height)
    return;
  uint64_t ElemSize = femeRTImageFormatElementSize(Img->Format);
  if (ElemSize == 0)
    return;
  const FemeRTImageSubresourceLayout *Layout = &Img->MipLayouts[0];
  uint64_t TexelStride = Layout->SampleStride != 0
                             ? (uint64_t)Img->SampleCount * Layout->SampleStride
                             : ElemSize;
  uint64_t SampleOffset = (uint64_t)Sample * Layout->SampleStride;
  uint64_t Offset = Layout->Offset + (uint64_t)Layer * Layout->SlicePitch +
                    (uint64_t)Y * Layout->RowPitch +
                    (uint64_t)X * TexelStride + SampleOffset;
  if (Offset + ElemSize > Img->SizeInBytes ||
      !femeRTValidateResourceAccess(Img->AccessGuard, Offset, ElemSize, 0))
    return;
  unsigned char *Ptr = (unsigned char *)Img->Data + Offset;
  femeRTPackTypedTexelI32(Img->Format, Ptr, Texel, Img->Flags);
}

// The plain-1D counterpart of `femeRTFetchTexel2D` above, for
// `feme.cpu.image.load.1d.v4f32` (roadmap H19c). A 1D image's own
// `computeSubresourceLayouts` (Image.cpp) always produces `Height == 1`,
// so `RowPitch`/`SlicePitch` already collapse such that passing `Y == 0`
// straight through to the existing 2D fetch produces the correct byte
// offset -- no new addressing math is needed, just a thin wrapper with a
// narrower (X-only) coordinate.
__attribute__((always_inline)) static FemeRTv4f32
femeRTFetchTexel1D(const FemeRTImageDescriptor *Img, uint32_t Level,
                   int32_t X, uint32_t Sample, _Bool UseBorder,
                   const float BorderColor[4], _Bool ApplySwizzle) {
  return femeRTFetchTexel2D(Img, Level, /*Layer=*/0, X, /*Y=*/0, Sample,
                            UseBorder, BorderColor, ApplySwizzle);
}

// The integer counterpart of `femeRTFetchTexel1D` above, for
// `feme.cpu.image.load.1d.v4i32` (roadmap H19c). Roadmap L125(h) added
// the `ApplySwizzle` parameter, forwarded straight through to
// `femeRTFetchTexel2DI32` -- see that function's own comment.
__attribute__((always_inline)) static FemeRTv4i32
femeRTFetchTexel1DI32(const FemeRTImageDescriptor *Img, uint32_t Level,
                      int32_t X, _Bool ApplySwizzle) {
  return femeRTFetchTexel2DI32(Img, Level, /*Layer=*/0, X, /*Y=*/0,
                               /*Sample=*/0, ApplySwizzle);
}

// The plain-1D counterpart of `femeRTStoreTexel2D` above, for
// `feme.cpu.image.store.1d.v4f32` (roadmap H19c) -- see
// `femeRTFetchTexel1D`'s own comment for why `Y == 0` is a correct thin
// wrapper rather than a new addressing formula.
__attribute__((always_inline)) static void
femeRTStoreTexel1D(const FemeRTImageDescriptor *Img, int32_t X,
                   FemeRTv4f32 Texel) {
  femeRTStoreTexel2D(Img, X, /*Y=*/0, Texel);
}

// The integer counterpart of `femeRTStoreTexel1D` above, for
// `feme.cpu.image.store.1d.v4i32` (roadmap H19c).
__attribute__((always_inline)) static void
femeRTStoreTexel1DI32(const FemeRTImageDescriptor *Img, int32_t X,
                      FemeRTv4i32 Texel) {
  femeRTStoreTexel2DI32(Img, X, /*Y=*/0, Texel);
}

// The arrayed-1D counterpart of `femeRTFetchTexel1D` above, for
// `feme.cpu.image.load.1darray.v4f32` (roadmap H19e). Unlike `Plain1D`,
// this cannot wrap the non-arrayed `femeRTFetchTexel2D` call with
// `Layer == 0` -- it instead passes `Layer` straight through to
// `femeRTFetchTexel2D`'s own array-layer parameter (already present on
// every 2D fetch, plain or arrayed, since a plain 2D image is simply an
// arrayed one with `ArrayLayers == 1`), with `Y == 0` for the same reason
// `femeRTFetchTexel1D` passes it: a 1D(-array) image's own
// `computeSubresourceLayouts` (Image.cpp) always produces `Height == 1`.
__attribute__((always_inline)) static FemeRTv4f32
femeRTFetchTexel1DArray(const FemeRTImageDescriptor *Img, uint32_t Level,
                        int32_t X, uint32_t Layer, uint32_t Sample,
                        _Bool UseBorder, const float BorderColor[4],
                        _Bool ApplySwizzle) {
  return femeRTFetchTexel2D(Img, Level, Layer, X, /*Y=*/0, Sample, UseBorder,
                            BorderColor, ApplySwizzle);
}

// The integer counterpart of `femeRTFetchTexel1DArray` above, for
// `feme.cpu.image.load.1darray.v4i32` (roadmap H19e). Roadmap L125(h)
// added the `ApplySwizzle` parameter, forwarded straight through to
// `femeRTFetchTexel2DI32` -- see that function's own comment.
__attribute__((always_inline)) static FemeRTv4i32
femeRTFetchTexel1DArrayI32(const FemeRTImageDescriptor *Img, uint32_t Level,
                          int32_t X, uint32_t Layer, _Bool ApplySwizzle) {
  return femeRTFetchTexel2DI32(Img, Level, Layer, X, /*Y=*/0, /*Sample=*/0,
                               ApplySwizzle);
}

// The arrayed-1D counterpart of `femeRTStoreTexel1D` above, for
// `feme.cpu.image.store.1darray.v4f32` (roadmap H19e) -- a thin wrapper
// over the existing `femeRTStoreTexel2DArray` with `Y == 0`, mirroring
// `femeRTFetchTexel1DArray`'s own reuse of the 2D fetch's array-layer
// parameter.
__attribute__((always_inline)) static void
femeRTStoreTexel1DArray(const FemeRTImageDescriptor *Img, int32_t X,
                        uint32_t Layer, FemeRTv4f32 Texel) {
  femeRTStoreTexel2DArray(Img, X, /*Y=*/0, Layer, Texel);
}

// The integer counterpart of `femeRTStoreTexel1DArray` above, for
// `feme.cpu.image.store.1darray.v4i32` (roadmap H19e).
__attribute__((always_inline)) static void
femeRTStoreTexel1DArrayI32(const FemeRTImageDescriptor *Img, int32_t X,
                          uint32_t Layer, FemeRTv4i32 Texel) {
  femeRTStoreTexel2DArrayI32(Img, X, /*Y=*/0, Layer, Texel);
}

// The plain-3D counterpart of `femeRTFetchTexel2D` above, for
// `feme.cpu.image.load.3d.v4f32` (roadmap H19c). The byte-offset formula
// is identical to `femeRTFetchTexel2D`'s own array-layer addressing
// (`Z * Layout->SlicePitch`), but the bounds check is not: a real 3D
// image's own `ArrayLayers` is always `1` per the Vulkan spec
// (`VkImageCreateInfo.arrayLayers` must be 1 for `VK_IMAGE_TYPE_3D`), so
// the real per-mip depth extent to check `Z` against is instead
// `max(1, Img->Depth >> Level)` -- mirroring `Image.cpp`'s own
// `computeSubresourceLayouts`' identical `LevelDepth` calculation -- which
// is why this cannot be a thin wrapper around `femeRTFetchTexel2D` the way
// `femeRTFetchTexel1D` above is.
__attribute__((always_inline)) static FemeRTv4f32
femeRTFetchTexel3D(const FemeRTImageDescriptor *Img, uint32_t Level,
                   int32_t X, int32_t Y, int32_t Z, _Bool UseBorder,
                   const float BorderColor[4], _Bool ApplySwizzle) {
  femeRTAccumulateResidency(Img, Level, /*Layer=*/0, X, Y,
                            Z < 0 ? Z : Z + (int32_t)Img->FirstDepthSlice);
  FemeRTv4f32 Zero = femeRTImageOOBValue(Img);
  if (UseBorder) {
    FemeRTv4f32 Border = femeRTImageBorderColor(Img, BorderColor);
    return ApplySwizzle ? femeRTApplyImageSwizzle(Border, Img->Swizzle)
                        : Border;
  }
  if (!Img->Data || Level >= Img->MipLayoutCount || Z < 0)
    return Zero;
  uint32_t Slice = femeRTImageDepthCoordinate(Img, Level, Z);
  if (Slice == UINT32_MAX)
    return Zero;
  uint64_t ElemSize = femeRTImageFormatElementSize(Img->Format);
  if (ElemSize == 0)
    return Zero;
  const FemeRTImageSubresourceLayout *Layout = &Img->MipLayouts[Level];
  uint64_t Offset = Layout->Offset + (uint64_t)Slice * Layout->SlicePitch +
                    (uint64_t)Y * Layout->RowPitch + (uint64_t)X * ElemSize;
  if (Offset + ElemSize > Img->SizeInBytes ||
      !femeRTValidateResourceAccess(Img->AccessGuard, Offset, ElemSize, 0))
    return Zero;
  _Alignas(16) unsigned char Scratch[16];
  const unsigned char *Ptr =
      femeRTReadImageTexel(Img, Offset, ElemSize, Scratch);
  if (!Ptr)
    return Zero;
  FemeRTv4f32 Texel = femeRTUnpackImageTexel(Img->Format, Ptr);
  return ApplySwizzle ? femeRTApplyImageSwizzle(Texel, Img->Swizzle) : Texel;
}

// The integer counterpart of `femeRTFetchTexel3D` above, for
// `feme.cpu.image.load.3d.v4i32` (roadmap H19c). Roadmap L125(h) added
// the `ApplySwizzle` parameter -- see `femeRTFetchTexel2DI32`'s own
// comment for the shared-helper rationale.
__attribute__((always_inline)) static FemeRTv4i32
femeRTFetchTexel3DI32(const FemeRTImageDescriptor *Img, uint32_t Level,
                      int32_t X, int32_t Y, int32_t Z, _Bool ApplySwizzle) {
  femeRTAccumulateResidency(Img, Level, /*Layer=*/0, X, Y,
                            Z < 0 ? Z : Z + (int32_t)Img->FirstDepthSlice);
  FemeRTv4i32 Zero = femeRTImageOOBValueI32(Img);
  if (!Img->Data || Level >= Img->MipLayoutCount || Z < 0)
    return Zero;
  uint32_t Slice = femeRTImageDepthCoordinate(Img, Level, Z);
  if (Slice == UINT32_MAX)
    return Zero;
  uint64_t ElemSize = femeRTImageFormatElementSize(Img->Format);
  if (ElemSize == 0)
    return Zero;
  const FemeRTImageSubresourceLayout *Layout = &Img->MipLayouts[Level];
  uint64_t Offset = Layout->Offset + (uint64_t)Slice * Layout->SlicePitch +
                    (uint64_t)Y * Layout->RowPitch + (uint64_t)X * ElemSize;
  if (Offset + ElemSize > Img->SizeInBytes ||
      !femeRTValidateResourceAccess(Img->AccessGuard, Offset, ElemSize, 0))
    return Zero;
  _Alignas(16) unsigned char Scratch[16];
  const unsigned char *Ptr =
      femeRTReadImageTexel(Img, Offset, ElemSize, Scratch);
  if (!Ptr)
    return Zero;
  FemeRTv4i32 Texel = femeRTUnpackImageTexelI32(Img->Format, Ptr);
  return ApplySwizzle ? femeRTApplyImageSwizzleI32(Texel, Img->Swizzle)
                      : Texel;
}

// The plain-3D counterpart of `femeRTStoreTexel2D` above, for
// `feme.cpu.image.store.3d.v4f32` (roadmap H19c): always mip level 0, so
// the real depth extent to bound `Z` against is simply `Img->Depth`
// itself (`LevelDepth` at level 0 -- see `femeRTFetchTexel3D`'s own
// comment -- collapses to `Img->Depth` for any real, nonzero-depth image).
__attribute__((always_inline)) static void
femeRTStoreTexel3D(const FemeRTImageDescriptor *Img, int32_t X, int32_t Y,
                   int32_t Z, FemeRTv4f32 Texel) {
  if (!Img->Data || Img->MipLayoutCount == 0)
    return;
  if (X < 0 || Y < 0 || Z < 0 || (uint32_t)X >= Img->Width ||
      (uint32_t)Y >= Img->Height || (uint32_t)Z >= Img->Depth)
    return;
  uint32_t Slice = femeRTImageDepthCoordinate(Img, 0, Z);
  if (Slice == UINT32_MAX)
    return;
  uint64_t ElemSize = femeRTImageFormatElementSize(Img->Format);
  if (ElemSize == 0)
    return;
  const FemeRTImageSubresourceLayout *Layout = &Img->MipLayouts[0];
  uint64_t Offset = Layout->Offset + (uint64_t)Slice * Layout->SlicePitch +
                    (uint64_t)Y * Layout->RowPitch + (uint64_t)X * ElemSize;
  if (Offset + ElemSize > Img->SizeInBytes ||
      !femeRTValidateResourceAccess(Img->AccessGuard, Offset, ElemSize, 0))
    return;
  unsigned char *Ptr = (unsigned char *)Img->Data + Offset;
  femeRTPackImageTexel(Img->Format, Ptr, Texel);
}

// The integer counterpart of `femeRTStoreTexel3D` above, for
// `feme.cpu.image.store.3d.v4i32` (roadmap H19c).
__attribute__((always_inline)) static void
femeRTStoreTexel3DI32(const FemeRTImageDescriptor *Img, int32_t X, int32_t Y,
                      int32_t Z, FemeRTv4i32 Texel) {
  if (!Img->Data || Img->MipLayoutCount == 0)
    return;
  if (X < 0 || Y < 0 || Z < 0 || (uint32_t)X >= Img->Width ||
      (uint32_t)Y >= Img->Height || (uint32_t)Z >= Img->Depth)
    return;
  uint32_t Slice = femeRTImageDepthCoordinate(Img, 0, Z);
  if (Slice == UINT32_MAX)
    return;
  uint64_t ElemSize = femeRTImageFormatElementSize(Img->Format);
  if (ElemSize == 0)
    return;
  const FemeRTImageSubresourceLayout *Layout = &Img->MipLayouts[0];
  uint64_t Offset = Layout->Offset + (uint64_t)Slice * Layout->SlicePitch +
                    (uint64_t)Y * Layout->RowPitch + (uint64_t)X * ElemSize;
  if (Offset + ElemSize > Img->SizeInBytes ||
      !femeRTValidateResourceAccess(Img->AccessGuard, Offset, ElemSize, 0))
    return;
  unsigned char *Ptr = (unsigned char *)Img->Data + Offset;
  femeRTPackTypedTexelI32(Img->Format, Ptr, Texel, Img->Flags);
}


// either an explicit-LOD sample's own `Lod` operand or (`UseExplicitLod`
// false) an implicit-LOD sample's `Lod == 0.0` starting point (a caller
// that already derived a real implicit LOD from screen-space derivatives,
// e.g. `femeRTPlanImplicitLod`, instead calls this with its own derived
// value and `UseExplicitLod` true -- there is only one biased/clamped-LOD
// concept in the spec, not a separate one per source). `InstructionBias`
// (roadmap L58) is SPIR-V's own per-instruction `Bias` image operand
// (GLSL's `texture(sampler, coord, bias)`), summed alongside the
// sampler's own `Samp->LodBias` (`VkSamplerCreateInfo::mipLodBias`) per
// the Vulkan spec's own "total bias" formula -- `0.0f` for every sample
// with no `Bias` image operand of its own (SPIR-V forbids `Bias`
// alongside an explicit `Lod`, mirroring `InstructionMinLod`'s own
// `MinLod` restriction below). Shared by
// `femeRTSelectMipLevels` (which mip level(s) `lod'` selects) and
// `femeRTUseLinearFilter` below (whether `lod'` itself is a magnifying or
// minifying sample) so the two decisions can never disagree about which
// LOD they are looking at.
__attribute__((always_inline)) static float
femeRTComputeClampedLod(float Lod, _Bool UseExplicitLod,
                        const FemeRTSamplerDescriptor *Samp,
                        float InstructionMinLod, float InstructionBias) {
  float L = UseExplicitLod ? Lod : 0.0f;
  L += Samp->LodBias + InstructionBias;
  // Roadmap L26: SPIR-V's own per-instruction `MinLod` image operand
  // (HLSL's `Texture2D::Sample`'s trailing `clamp` argument) is an
  // additional floor alongside the sampler's own `minLod`
  // (`VkSamplerCreateInfo::minLod`) -- the greater of the two wins, same
  // as any other pair of independent minimums. `InstructionMinLod` is
  // `-INFINITY` (a no-op `fmaxf` operand) for every sample with no
  // `MinLod` image operand of its own.
  float MinLod = __builtin_fmaxf(Samp->MinLod, InstructionMinLod);
  return __builtin_fmaxf(MinLod, __builtin_fminf(L, Samp->MaxLod));
}

// (Roadmap H17) The two adjacent integer mip levels a real trilinear
// (`mipmapMode == VK_SAMPLER_MIPMAP_MODE_LINEAR`) sample blends between,
// plus the fractional weight toward the coarser of the two. `Level0`/
// `Level1` are already clamped to `Img`'s own valid level range, so
// `Level0 == Level1` at either end of the mip chain (`ClampedLod <= 0` or
// `>= MipLevels - 1`) is a valid degenerate case a caller can shortcut on
// (blending a level with itself is a same-value no-op, but not worth the
// extra sample).
typedef struct {
  uint32_t Level0, Level1;
  float Frac; // Fractional weight toward Level1, in [0, 1].
} FemeRTMipTrilinearPlan;

__attribute__((always_inline)) static FemeRTMipTrilinearPlan
femeRTSelectMipLevels(const FemeRTImageDescriptor *Img, float ClampedLod) {
  FemeRTMipTrilinearPlan Plan;
  if (Img->MipLevels == 0) {
    Plan.Level0 = Plan.Level1 = 0;
    Plan.Frac = 0.0f;
    return Plan;
  }
  float MaxLevel = (float)(Img->MipLevels - 1);
  // The view's minimum LOD (`FemeImageMinLodClampShift`, RuntimeABI.h).
  float ViewMinLod = (float)(Img->Flags >> 16) * (1.0f / 256.0f);
  float L = __builtin_fmaxf(__builtin_fmaxf(0.0f, ViewMinLod),
                            __builtin_fminf(ClampedLod, MaxLevel));
  L = __builtin_fminf(L, MaxLevel);
  float Floor = __builtin_floorf(L);
  Plan.Level0 = (uint32_t)Floor;
  Plan.Frac = L - Floor;
  uint32_t Level1 = Plan.Level0 + 1;
  Plan.Level1 = Level1 > Img->MipLevels - 1 ? Img->MipLevels - 1 : Level1;
  return Plan;
}

// (Roadmap H17) The single mip level a `mipmapMode=NEAREST` sampler reads
// from `Plan` (`femeRTSelectMipLevels`) -- `Level0` or `Level1`, whichever
// `Plan.Frac`'s own fractional part is closer to (a tie, `Frac == 0.5`,
// rounds up to `Level1`, matching this file's own pre-H17 `(uint32_t)(L +
// 0.5f)` rounding exactly). `femeRTSelectMipLevels` itself only ever
// floors to `Level0`; picking the single nearest level, rather than
// always the floor, is what `mipmapMode=NEAREST` -- as opposed to
// `LINEAR`'s own two-level blend -- means.
__attribute__((always_inline)) static uint32_t
femeRTNearestMipLevel(FemeRTMipTrilinearPlan Plan) {
  return Plan.Frac < 0.5f ? Plan.Level0 : Plan.Level1;
}

// (Roadmap H16) Chooses point vs. bilinear filtering for a sample at
// `ClampedLod` (`femeRTComputeClampedLod`'s own output), per the Vulkan
// spec's own magnification/minification filter-selection rule: `MagFilter`
// when `ClampedLod <= 0` (the sample is magnifying -- more than one screen
// pixel per texel), `MinFilter` otherwise (minifying), applied uniformly
// whether the sample's LOD was an explicit operand or derived implicitly
// from screen-space derivatives. Every sampling entry point in this file
// previously read `Samp->MagFilter` unconditionally regardless of this
// distinction, silently bilinear- or point-filtering a minifying sample
// with the *magnification* filter whenever a sampler's `minFilter` and
// `magFilter` disagreed (e.g. `VK_FILTER_NEAREST`/`VK_FILTER_LINEAR`) --
// confirmed via a real re-run of `dEQP-VK.texture.filtering.2d.combinations.*`
// that every failing case has exactly this `minFilter != magFilter` shape.
__attribute__((always_inline)) static _Bool
femeRTUseLinearFilter(float ClampedLod, const FemeRTSamplerDescriptor *Samp) {
  uint32_t Filter = ClampedLod <= 0.0f ? Samp->MagFilter : Samp->MinFilter;
  return Filter == 1; // SamplerFilter::Linear.
}

// Halves `BaseExtent` `Level` times (standard mip-chain downsampling),
// floored to a minimum of 1: mip level `Level`'s width/height, given the
// base (level 0) extent.
__attribute__((always_inline)) static uint32_t
femeRTMipExtent(uint32_t BaseExtent, uint32_t Level) {
  uint32_t Extent = BaseExtent >> Level;
  return Extent == 0 ? 1 : Extent;
}

// A fast, approximate base-2 logarithm of a positive, finite, normal
// `float`, used to turn `femeRTPlanImplicitLod`'s texel-space scale factor
// into a level-of-detail value -- exact at each power of two, and (roadmap
// H17) no longer just linear-enough-to-round-away in between: a real
// trilinear (`mipmapMode == Linear`) blend now consumes this value's own
// fractional part directly (`femeRTSelectMipLevels`), so this
// approximation's own small mid-octave error shows up as a real, if
// minor, blend-weight inaccuracy rather than being rounded away. This
// file is compiled freestanding (see `femeRTHalfToFloat`'s own comment),
// so it reinterprets the value's own IEEE-754 bit pattern directly
// rather than call a transcendental libm routine this build cannot
// assume exists.
//
// (Roadmap L66(h)) The single-term linear "float-as-int" reinterpretation
// this function used before this fix (`Bits * (1/2^23) - 126.94269504`)
// has a real max error of ~0.057 log2 units mid-octave -- easily large
// enough to place `femeRTPlanImplicitLod`'s computed LOD on the wrong
// side of `femeRTNearestMipLevel`'s own `Frac < 0.5` mip-rounding
// boundary versus VK-GL-CTS's own exact-log2 reference oracle
// (`computeLodFromDerivates`'s `LODMODE_EXACT` mode, `deFloatLog2`) --
// confirmed via a real `dEQP-VK.glsl.texture_functions.texturegrad.
// samplercubeshadow_{fragment,vertex}` capture showing a small
// (90/16384-pixel) but genuine "Image mismatch" along several evenly-
// doubling-spaced screen-space diagonals (this test's own derivative
// sweeps continuously across several octaves within one 128x128 image,
// crossing several such rounding boundaries -- unlike the sibling
// `Plain2D`/`Array1D`/`Array2D` `Dref`+`Grad` shadow tests, whose own
// case-spec derivative magnitudes happen to stay within a single octave
// throughout, never exercising this same rounding sensitivity). An
// ordinary (non-`Dref`) sample tolerates this same error invisibly (a
// slightly-wrong LOD blends into a barely-different filtered color,
// safely within `deqp-vk`'s own image-comparison threshold), but a
// depth-comparison sample's boolean pass/fail result is not -- any
// mip-level disagreement flips the compare outright.
//
// Replaced with a degree-3 minimax polynomial correction of the
// mantissa's own fractional part (still just bit tricks and arithmetic,
// no libm call): extracts the unbiased exponent and the `[1, 2)`
// mantissa separately, then approximates `log2(1+f)` for the mantissa's
// own fractional part `f` with a cubic fit (coefficients least-squares
// minimax-fitted against a real `log2` table) instead of the old
// single-term linear fit -- cuts the max mid-octave error to ~0.0013 log2
// units (over 40x tighter), while preserving the exact-at-every-power-
// of-two property every existing caller already depends on.
__attribute__((always_inline)) static float femeRTFastLog2(float X) {
  uint32_t Bits;
  __builtin_memcpy(&Bits, &X, sizeof(Bits));
  int32_t Exp = (int32_t)(Bits >> 23) - 127;
  uint32_t MantissaBits = (Bits & 0x007FFFFFu) | (127u << 23);
  float M;
  __builtin_memcpy(&M, &MantissaBits, sizeof(M));
  float F = M - 1.0f; // Mantissa's own fractional part, in [0, 1).
  float Poly = F * (1.42349512f + F * (-0.58777299f + F * 0.16559316f));
  return (float)Exp + Poly;
}

// The mip level and (when the sampler enables anisotropic filtering) the
// multi-tap anisotropic footprint an implicit-LOD 2D color sample reads,
// computed from the caller's own screen-space partial derivatives of the
// normalized `(U, V)` coordinate (roadmap H7i) -- the standard OpenGL/
// Direct3D "scale factor" construction (see the OpenGL spec's "Scale
// Factor and Level of Detail"): the texel-space footprint's two screen-
// axis extents `Px`/`Py`, `Pmax`/`Pmin` their max/min, the isotropic LOD
// `log2(Pmax)` an ordinary (non-anisotropic) implicit sample would use,
// and -- only when anisotropy is enabled and the footprint is not already
// isotropic (`Pmin` unequal to `Pmax`) -- a `TapCount` (bounded by
// `MaxAnisotropy`) of bilinear taps spread along the major (most-
// minified) screen axis's own UV gradient, each reading a less-minified
// `log2(Pmax / TapCount)` level than the isotropic choice, matching how
// hardware anisotropic filtering trades extra same-level taps for a
// sharper per-tap level. `TapCount` is always at least 1 -- a plain
// isotropic sample -- so a caller with no anisotropy configured, or with
// no measurable minification along one axis, degenerates to the ordinary
// single-tap path unchanged.
typedef struct {
  uint32_t TapCount;
  float StepU, StepV; // Per-tap UV offset along the major axis.
  // (Roadmap H16/H17) The biased/clamped LOD this plan was derived from --
  // callers pass this to `femeRTSampleFiltered2D`, which uses it to decide
  // both the mag/min filter (`femeRTUseLinearFilter`) and, when `Samp`
  // enables trilinear filtering, which two adjacent mip levels to blend
  // (`femeRTSelectMipLevels`) for each of this plan's own taps.
  float ClampedLod;
} FemeRTImplicitLodPlan;

__attribute__((always_inline)) static FemeRTImplicitLodPlan
femeRTPlanImplicitLod(const FemeRTImageDescriptor *Img,
                     const FemeRTSamplerDescriptor *Samp, float DUdX,
                     float DUdY, float DVdX, float DVdY,
                     float InstructionMinLod, float InstructionBias) {
  float Ux = DUdX * (float)Img->Width, Uy = DUdY * (float)Img->Width;
  float Vx = DVdX * (float)Img->Height, Vy = DVdY * (float)Img->Height;
  float Px = __builtin_sqrtf(Ux * Ux + Vx * Vx);
  float Py = __builtin_sqrtf(Uy * Uy + Vy * Vy);
  float Pmax = Px > Py ? Px : Py;
  float Pmin = Px < Py ? Px : Py;

  FemeRTImplicitLodPlan Plan;
  Plan.TapCount = 1;
  Plan.StepU = 0.0f;
  Plan.StepV = 0.0f;

  float Lod;
  if (Pmax <= 0.0f) {
    // log2(0): with no derivatives at all, as in a uniform compute-shader
    // coordinate, a positive bias still selects the most detailed level.
    Lod = -__builtin_inff();
  } else {
    _Bool AnisoEnabled =
        (Samp->Flags & 2u) != 0 && // FEME_SAMPLER_ANISOTROPY_ENABLE.
        Samp->MaxAnisotropy > 1.0f;
    if (AnisoEnabled && Pmax > Pmin) {
      // `Pmin == 0` (the footprint has no extent at all along its minor
      // axis -- e.g. a surface viewed edge-on, so one axis's own
      // derivatives are exactly zero) is the maximally anisotropic case,
      // capped by `MaxAnisotropy` like any other; `N` would otherwise be
      // an infinite (divide-by-zero) ratio.
      float N = Pmin > 0.0f ? Pmax / Pmin : Samp->MaxAnisotropy;
      if (N > Samp->MaxAnisotropy)
        N = Samp->MaxAnisotropy;
      uint32_t TapCount = (uint32_t)(N + 0.5f);
      if (TapCount < 1)
        TapCount = 1;
      Plan.TapCount = TapCount;
      Lod = femeRTFastLog2(Pmax / (float)TapCount);
      if (TapCount > 1) {
        _Bool MajorIsX = Px >= Py;
        float StepScale = 1.0f / (float)TapCount;
        Plan.StepU = (MajorIsX ? DUdX : DUdY) * StepScale;
        Plan.StepV = (MajorIsX ? DVdX : DVdY) * StepScale;
      }
    } else {
      Lod = femeRTFastLog2(Pmax);
    }
  }

  Plan.ClampedLod = femeRTComputeClampedLod(
      Lod, /*UseExplicitLod=*/1, Samp, InstructionMinLod, InstructionBias);
  return Plan;
}

// (Roadmap L63) The single-axis counterpart of `femeRTPlanImplicitLod`
// above, for an implicit-LOD `Plain1D`/`Array1D` color sample: the same
// texel-space "scale factor" construction, narrowed to this shape's own
// single addressed coordinate component (there is no `V` axis, and no
// anisotropic multi-tap footprint -- unlike a 2D surface, a 1D texture
// has no second screen-space axis a footprint could meaningfully spread
// taps across, and no real CTS case exercises anisotropic filtering
// against this shape, so this deliberately stays the simpler, single-tap
// isotropic-only construction `femeRTPlanImplicitLod`'s own 2D case
// degenerates to whenever its `V`-axis derivatives are zero, but computed
// directly rather than reusing that function with zeroed `DVdX`/`DVdY`
// arguments -- doing so would incorrectly treat this shape's absent `V`
// axis as a maximally anisotropic 2D footprint whenever the sampler
// enables anisotropy, since `femeRTPlanImplicitLod`'s own zero-`Pmin`
// handling is written for a real, if degenerate, 2D surface "viewed edge
// on", not a shape with no second axis at all). Returns just the plain
// (unclamped) LOD; the caller still applies `femeRTComputeClampedLod`
// itself, mirroring every other implicit-LOD path's own division of
// labor.
__attribute__((always_inline)) static float
femeRTPlanImplicitLod1D(const FemeRTImageDescriptor *Img, float DUdX,
                        float DUdY) {
  float Ux = DUdX * (float)Img->Width, Uy = DUdY * (float)Img->Width;
  float AbsUx = Ux < 0.0f ? -Ux : Ux;
  float AbsUy = Uy < 0.0f ? -Uy : Uy;
  float Pmax = AbsUx > AbsUy ? AbsUx : AbsUy;
  return Pmax <= 0.0f ? -__builtin_inff() : femeRTFastLog2(Pmax);
}

// The four address-mode-resolved texel corners and fractional weights a 2D
// bilinear sample at normalized coordinates `(U, V)` blends between, texel
// centers offset by half a texel per the standard "texel center at
// `i + 0.5`" convention (matching Direct3D and Vulkan's sampling rules).
typedef struct {
  int32_t X0, X1, Y0, Y1;
  _Bool BorderX0, BorderX1, BorderY0, BorderY1;
  float Wx, Wy; // Fractional weight toward the X1/Y1 corner.
} FemeRTBilinearSupport;

__attribute__((always_inline)) static FemeRTBilinearSupport
femeRTComputeBilinearSupport(const FemeRTImageDescriptor *Img, float U, float V,
                             const FemeRTSamplerDescriptor *Samp,
                             uint32_t Level, int32_t OffsetX,
                             int32_t OffsetY) {
  uint32_t LevelWidth = femeRTMipExtent(Img->Width, Level);
  uint32_t LevelHeight = femeRTMipExtent(Img->Height, Level);
  float TexelU = U * (float)LevelWidth - 0.5f;
  float TexelV = V * (float)LevelHeight - 0.5f;
  float FloorU = __builtin_floorf(TexelU);
  float FloorV = __builtin_floorf(TexelV);
  int32_t BaseX = (int32_t)FloorU + OffsetX;
  int32_t BaseY = (int32_t)FloorV + OffsetY;

  FemeRTBilinearSupport S;
  S.Wx = TexelU - FloorU;
  S.Wy = TexelV - FloorV;
  S.BorderX0 = S.BorderX1 = S.BorderY0 = S.BorderY1 = 0;
  S.X0 = femeRTApplyAddressMode(BaseX, (int32_t)LevelWidth, Samp->AddressU,
                                &S.BorderX0);
  S.X1 = femeRTApplyAddressMode(BaseX + 1, (int32_t)LevelWidth, Samp->AddressU,
                                &S.BorderX1);
  S.Y0 = femeRTApplyAddressMode(BaseY, (int32_t)LevelHeight, Samp->AddressV,
                                &S.BorderY0);
  S.Y1 = femeRTApplyAddressMode(BaseY + 1, (int32_t)LevelHeight, Samp->AddressV,
                                &S.BorderY1);
  return S;
}

// (Roadmap L125(n)) The four address-mode-resolved gather-tap texel
// addresses for a `ConstOffsets`-plural gather, one independent `(X, Y)`
// per tap. Unlike `FemeRTBilinearSupport` above, whose four corners share
// one `(OffsetX, OffsetY)` pair and therefore always form one contiguous
// 2x2 rectangle (`(BaseX, BaseY)`, `(BaseX+1, BaseY)`, etc.), a
// `ConstOffsets` gather's four taps are *not* four corners of one shared
// footprint at all -- confirmed against `VK-GL-CTS`'s own reference model
// (`fetchGatherArray2DOffsets` in `tcuTexture.cpp`): every tap reads from
// the exact same base texel `(x0, y0) = (floor(U*Width - 0.5),
// floor(V*Height - 0.5))` -- the same single corner an ordinary gather's
// own `(X0, Y0)` tap would use -- offset independently by that tap's own
// `ConstOffsets` pair; there is no per-tap `+1` corner delta the way
// `FemeRTBilinearSupport`'s `X1`/`Y1` add one. (An earlier version of
// this function incorrectly added a per-tap `+1` "corner" delta before
// applying each offset, silently producing wrong pixels for every
// non-zero-offset case -- a real `dEQP-VK.glsl.texture_gather.graphics.
// offsets.*` run caught this class of bug the same way it caught
// `isSupportedOffset`'s own silent-truncation gap this same roadmap item
// fixes above.)
typedef struct {
  int32_t X[4], Y[4];
  _Bool Border[4];
} FemeRTGatherOffsetsSupport;

// Computes each of `FemeRTGatherOffsetsSupport`'s four independent taps
// from `Img`/`Samp`'s own address-mode/mip-level state at normalized
// coordinates `(U, V)`, given each tap's own `ConstOffsets` pair -- see
// the struct's own comment above for why every tap shares one base texel
// rather than four different corners.
__attribute__((always_inline)) static FemeRTGatherOffsetsSupport
femeRTComputeGatherOffsetsSupport(
    const FemeRTImageDescriptor *Img, float U, float V,
    const FemeRTSamplerDescriptor *Samp, uint32_t Level, int32_t OffsetX0,
    int32_t OffsetY0, int32_t OffsetX1, int32_t OffsetY1, int32_t OffsetX2,
    int32_t OffsetY2, int32_t OffsetX3, int32_t OffsetY3) {
  uint32_t LevelWidth = femeRTMipExtent(Img->Width, Level);
  uint32_t LevelHeight = femeRTMipExtent(Img->Height, Level);
  float TexelU = U * (float)LevelWidth - 0.5f;
  float TexelV = V * (float)LevelHeight - 0.5f;
  int32_t FloorX = (int32_t)__builtin_floorf(TexelU);
  int32_t FloorY = (int32_t)__builtin_floorf(TexelV);
  int32_t OffX[4] = {OffsetX0, OffsetX1, OffsetX2, OffsetX3};
  int32_t OffY[4] = {OffsetY0, OffsetY1, OffsetY2, OffsetY3};

  FemeRTGatherOffsetsSupport S;
  for (int I = 0; I != 4; ++I) {
    S.Border[I] = 0;
    S.X[I] = femeRTApplyAddressMode(FloorX + OffX[I], (int32_t)LevelWidth,
                                    Samp->AddressU, &S.Border[I]);
    _Bool BorderY = 0;
    S.Y[I] = femeRTApplyAddressMode(FloorY + OffY[I], (int32_t)LevelHeight,
                                    Samp->AddressV, &BorderY);
    S.Border[I] = S.Border[I] || BorderY;
  }
  return S;
}

// Point-samples (nearest texel) `Img` at `(U, V)`, array layer `Layer`
// (roadmap H7b-a; always `0` for a non-arrayed image).
__attribute__((always_inline)) static FemeRTv4f32
femeRTSamplePoint2D(const FemeRTImageDescriptor *Img,
                    const FemeRTSamplerDescriptor *Samp, float U, float V,
                    uint32_t Level, uint32_t Layer, int32_t OffsetX,
                    int32_t OffsetY) {
  uint32_t LevelWidth = femeRTMipExtent(Img->Width, Level);
  uint32_t LevelHeight = femeRTMipExtent(Img->Height, Level);
  int32_t X = (int32_t)__builtin_floorf(U * (float)LevelWidth) + OffsetX;
  int32_t Y = (int32_t)__builtin_floorf(V * (float)LevelHeight) + OffsetY;
  _Bool BorderX = 0, BorderY = 0;
  int32_t AddrX =
      femeRTApplyAddressMode(X, (int32_t)LevelWidth, Samp->AddressU, &BorderX);
  int32_t AddrY =
      femeRTApplyAddressMode(Y, (int32_t)LevelHeight, Samp->AddressV, &BorderY);
  return femeRTFetchTexel2D(Img, Level, Layer, AddrX, AddrY, /*Sample=*/0,
                            BorderX || BorderY, Samp->BorderColor,
                            /*ApplySwizzle=*/1);
}

// (Roadmap K6g) Component-wise min/max across two `FemeRTv4f32` taps --
// `samplerFilterMinmax`'s own reduction replaces a filter's weighted blend
// entirely rather than reweighting it, so every reduction blend site below
// picks between these two helpers and the pre-existing lerp rather than
// composing with it.
__attribute__((always_inline)) static FemeRTv4f32
femeRTv4f32Min(FemeRTv4f32 A, FemeRTv4f32 B) {
  FemeRTv4f32 R;
  for (int I = 0; I < 4; ++I)
    R[I] = A[I] < B[I] ? A[I] : B[I];
  return R;
}

__attribute__((always_inline)) static FemeRTv4f32
femeRTv4f32Max(FemeRTv4f32 A, FemeRTv4f32 B) {
  FemeRTv4f32 R;
  for (int I = 0; I < 4; ++I)
    R[I] = A[I] > B[I] ? A[I] : B[I];
  return R;
}

__attribute__((always_inline)) static FemeRTv4f32
femeRTv4f32Reduce(FemeRTv4f32 A, FemeRTv4f32 B, uint32_t ReductionMode) {
  return ReductionMode == 1 ? femeRTv4f32Min(A, B) : femeRTv4f32Max(A, B);
}

// Bilinearly filters `Img` at `(U, V)`, array layer `Layer` (roadmap
// H7b-a; always `0` for a non-arrayed image), blending the four texels
// `femeRTComputeBilinearSupport` selects. (Roadmap K6g) When `Samp`'s
// `ReductionMode` requests `Min`/`Max` reduction (`VK_EXT_sampler_filter_
// minmax`/core 1.2 `samplerFilterMinmax`), the four taps are reduced via
// component-wise min/max instead of being weighted-blended. Only texels
// with nonzero filtering weights contribute to the reduction.
__attribute__((always_inline)) static FemeRTv4f32
femeRTSampleLinear2D(const FemeRTImageDescriptor *Img,
                     const FemeRTSamplerDescriptor *Samp, float U, float V,
                     uint32_t Level, uint32_t Layer, int32_t OffsetX,
                     int32_t OffsetY) {
  FemeRTBilinearSupport S =
      femeRTComputeBilinearSupport(Img, U, V, Samp, Level, OffsetX, OffsetY);
  FemeRTv4f32 T00 = femeRTFetchTexel2D(
      Img, Level, Layer, S.X0, S.Y0, /*Sample=*/0, S.BorderX0 || S.BorderY0,
      Samp->BorderColor, /*ApplySwizzle=*/1);
  femeRTResidencyTap(Img, femeRTResidencyWeight(S.Wx));
  FemeRTv4f32 T10 = femeRTFetchTexel2D(
      Img, Level, Layer, S.X1, S.Y0, /*Sample=*/0, S.BorderX1 || S.BorderY0,
      Samp->BorderColor, /*ApplySwizzle=*/1);
  femeRTResidencyTap(Img, femeRTResidencyWeight(S.Wy));
  FemeRTv4f32 T01 = femeRTFetchTexel2D(
      Img, Level, Layer, S.X0, S.Y1, /*Sample=*/0, S.BorderX0 || S.BorderY1,
      Samp->BorderColor, /*ApplySwizzle=*/1);
  femeRTResidencyTap(Img, femeRTResidencyWeight(S.Wx) &&
                              femeRTResidencyWeight(S.Wy));
  FemeRTv4f32 T11 = femeRTFetchTexel2D(
      Img, Level, Layer, S.X1, S.Y1, /*Sample=*/0, S.BorderX1 || S.BorderY1,
      Samp->BorderColor, /*ApplySwizzle=*/1);
  femeRTResidencyTap(Img, 1);
  if (Samp->ReductionMode == /*Min=*/1 || Samp->ReductionMode == /*Max=*/2) {
    FemeRTv4f32 Top = T00;
    if (S.Wx > 0.0f)
      Top = femeRTv4f32Reduce(Top, T10, Samp->ReductionMode);
    if (S.Wy == 0.0f)
      return Top;
    FemeRTv4f32 Bottom = T01;
    if (S.Wx > 0.0f)
      Bottom = femeRTv4f32Reduce(Bottom, T11, Samp->ReductionMode);
    return femeRTv4f32Reduce(Top, Bottom, Samp->ReductionMode);
  }
  FemeRTv4f32 Top = T00 + (T10 - T00) * S.Wx;
  FemeRTv4f32 Bottom = T01 + (T11 - T01) * S.Wx;
  return Top + (Bottom - Top) * S.Wy;
}

// (Roadmap H17) Filters `Img` at `(U, V)`, array layer `Layer`, given an
// already biased-and-clamped level-of-detail value `ClampedLod`
// (`femeRTComputeClampedLod`) -- the one place every sampling entry point
// below (2D, 2D-array, cube, cube-array, and each anisotropic tap) makes
// both filter-mode decisions the Vulkan spec's own image level-of-detail
// operation calls for: `femeRTUseLinearFilter` picks `MagFilter` vs.
// `MinFilter` (roadmap H16) to filter texels *within* a level, and (this
// row) `Samp->MipFilter == Linear` blends the two adjacent levels
// `femeRTSelectMipLevels` selects, weighted by `ClampedLod`'s own
// fractional part -- real trilinear filtering, rather than always
// rounding to a single nearest level (`Samp->MipFilter == Nearest`, or a
// single-level image, degenerates to exactly that single-level read, the
// pre-H17 behavior).
__attribute__((always_inline)) static FemeRTv4f32
femeRTSampleFiltered2D(const FemeRTImageDescriptor *Img,
                       const FemeRTSamplerDescriptor *Samp, float U, float V,
                       uint32_t Layer, float ClampedLod, int32_t OffsetX,
                       int32_t OffsetY) {
  _Bool UseLinear = femeRTUseLinearFilter(ClampedLod, Samp);
  FemeRTMipTrilinearPlan MipPlan = femeRTSelectMipLevels(Img, ClampedLod);
  _Bool Trilinear = Samp->MipFilter == 1 && MipPlan.Level0 != MipPlan.Level1;
  uint32_t Level0 = Trilinear ? MipPlan.Level0 : femeRTNearestMipLevel(MipPlan);
  femeRTResidencyLevel(Img, Trilinear ? MipPlan.Frac : 0.0f, /*Upper=*/0);
  FemeRTv4f32 Lo =
      UseLinear ? femeRTSampleLinear2D(Img, Samp, U, V, Level0, Layer,
                                       OffsetX, OffsetY)
               : femeRTSamplePoint2D(Img, Samp, U, V, Level0, Layer, OffsetX,
                                     OffsetY);
  if (!Trilinear || MipPlan.Frac == 0.0f)
    return Lo;
  femeRTResidencyLevel(Img, MipPlan.Frac, /*Upper=*/1);
  FemeRTv4f32 Hi =
      UseLinear ? femeRTSampleLinear2D(Img, Samp, U, V, MipPlan.Level1, Layer,
                                       OffsetX, OffsetY)
               : femeRTSamplePoint2D(Img, Samp, U, V, MipPlan.Level1, Layer,
                                     OffsetX, OffsetY);
  femeRTResidencyLevel(Img, 0.0f, /*Upper=*/0);
  // (Roadmap K6g) Same min/max-replaces-blend rule as `femeRTSampleLinear2D`
  // above, applied across the two mip levels' own already-reduced results
  // instead of across one level's four texels.
  if (Samp->ReductionMode == /*Min=*/1)
    return femeRTv4f32Min(Lo, Hi);
  if (Samp->ReductionMode == /*Max=*/2)
    return femeRTv4f32Max(Lo, Hi);
  return Lo + (Hi - Lo) * MipPlan.Frac;
}

__attribute__((always_inline)) static FemeRTv4f32
femeRTSampleAnisotropic2D(const FemeRTImageDescriptor *Img,
                          const FemeRTSamplerDescriptor *Samp, float U, float V,
                          uint32_t Layer, const FemeRTImplicitLodPlan *Plan,
                          int32_t OffsetX, int32_t OffsetY) {
  FemeRTv4f32 Result = {0.0f, 0.0f, 0.0f, 0.0f};
  _Bool MinMax = Samp->ReductionMode == 1 || Samp->ReductionMode == 2;
  float FirstOffset = -0.5f * (float)(Plan->TapCount - 1);
  for (uint32_t Tap = 0; Tap != Plan->TapCount; ++Tap) {
    float Offset = FirstOffset + (float)Tap;
    FemeRTv4f32 Value = femeRTSampleFiltered2D(
        Img, Samp, U + Offset * Plan->StepU, V + Offset * Plan->StepV, Layer,
        Plan->ClampedLod, OffsetX, OffsetY);
    if (MinMax)
      Result = Tap == 0 ? Value
                        : femeRTv4f32Reduce(Result, Value, Samp->ReductionMode);
    else
      Result += Value;
  }
  return MinMax ? Result : Result * (1.0f / (float)Plan->TapCount);
}

// Point-samples (nearest texel) a 1D(-array) image at normalized
// coordinate `U`, array layer `Layer` (roadmap L52a; always `0` for a
// non-arrayed image) -- the plain-1D counterpart of `femeRTSamplePoint2D`
// above, using `femeRTFetchTexel1DArray`'s own reuse of the 2D fetch's
// array-layer parameter (see its own comment) instead of a real 1D fetch
// formula.
__attribute__((always_inline)) static FemeRTv4f32
femeRTSamplePoint1D(const FemeRTImageDescriptor *Img,
                    const FemeRTSamplerDescriptor *Samp, float U,
                    uint32_t Level, uint32_t Layer, int32_t OffsetX) {
  uint32_t LevelWidth = femeRTMipExtent(Img->Width, Level);
  int32_t X = (int32_t)__builtin_floorf(U * (float)LevelWidth) + OffsetX;
  _Bool BorderX = 0;
  int32_t AddrX =
      femeRTApplyAddressMode(X, (int32_t)LevelWidth, Samp->AddressU, &BorderX);
  return femeRTFetchTexel1DArray(Img, Level, AddrX, Layer, /*Sample=*/0,
                                 BorderX, Samp->BorderColor,
                                 /*ApplySwizzle=*/1);
}

// Linearly filters a 1D(-array) image at normalized coordinate `U`, array
// layer `Layer` -- the plain-1D counterpart of `femeRTSampleLinear2D`
// above, blending the two texel-center-offset taps `femeRTSamplePoint2D`'s
// own `TexelU`/`FloorU` formula (repeated here, minus the `V` axis)
// selects.
__attribute__((always_inline)) static FemeRTv4f32
femeRTSampleLinear1D(const FemeRTImageDescriptor *Img,
                     const FemeRTSamplerDescriptor *Samp, float U,
                     uint32_t Level, uint32_t Layer, int32_t OffsetX) {
  uint32_t LevelWidth = femeRTMipExtent(Img->Width, Level);
  float TexelU = U * (float)LevelWidth - 0.5f;
  float FloorU = __builtin_floorf(TexelU);
  int32_t BaseX = (int32_t)FloorU + OffsetX;
  float Wx = TexelU - FloorU;
  _Bool BorderX0 = 0, BorderX1 = 0;
  int32_t X0 = femeRTApplyAddressMode(BaseX, (int32_t)LevelWidth,
                                      Samp->AddressU, &BorderX0);
  int32_t X1 = femeRTApplyAddressMode(BaseX + 1, (int32_t)LevelWidth,
                                      Samp->AddressU, &BorderX1);
  FemeRTv4f32 T0 = femeRTFetchTexel1DArray(Img, Level, X0, Layer,
                                           /*Sample=*/0, BorderX0,
                                           Samp->BorderColor,
                                           /*ApplySwizzle=*/1);
  FemeRTv4f32 T1 = femeRTFetchTexel1DArray(Img, Level, X1, Layer,
                                           /*Sample=*/0, BorderX1,
                                           Samp->BorderColor,
                                           /*ApplySwizzle=*/1);
  // (Roadmap K6g) Same min/max-replaces-blend rule as `femeRTSampleLinear2D`.
  if (Samp->ReductionMode == /*Min=*/1)
    return femeRTv4f32Min(T0, T1);
  if (Samp->ReductionMode == /*Max=*/2)
    return femeRTv4f32Max(T0, T1);
  return T0 + (T1 - T0) * Wx;
}

// (Roadmap L52a) Filters a 1D(-array) image at normalized coordinate `U`,
// array layer `Layer`, given an already biased-and-clamped level-of-detail
// value `ClampedLod` -- the plain-1D counterpart of `femeRTSampleFiltered2D`
// above, making the same mag/min-filter (`femeRTUseLinearFilter`) and
// trilinear-blend (`femeRTSelectMipLevels`) decisions, minus the `V` axis.
__attribute__((always_inline)) static FemeRTv4f32
femeRTSampleFiltered1D(const FemeRTImageDescriptor *Img,
                       const FemeRTSamplerDescriptor *Samp, float U,
                       uint32_t Layer, float ClampedLod, int32_t OffsetX) {
  _Bool UseLinear = femeRTUseLinearFilter(ClampedLod, Samp);
  FemeRTMipTrilinearPlan MipPlan = femeRTSelectMipLevels(Img, ClampedLod);
  _Bool Trilinear = Samp->MipFilter == 1 && MipPlan.Level0 != MipPlan.Level1;
  uint32_t Level0 = Trilinear ? MipPlan.Level0 : femeRTNearestMipLevel(MipPlan);
  femeRTResidencyLevel(Img, Trilinear ? MipPlan.Frac : 0.0f, /*Upper=*/0);
  FemeRTv4f32 Lo = UseLinear
                       ? femeRTSampleLinear1D(Img, Samp, U, Level0, Layer,
                                              OffsetX)
                       : femeRTSamplePoint1D(Img, Samp, U, Level0, Layer,
                                            OffsetX);
  if (!Trilinear)
    return Lo;
  femeRTResidencyLevel(Img, MipPlan.Frac, /*Upper=*/1);
  FemeRTv4f32 Hi = UseLinear
                       ? femeRTSampleLinear1D(Img, Samp, U, MipPlan.Level1,
                                              Layer, OffsetX)
                       : femeRTSamplePoint1D(Img, Samp, U, MipPlan.Level1,
                                            Layer, OffsetX);
  femeRTResidencyLevel(Img, 0.0f, /*Upper=*/0);
  if (Samp->ReductionMode == /*Min=*/1)
    return femeRTv4f32Min(Lo, Hi);
  if (Samp->ReductionMode == /*Max=*/2)
    return femeRTv4f32Max(Lo, Hi);
  return Lo + (Hi - Lo) * MipPlan.Frac;
}

// Point-samples (nearest texel) a `Plain3D` image at normalized
// coordinates `(U, V, W)` (roadmap L66(a)) -- the volumetric counterpart
// of `femeRTSamplePoint2D` above, using `femeRTFetchTexel3D`'s own real
// per-mip depth-extent formula (`Img->Depth`, never an array layer --
// SPIR-V forbids an arrayed `Dim::3D` image, see `femeRTFetchTexel3D`'s
// own comment) in place of `femeRTFetchTexel2D`'s array-layer parameter.
// `OffsetX`/`OffsetY`/`OffsetZ` (roadmap L67(c)) mirror
// `femeRTSamplePoint2D`'s own `OffsetX`/`OffsetY`, widened to a real
// third, depth-axis component.
__attribute__((always_inline)) static FemeRTv4f32
femeRTSamplePoint3D(const FemeRTImageDescriptor *Img,
                    const FemeRTSamplerDescriptor *Samp, float U, float V,
                    float W, uint32_t Level, int32_t OffsetX, int32_t OffsetY,
                    int32_t OffsetZ) {
  uint32_t LevelWidth = femeRTMipExtent(Img->Width, Level);
  uint32_t LevelHeight = femeRTMipExtent(Img->Height, Level);
  uint32_t LevelDepth = femeRTMipExtent(Img->Depth, Level);
  int32_t X = (int32_t)__builtin_floorf(U * (float)LevelWidth) + OffsetX;
  int32_t Y = (int32_t)__builtin_floorf(V * (float)LevelHeight) + OffsetY;
  int32_t Z = (int32_t)__builtin_floorf(W * (float)LevelDepth) + OffsetZ;
  _Bool BorderX = 0, BorderY = 0, BorderZ = 0;
  int32_t AddrX =
      femeRTApplyAddressMode(X, (int32_t)LevelWidth, Samp->AddressU, &BorderX);
  int32_t AddrY =
      femeRTApplyAddressMode(Y, (int32_t)LevelHeight, Samp->AddressV, &BorderY);
  int32_t AddrZ =
      femeRTApplyAddressMode(Z, (int32_t)LevelDepth, Samp->AddressW, &BorderZ);
  return femeRTFetchTexel3D(Img, Level, AddrX, AddrY, AddrZ,
                            BorderX || BorderY || BorderZ, Samp->BorderColor,
                            /*ApplySwizzle=*/1);
}

// Trilinearly filters a `Plain3D` image at normalized coordinates
// `(U, V, W)`, blending the eight texels `femeRTSampleLinear2D`'s own
// four-corner formula generalizes to once a third, depth axis is added --
// each pair of adjacent depth-slice corners first blended exactly like
// `femeRTSampleLinear2D`'s own 2D bilinear result, then those two
// intermediate results blended a final time along `W`. `OffsetX`/
// `OffsetY`/`OffsetZ` (roadmap L67(c)) mirror `femeRTSampleLinear2D`'s
// own `OffsetX`/`OffsetY`, widened the same way `femeRTSamplePoint3D`'s
// own are above.
__attribute__((always_inline)) static FemeRTv4f32
femeRTSampleLinear3D(const FemeRTImageDescriptor *Img,
                     const FemeRTSamplerDescriptor *Samp, float U, float V,
                     float W, uint32_t Level, int32_t OffsetX,
                     int32_t OffsetY, int32_t OffsetZ) {
  uint32_t LevelWidth = femeRTMipExtent(Img->Width, Level);
  uint32_t LevelHeight = femeRTMipExtent(Img->Height, Level);
  uint32_t LevelDepth = femeRTMipExtent(Img->Depth, Level);
  float TexelU = U * (float)LevelWidth - 0.5f;
  float TexelV = V * (float)LevelHeight - 0.5f;
  float TexelW = W * (float)LevelDepth - 0.5f;
  float FloorU = __builtin_floorf(TexelU);
  float FloorV = __builtin_floorf(TexelV);
  float FloorW = __builtin_floorf(TexelW);
  float Wx = TexelU - FloorU, Wy = TexelV - FloorV, Wz = TexelW - FloorW;
  int32_t BaseX = (int32_t)FloorU + OffsetX;
  int32_t BaseY = (int32_t)FloorV + OffsetY;
  int32_t BaseZ = (int32_t)FloorW + OffsetZ;
  _Bool BX0 = 0, BX1 = 0, BY0 = 0, BY1 = 0, BZ0 = 0, BZ1 = 0;
  int32_t X0 = femeRTApplyAddressMode(BaseX, (int32_t)LevelWidth,
                                      Samp->AddressU, &BX0);
  int32_t X1 = femeRTApplyAddressMode(BaseX + 1, (int32_t)LevelWidth,
                                      Samp->AddressU, &BX1);
  int32_t Y0 = femeRTApplyAddressMode(BaseY, (int32_t)LevelHeight,
                                      Samp->AddressV, &BY0);
  int32_t Y1 = femeRTApplyAddressMode(BaseY + 1, (int32_t)LevelHeight,
                                      Samp->AddressV, &BY1);
  int32_t Z0 = femeRTApplyAddressMode(BaseZ, (int32_t)LevelDepth,
                                      Samp->AddressW, &BZ0);
  int32_t Z1 = femeRTApplyAddressMode(BaseZ + 1, (int32_t)LevelDepth,
                                      Samp->AddressW, &BZ1);
  FemeRTv4f32 T000 = femeRTFetchTexel3D(Img, Level, X0, Y0, Z0,
                                        BX0 || BY0 || BZ0, Samp->BorderColor,
                                        /*ApplySwizzle=*/1);
  femeRTResidencyTap(Img, femeRTResidencyWeight(Wx));
  FemeRTv4f32 T100 = femeRTFetchTexel3D(Img, Level, X1, Y0, Z0,
                                        BX1 || BY0 || BZ0, Samp->BorderColor,
                                        /*ApplySwizzle=*/1);
  femeRTResidencyTap(Img, femeRTResidencyWeight(Wy));
  FemeRTv4f32 T010 = femeRTFetchTexel3D(Img, Level, X0, Y1, Z0,
                                        BX0 || BY1 || BZ0, Samp->BorderColor,
                                        /*ApplySwizzle=*/1);
  femeRTResidencyTap(Img,
                     femeRTResidencyWeight(Wx) && femeRTResidencyWeight(Wy));
  FemeRTv4f32 T110 = femeRTFetchTexel3D(Img, Level, X1, Y1, Z0,
                                        BX1 || BY1 || BZ0, Samp->BorderColor,
                                        /*ApplySwizzle=*/1);
  femeRTResidencyTap(Img, femeRTResidencyWeight(Wz));
  FemeRTv4f32 T001 = femeRTFetchTexel3D(Img, Level, X0, Y0, Z1,
                                        BX0 || BY0 || BZ1, Samp->BorderColor,
                                        /*ApplySwizzle=*/1);
  femeRTResidencyTap(Img,
                     femeRTResidencyWeight(Wx) && femeRTResidencyWeight(Wz));
  FemeRTv4f32 T101 = femeRTFetchTexel3D(Img, Level, X1, Y0, Z1,
                                        BX1 || BY0 || BZ1, Samp->BorderColor,
                                        /*ApplySwizzle=*/1);
  femeRTResidencyTap(Img,
                     femeRTResidencyWeight(Wy) && femeRTResidencyWeight(Wz));
  FemeRTv4f32 T011 = femeRTFetchTexel3D(Img, Level, X0, Y1, Z1,
                                        BX0 || BY1 || BZ1, Samp->BorderColor,
                                        /*ApplySwizzle=*/1);
  femeRTResidencyTap(Img, femeRTResidencyWeight(Wx) &&
                              femeRTResidencyWeight(Wy) &&
                              femeRTResidencyWeight(Wz));
  FemeRTv4f32 T111 = femeRTFetchTexel3D(Img, Level, X1, Y1, Z1,
                                        BX1 || BY1 || BZ1, Samp->BorderColor,
                                        /*ApplySwizzle=*/1);
  femeRTResidencyTap(Img, 1);
  // (Roadmap K6g) Same min/max-replaces-blend rule as `femeRTSampleLinear2D`,
  // reduced across all eight corners rather than four.
  if (Samp->ReductionMode == /*Min=*/1)
    return femeRTv4f32Min(
        femeRTv4f32Min(femeRTv4f32Min(T000, T100), femeRTv4f32Min(T010, T110)),
        femeRTv4f32Min(femeRTv4f32Min(T001, T101), femeRTv4f32Min(T011, T111)));
  if (Samp->ReductionMode == /*Max=*/2)
    return femeRTv4f32Max(
        femeRTv4f32Max(femeRTv4f32Max(T000, T100), femeRTv4f32Max(T010, T110)),
        femeRTv4f32Max(femeRTv4f32Max(T001, T101), femeRTv4f32Max(T011, T111)));
  FemeRTv4f32 Top0 = T000 + (T100 - T000) * Wx;
  FemeRTv4f32 Bottom0 = T010 + (T110 - T010) * Wx;
  FemeRTv4f32 Slice0 = Top0 + (Bottom0 - Top0) * Wy;
  FemeRTv4f32 Top1 = T001 + (T101 - T001) * Wx;
  FemeRTv4f32 Bottom1 = T011 + (T111 - T011) * Wx;
  FemeRTv4f32 Slice1 = Top1 + (Bottom1 - Top1) * Wy;
  return Slice0 + (Slice1 - Slice0) * Wz;
}

// (Roadmap L66(a)) Filters a `Plain3D` image at normalized coordinates
// `(U, V, W)`, given an already biased-and-clamped level-of-detail value
// `ClampedLod` -- the volumetric counterpart of `femeRTSampleFiltered2D`
// above, making the same mag/min-filter (`femeRTUseLinearFilter`) and
// trilinear-mip-blend (`femeRTSelectMipLevels`) decisions; `OffsetX`/
// `OffsetY`/`OffsetZ` (roadmap L67(c)) mirror `femeRTSampleFiltered2D`'s
// own `OffsetX`/`OffsetY`, widened to a real third, depth-axis component
// (see `femeRTSamplePoint3D`'s own updated doc). `Bias`/`MinLodClamp`
// (roadmap L67(a)) are applied by the caller before `ClampedLod` is even
// computed (mirroring `femeRTSampleFiltered1D`'s own identical division
// of labor), so this function itself needs no operand of its own for
// either.
__attribute__((always_inline)) static FemeRTv4f32
femeRTSampleFiltered3D(const FemeRTImageDescriptor *Img,
                       const FemeRTSamplerDescriptor *Samp, float U, float V,
                       float W, float ClampedLod, int32_t OffsetX,
                       int32_t OffsetY, int32_t OffsetZ) {
  _Bool UseLinear = femeRTUseLinearFilter(ClampedLod, Samp);
  FemeRTMipTrilinearPlan MipPlan = femeRTSelectMipLevels(Img, ClampedLod);
  _Bool Trilinear = Samp->MipFilter == 1 && MipPlan.Level0 != MipPlan.Level1;
  uint32_t Level0 = Trilinear ? MipPlan.Level0 : femeRTNearestMipLevel(MipPlan);
  femeRTResidencyLevel(Img, Trilinear ? MipPlan.Frac : 0.0f, /*Upper=*/0);
  FemeRTv4f32 Lo =
      UseLinear ? femeRTSampleLinear3D(Img, Samp, U, V, W, Level0, OffsetX,
                                       OffsetY, OffsetZ)
               : femeRTSamplePoint3D(Img, Samp, U, V, W, Level0, OffsetX,
                                     OffsetY, OffsetZ);
  if (!Trilinear)
    return Lo;
  femeRTResidencyLevel(Img, MipPlan.Frac, /*Upper=*/1);
  FemeRTv4f32 Hi =
      UseLinear ? femeRTSampleLinear3D(Img, Samp, U, V, W, MipPlan.Level1,
                                       OffsetX, OffsetY, OffsetZ)
               : femeRTSamplePoint3D(Img, Samp, U, V, W, MipPlan.Level1,
                                     OffsetX, OffsetY, OffsetZ);
  femeRTResidencyLevel(Img, 0.0f, /*Upper=*/0);
  if (Samp->ReductionMode == /*Min=*/1)
    return femeRTv4f32Min(Lo, Hi);
  if (Samp->ReductionMode == /*Max=*/2)
    return femeRTv4f32Max(Lo, Hi);
  return Lo + (Hi - Lo) * MipPlan.Frac;
}

// (Roadmap L66(a)) The volumetric counterpart of `femeRTPlanImplicitLod1D`
// above, for an implicit-LOD `Plain3D` color sample: the same texel-space
// "scale factor" construction extended to a third, depth axis, still
// isotropic-only (no anisotropic multi-tap footprint) -- mirroring
// `femeRTPlanImplicitLod1D`'s own reasoning for staying isotropic-only
// (no real CTS case exercises anisotropic filtering against a volume
// texture, and the Vulkan spec itself never defines a meaningfully
// different anisotropic footprint for a third axis with no screen-space
// analogue). Returns just the plain (unclamped) LOD; the caller still
// applies `femeRTComputeClampedLod` itself, mirroring every other
// implicit-LOD path's own division of labor.
__attribute__((always_inline)) static float
femeRTPlanImplicitLod3D(const FemeRTImageDescriptor *Img, float DUdX,
                        float DUdY, float DVdX, float DVdY, float DWdX,
                        float DWdY) {
  float Ux = DUdX * (float)Img->Width, Uy = DUdY * (float)Img->Width;
  float Vx = DVdX * (float)Img->Height, Vy = DVdY * (float)Img->Height;
  float Wx = DWdX * (float)Img->Depth, Wy = DWdY * (float)Img->Depth;
  float Px = __builtin_sqrtf(Ux * Ux + Vx * Vx + Wx * Wx);
  float Py = __builtin_sqrtf(Uy * Uy + Vy * Vy + Wy * Wy);
  float Pmax = Px > Py ? Px : Py;
  return Pmax <= 0.0f ? -__builtin_inff() : femeRTFastLog2(Pmax);
}

// `feme.cpu.image.sample.3d.v4f32` (roadmap L66(a), extended with a real
// `Bias`/`MinLodClamp` pair by roadmap L67(a) and a real `ConstOffset`
// triple by roadmap L67(c)): samples a `Plain3D` sampled image at
// normalized coordinates `(U, V, W)`, the volumetric counterpart of
// `feme.cpu.image.sample.2d.v4f32` above -- same mag/min and mip
// filter-selection logic (`femeRTSampleFiltered3D`), same
// implicit-vs-explicit LOD split (`femeRTPlanImplicitLod3D` in place of
// `femeRTPlanImplicitLod`/`femeRTPlanImplicitLod1D`, since no real CTS
// case exercises anisotropic filtering against this shape -- see its own
// doc), and the same `Bias`/`MinLodClamp` pair `femeCpuImageSample1DV4F32`
// carries (roadmap L61(c)), threaded through to `femeRTComputeClampedLod`
// in place of the previous hardcoded `0.0f`/`-inf` no-op values.
// `OffsetX`/`OffsetY`/`OffsetZ` (roadmap L67(c)) mirror
// `femeCpuImageSample2DV4F32`'s own `OffsetX`/`OffsetY`, widened to a real
// third, depth-axis component (see `femeRTSamplePoint3D`'s own updated
// doc) -- threaded straight through to `femeRTSampleFiltered3D`, unlike
// `Bias`/`MinLodClamp` above, which are consumed by this function itself
// before `femeRTSampleFiltered3D` is even called. Still no `Grad`
// operand -- its own follow-on roadmap L67(b) sub-item.
FemeRTv4f32 femeCpuImageSample3DV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float W,
    float DUdX, float DUdY, float DVdX, float DVdY, float DWdX, float DWdY,
    float Lod, _Bool UseExplicitLod, float Bias, int32_t OffsetX,
    int32_t OffsetY, int32_t OffsetZ, float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.sample.3d.v4f32");

__attribute__((always_inline)) static FemeRTv4f32 femeCpuImageSample3DV4F32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float U, float V, float W, float DUdX, float DUdY, float DVdX, float DVdY,
    float DWdX, float DWdY, float Lod, _Bool UseExplicitLod, float Bias,
    int32_t OffsetX, int32_t OffsetY, int32_t OffsetZ, float MinLodClamp,
    _Bool Mask) {
  FemeRTv4f32 Zero = {0.0f, 0.0f, 0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  float RawLod = UseExplicitLod
                     ? Lod
                     : femeRTPlanImplicitLod3D(&Img, DUdX, DUdY, DVdX, DVdY,
                                               DWdX, DWdY);
  // `UseExplicitLod=1` always -- see `femeCpuImageSample1DV4F32`'s own
  // identical comment above; `MinLodClamp`/`Bias` are now real
  // caller-supplied values (roadmap L67(a)), not hardcoded no-ops.
  float ClampedLod = femeRTComputeClampedLod(RawLod, /*UseExplicitLod=*/1,
                                            &Samp, /*InstructionMinLod=*/
                                            MinLodClamp,
                                            /*InstructionBias=*/Bias);
  return femeRTSampleFiltered3D(&Img, &Samp, U, V, W, ClampedLod, OffsetX,
                                OffsetY, OffsetZ);
}

__attribute__((always_inline)) FemeRTv4f32 femeCpuImageSample3DV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float W,
    float DUdX, float DUdY, float DVdX, float DVdY, float DWdX, float DWdY,
    float Lod, _Bool UseExplicitLod, float Bias, int32_t OffsetX,
    int32_t OffsetY, int32_t OffsetZ, float MinLodClamp, _Bool Mask) {
  return femeCpuImageSample3DV4F32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, U, V, W, DUdX, DUdY, DVdX, DVdY, DWdX, DWdY, Lod,
      UseExplicitLod, Bias, OffsetX, OffsetY, OffsetZ, MinLodClamp, Mask);
}

uint32_t femeCpuImageSample3DV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float W,
    float DUdX, float DUdY, float DVdX, float DVdY, float DWdX, float DWdY,
    float Lod, _Bool UseExplicitLod, float Bias, int32_t OffsetX,
    int32_t OffsetY, int32_t OffsetZ, float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.sample.3d.v4f32.status");

__attribute__((always_inline)) uint32_t femeCpuImageSample3DV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float W,
    float DUdX, float DUdY, float DVdX, float DVdY, float DWdX, float DWdY,
    float Lod, _Bool UseExplicitLod, float Bias, int32_t OffsetX,
    int32_t OffsetY, int32_t OffsetZ, float MinLodClamp, _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageSample3DV4F32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, U, V, W, DUdX, DUdY, DVdX, DVdY, DWdX, DWdY,
      Lod, UseExplicitLod, Bias, OffsetX, OffsetY, OffsetZ, MinLodClamp, Mask);
  return Ctx.Status;
}

// (Roadmap L55) Depth-comparison sampling against a normalized
// (fixed-point) depth format -- today, only `D16_UNORM` (format `31`) --
// must clamp both the shader-supplied compare reference and the fetched
// depth value to `[0, 1]` before comparing, matching VK-GL-CTS's own
// reference oracle (`tcuTexture.cpp`'s `execCompare`, gated on its own
// `isFixedPointDepth` flag) and the Vulkan spec's own depth-compare
// operation (16.5, "Depth Compare Operation"): a `D16_UNORM` texel can
// never itself represent a value outside `[0, 1]`, so an app-supplied
// reference value outside that range is defined to clamp, not to always
// trivially pass/fail every comparison against it. `D32_FLOAT` (format
// `32`) is the floating-point case VK-GL-CTS's own `isFixedPointDepth`
// leaves unclamped -- a float depth format can genuinely store (and
// compare against) an out-of-`[0,1]` value, so no clamping happens
// there. This mirrors `isFixedPointDepthTextureFormat`'s own
// `D`/`R`-order channel-class check, simplified to feme's own small,
// fixed set of supported depth formats.
__attribute__((always_inline)) static _Bool
femeRTIsFixedPointDepthFormat(uint32_t Format) {
  return Format == 31; // D16_UNORM.
}

// Applies `SamplerCompareFunc` `Func` as `Ref Func StoredTexel` (Direct3D's
// `SamplerComparisonFunc`/Vulkan's `VkCompareOp` convention), returning
// `1.0f` for pass and `0.0f` for fail. `IsFixedPointDepth` (roadmap L55,
// see `femeRTIsFixedPointDepthFormat` above) clamps both `Ref` and
// `Texel` to `[0, 1]` first when set, matching a normalized depth
// format's own real representable range.
__attribute__((always_inline)) static float
femeRTApplyCompare(uint32_t Func, float Ref, float Texel,
                   _Bool IsFixedPointDepth) {
  if (IsFixedPointDepth) {
    Ref = Ref < 0.0f ? 0.0f : (Ref > 1.0f ? 1.0f : Ref);
    Texel = Texel < 0.0f ? 0.0f : (Texel > 1.0f ? 1.0f : Texel);
  }
  switch (Func) {
  case 0: // Never
    return 0.0f;
  case 1: // Less
    return Ref < Texel ? 1.0f : 0.0f;
  case 2: // Equal
    return Ref == Texel ? 1.0f : 0.0f;
  case 3: // LessEqual
    return Ref <= Texel ? 1.0f : 0.0f;
  case 4: // Greater
    return Ref > Texel ? 1.0f : 0.0f;
  case 5: // NotEqual
    return Ref != Texel ? 1.0f : 0.0f;
  case 6: // GreaterEqual
    return Ref >= Texel ? 1.0f : 0.0f;
  case 7: // Always
    return 1.0f;
  default:
    return 0.0f;
  }
}

// `feme.cpu.image.sample.2d.v4f32`: samples a 2D sampled image (an SRV-like
// texture, `FEME_IMAGE_SAMPLED == 1 << 0`) at normalized coordinates
// `(U, V)`, using `Samp`'s `MagFilter` or `MinFilter` (roadmap H16; picked
// per-sample by `femeRTUseLinearFilter`, per the Vulkan spec's own
// magnification/minification rule, not always `MagFilter`) to choose
// point or bilinear filtering within a mip level, and `Samp`'s `MipFilter`
// (roadmap H17; `femeRTSampleFiltered2D`) to choose between reading a
// single nearest level or blending the two adjacent levels the LOD falls
// between. An explicit-LOD sample (`UseExplicitLod`) reads `Lod`'s own
// level(s) directly (SPIR-V forbids a `Bias` operand alongside an
// explicit `Lod`, so `Bias` is always `0.0f` in that case); an
// implicit-LOD one instead derives its own level -- and, when `Samp`
// enables anisotropic filtering, a multi-tap anisotropic footprint --
// from the caller's own screen-space partial derivatives of `(U, V)`
// (`DUdX`/`DUdY`/`DVdX`/`DVdY`, roadmap H7i; see `femeRTPlanImplicitLod`),
// ignoring `Lod` entirely in that case; `Bias` (roadmap L58) is an
// additional per-instruction term (SPIR-V's own `Bias` image operand,
// GLSL's `texture(sampler, coord, bias)`) added to that derived LOD
// alongside the sampler's own `mipLodBias` (see `femeRTComputeClampedLod`'s
// own doc). An inactive lane, an unsampled or unwritten image, reads as
// zero (see "Bounds checking").
FemeRTv4f32 femeCpuImageSample2DV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float DUdX,
    float DUdY, float DVdX, float DVdY, float Lod, _Bool UseExplicitLod,
    float Bias, int32_t OffsetX, int32_t OffsetY, float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.sample.2d.v4f32");

__attribute__((always_inline)) static FemeRTv4f32 femeCpuImageSample2DV4F32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float U, float V, float DUdX, float DUdY, float DVdX, float DVdY, float Lod,
    _Bool UseExplicitLod, float Bias, int32_t OffsetX, int32_t OffsetY,
    float MinLodClamp, _Bool Mask) {
  FemeRTv4f32 Zero = {0.0f, 0.0f, 0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  // Roadmap L125(w): an unnormalized-coordinate sampler's `U`/`V` are
  // already texel-space (level 0 only), not the `[0, 1)` range every
  // computation below assumes -- rescale once, up front.
  _Bool IsUnnormalized =
      (Samp.Flags & 4u) != 0; // FEME_SAMPLER_UNNORMALIZED_COORDINATES.
  U = femeRTUnnormalizeCoord(U, Img.Width, IsUnnormalized);
  V = femeRTUnnormalizeCoord(V, Img.Height, IsUnnormalized);

  if (UseExplicitLod) {
    // SPIR-V's `MinLod`/`Bias` image operands only ever combine with an
    // implicit-LOD sample (see `ImageSampleImplicitLodPattern`'s own
    // comment) -- `MinLodClamp` is always `-INFINITY` (a no-op) and
    // `Bias` is always `0.0f` whenever `UseExplicitLod` is set.
    float ClampedLod = femeRTComputeClampedLod(Lod, /*UseExplicitLod=*/1,
                                               &Samp, MinLodClamp, Bias);
    return femeRTSampleFiltered2D(&Img, &Samp, U, V, /*Layer=*/0, ClampedLod,
                                  OffsetX, OffsetY);
  }

  FemeRTImplicitLodPlan Plan = femeRTPlanImplicitLod(
      &Img, &Samp, DUdX, DUdY, DVdX, DVdY, MinLodClamp, Bias);
  if (Plan.TapCount <= 1)
    return femeRTSampleFiltered2D(&Img, &Samp, U, V, /*Layer=*/0,
                                  Plan.ClampedLod, OffsetX, OffsetY);

  return femeRTSampleAnisotropic2D(&Img, &Samp, U, V, /*Layer=*/0, &Plan,
                                   OffsetX, OffsetY);
}

__attribute__((always_inline)) FemeRTv4f32 femeCpuImageSample2DV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float DUdX,
    float DUdY, float DVdX, float DVdY, float Lod, _Bool UseExplicitLod,
    float Bias, int32_t OffsetX, int32_t OffsetY, float MinLodClamp,
    _Bool Mask) {
  return femeCpuImageSample2DV4F32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, U, V, DUdX, DUdY, DVdX, DVdY, Lod, UseExplicitLod, Bias,
      OffsetX, OffsetY, MinLodClamp, Mask);
}

uint32_t femeCpuImageSample2DV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float DUdX,
    float DUdY, float DVdX, float DVdY, float Lod, _Bool UseExplicitLod,
    float Bias, int32_t OffsetX, int32_t OffsetY, float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.sample.2d.v4f32.status");

__attribute__((always_inline)) uint32_t femeCpuImageSample2DV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float DUdX,
    float DUdY, float DVdX, float DVdY, float Lod, _Bool UseExplicitLod,
    float Bias, int32_t OffsetX, int32_t OffsetY, float MinLodClamp,
    _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageSample2DV4F32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, U, V, DUdX, DUdY, DVdX, DVdY, Lod,
      UseExplicitLod, Bias, OffsetX, OffsetY, MinLodClamp, Mask);
  return Ctx.Status;
}

// Nearest-filtered sample of an integer-channel (`_UINT`/`_SINT`) image,
// for `feme.cpu.image.sample.2d.v4i32` -- the integer counterpart of
// `femeCpuImageSample2DV4F32` above. Unlike that function, this always
// reads a single mip level via `femeRTNearestMipLevel` and never
// bilinearly/trilinearly blends, regardless of `Samp`'s own
// filter/mipmap-mode fields: the Vulkan spec requires a `VkSampler` bound
// against an integer-format image to already use
// `VK_FILTER_NEAREST`/`VK_SAMPLER_MIPMAP_MODE_NEAREST` (enforced by
// validation before this driver ever sees the call), but this function is
// still defensive about it rather than trusting the caller, matching this
// file's general style elsewhere. (Roadmap L262): `DUdX`/`DUdY`/`DVdX`/
// `DVdY`/`UseExplicitLod`/`Bias`/`MinLodClamp` mirror
// `femeCpuImageSample2DV4F32`'s own identical parameters -- confirmed via
// real `dEQP-VK.glsl.texture_functions.texturebias.*isampler2d*`/
// `*usampler2d*` and `texturegrad*` CTS cases that GLSL legally emits
// `Bias`/`Grad` against an integer sampler (the previous unconditional
// rejection of both, and of `MinLodClamp`, was itself the bug -- see
// `hasOnlySupportedImageUses`'s own updated comment); only the single
// resulting `Plan.ClampedLod` is ever used for the one nearest tap below,
// never `Plan.TapCount`'s multi-tap anisotropic footprint, since Vulkan
// mandates `NEAREST` filtering/mipmapping for every integer-format image
// regardless of the sampler's own anisotropy settings.
FemeRTv4i32 femeCpuImageSample2DV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float DUdX,
    float DUdY, float DVdX, float DVdY, float Lod, _Bool UseExplicitLod,
    float Bias, int32_t OffsetX, int32_t OffsetY, float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.sample.2d.v4i32");

__attribute__((always_inline)) static FemeRTv4i32 femeCpuImageSample2DV4I32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float U, float V, float DUdX, float DUdY, float DVdX, float DVdY, float Lod,
    _Bool UseExplicitLod, float Bias, int32_t OffsetX, int32_t OffsetY,
    float MinLodClamp, _Bool Mask) {
  FemeRTv4i32 Zero = {0, 0, 0, 0};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  // Roadmap L125(w): rescale texel-space `U`/`V` back to normalized
  // `[0, 1)` for an unnormalized-coordinate sampler -- see
  // `femeCpuImageSample2DV4F32`'s own identical rescale above.
  _Bool IsUnnormalized =
      (Samp.Flags & 4u) != 0; // FEME_SAMPLER_UNNORMALIZED_COORDINATES.
  U = femeRTUnnormalizeCoord(U, Img.Width, IsUnnormalized);
  V = femeRTUnnormalizeCoord(V, Img.Height, IsUnnormalized);

  // Roadmap L262: `ClampedLod` now comes from the same real `Bias`/
  // `Grad`-derivative/`MinLodClamp` math `femeCpuImageSample2DV4F32`
  // uses, in place of the previous hardcoded explicit-LOD-only call.
  float ClampedLod;
  if (UseExplicitLod) {
    ClampedLod = femeRTComputeClampedLod(Lod, /*UseExplicitLod=*/1, &Samp,
                                         MinLodClamp, Bias);
  } else {
    FemeRTImplicitLodPlan Plan = femeRTPlanImplicitLod(
        &Img, &Samp, DUdX, DUdY, DVdX, DVdY, MinLodClamp, Bias);
    ClampedLod = Plan.ClampedLod;
  }
  FemeRTMipTrilinearPlan MipPlan = femeRTSelectMipLevels(&Img, ClampedLod);
  uint32_t Level = femeRTNearestMipLevel(MipPlan);
  uint32_t LevelWidth = femeRTMipExtent(Img.Width, Level);
  uint32_t LevelHeight = femeRTMipExtent(Img.Height, Level);
  int32_t X = (int32_t)__builtin_floorf(U * (float)LevelWidth) + OffsetX;
  int32_t Y = (int32_t)__builtin_floorf(V * (float)LevelHeight) + OffsetY;
  _Bool BorderX = 0, BorderY = 0;
  int32_t AddrX = femeRTApplyAddressMode(X, (int32_t)LevelWidth,
                                         Samp.AddressU, &BorderX);
  int32_t AddrY = femeRTApplyAddressMode(Y, (int32_t)LevelHeight,
                                         Samp.AddressV, &BorderY);
  if (BorderX || BorderY) {
    // Roadmap L125(v): `femeRTExpandBorderColorForFormatI32` recovers
    // `Samp`'s own real border color (not a fixed `{0, 0, 0, 1}` default
    // -- see that helper's own comment for why `FemeRTSamplerDescriptor`
    // needs no new integer-typed storage to do this) and masks it per
    // `Img.Format`'s stored-component count. (Roadmap L125(q)): this
    // default must still go through the image view's own swizzle like
    // any other tap (`femeRTFetchTexel2DI32`'s own in-bounds branch
    // already does this, via `ApplySwizzle`) -- confirmed via a real CTS
    // case,
    // `sampler.border_swizzle.r16_sint.barg.transparent_black.no_gather.*`,
    // that this row's own former "no real CTS case is known" claim no
    // longer holds.
    FemeRTv4i32 Border = femeRTSamplerBorderI32(&Samp, Img.Format);
    return femeRTApplyImageSwizzleI32(Border, Img.Swizzle);
  }
  return femeRTFetchTexel2DI32(&Img, Level, /*Layer=*/0, AddrX, AddrY,
                               /*Sample=*/0, /*ApplySwizzle=*/1);
}

__attribute__((always_inline)) FemeRTv4i32 femeCpuImageSample2DV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float DUdX,
    float DUdY, float DVdX, float DVdY, float Lod, _Bool UseExplicitLod,
    float Bias, int32_t OffsetX, int32_t OffsetY, float MinLodClamp,
    _Bool Mask) {
  return femeCpuImageSample2DV4I32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, U, V, DUdX, DUdY, DVdX, DVdY, Lod, UseExplicitLod, Bias,
      OffsetX, OffsetY, MinLodClamp, Mask);
}

uint32_t femeCpuImageSample2DV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float DUdX,
    float DUdY, float DVdX, float DVdY, float Lod, _Bool UseExplicitLod,
    float Bias, int32_t OffsetX, int32_t OffsetY, float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.sample.2d.v4i32.status");

__attribute__((always_inline)) uint32_t femeCpuImageSample2DV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float DUdX,
    float DUdY, float DVdX, float DVdY, float Lod, _Bool UseExplicitLod,
    float Bias, int32_t OffsetX, int32_t OffsetY, float MinLodClamp,
    _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageSample2DV4I32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, U, V, DUdX, DUdY, DVdX, DVdY, Lod,
      UseExplicitLod, Bias, OffsetX, OffsetY, MinLodClamp, Mask);
  return Ctx.Status;
}

// (Roadmap L125(b)) The `Plain1D` counterpart of `femeCpuImageSample2DV4I32`
// above, for `feme.cpu.image.sample.1d.v4i32` -- mirrors that function's
// structure exactly, but addresses only a single (`X`) axis, matching
// `femeCpuImageSample1DV4F32`'s own relationship to
// `femeCpuImageSample2DV4F32`. (Roadmap L262): `DUdX`/`DUdY`/
// `UseExplicitLod`/`Bias`/`Offset`/`MinLodClamp` mirror
// `femeCpuImageSample1DV4F32`'s own identical parameters -- see
// `femeCpuImageSample2DV4I32`'s own updated doc for why real `Bias`/
// `Grad`/`MinLodClamp` support is now correct here.
FemeRTv4i32 femeCpuImageSample1DV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float DUdX,
    float DUdY, float Lod, _Bool UseExplicitLod, float Bias, int32_t Offset,
    float MinLodClamp, _Bool Mask) asm("feme.cpu.image.sample.1d.v4i32");

__attribute__((always_inline)) FemeRTv4i32 femeCpuImageSample1DV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float DUdX,
    float DUdY, float Lod, _Bool UseExplicitLod, float Bias, int32_t Offset,
    float MinLodClamp, _Bool Mask) {
  FemeRTv4i32 Zero = {0, 0, 0, 0};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  // Roadmap L125(w): rescale texel-space `U` back to normalized `[0, 1)`
  // for an unnormalized-coordinate sampler -- see
  // `femeCpuImageSample2DV4F32`'s own identical rescale above.
  U = femeRTUnnormalizeCoord(
      U, Img.Width,
      (Samp.Flags & 4u) != 0); // FEME_SAMPLER_UNNORMALIZED_COORDINATES.

  // Roadmap L262: real `Bias`/`Grad`-derivative/`MinLodClamp` math, in
  // place of the previous hardcoded explicit-LOD-only call -- mirrors
  // `femeCpuImageSample1DV4F32`'s own identical split.
  float RawLod =
      UseExplicitLod ? Lod : femeRTPlanImplicitLod1D(&Img, DUdX, DUdY);
  float ClampedLod =
      femeRTComputeClampedLod(RawLod, /*UseExplicitLod=*/1, &Samp,
                             /*InstructionMinLod=*/MinLodClamp,
                             /*InstructionBias=*/Bias);
  FemeRTMipTrilinearPlan MipPlan = femeRTSelectMipLevels(&Img, ClampedLod);
  uint32_t Level = femeRTNearestMipLevel(MipPlan);
  uint32_t LevelWidth = femeRTMipExtent(Img.Width, Level);
  int32_t X = (int32_t)__builtin_floorf(U * (float)LevelWidth) + Offset;
  _Bool BorderX = 0;
  int32_t AddrX = femeRTApplyAddressMode(X, (int32_t)LevelWidth,
                                         Samp.AddressU, &BorderX);
  if (BorderX) {
    // Roadmap L125(v): same femeRTExpandBorderColorForFormatI32 fix as
    // `femeCpuImageSample2DV4I32`'s own identical fallback above.
    FemeRTv4i32 Border = femeRTSamplerBorderI32(&Samp, Img.Format);
    return femeRTApplyImageSwizzleI32(Border, Img.Swizzle);
  }
  return femeRTFetchTexel1DI32(&Img, Level, AddrX, /*ApplySwizzle=*/1);
}

// (Roadmap L125(b)) The `Plain3D` counterpart of `femeCpuImageSample2DV4I32`
// above, for `feme.cpu.image.sample.3d.v4i32` -- mirrors that function's
// structure exactly, but addresses a third (`Z`, depth) axis too,
// matching `femeCpuImageSample3DV4F32`'s own relationship to
// `femeCpuImageSample2DV4F32`. No array layer to resolve (SPIR-V forbids
// an arrayed `Dim::3D` image), and `femeRTFetchTexel3DI32` already exists
// (reused by `feme.cpu.image.load.3d.v4i32`, roadmap H19c), so -- like
// `Array2D` before it -- no new low-level texel-fetch helper is needed
// here either. (Roadmap L262): `DUdX`/`DUdY`/`DVdX`/`DVdY`/`DWdX`/`DWdY`/
// `UseExplicitLod`/`Bias`/`MinLodClamp` mirror
// `femeCpuImageSample3DV4F32`'s own identical parameters -- see
// `femeCpuImageSample2DV4I32`'s own updated doc for why real `Bias`/
// `Grad`/`MinLodClamp` support is now correct here.
FemeRTv4i32 femeCpuImageSample3DV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float W,
    float DUdX, float DUdY, float DVdX, float DVdY, float DWdX, float DWdY,
    float Lod, _Bool UseExplicitLod, float Bias, int32_t OffsetX,
    int32_t OffsetY, int32_t OffsetZ, float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.sample.3d.v4i32");

__attribute__((always_inline)) static FemeRTv4i32 femeCpuImageSample3DV4I32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float U, float V, float W, float DUdX, float DUdY, float DVdX, float DVdY,
    float DWdX, float DWdY, float Lod, _Bool UseExplicitLod, float Bias,
    int32_t OffsetX, int32_t OffsetY, int32_t OffsetZ, float MinLodClamp,
    _Bool Mask) {
  FemeRTv4i32 Zero = {0, 0, 0, 0};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);

  // Roadmap L262: real `Bias`/`Grad`-derivative/`MinLodClamp` math, in
  // place of the previous hardcoded explicit-LOD-only call -- mirrors
  // `femeCpuImageSample3DV4F32`'s own identical split.
  float RawLod = UseExplicitLod
                     ? Lod
                     : femeRTPlanImplicitLod3D(&Img, DUdX, DUdY, DVdX, DVdY,
                                               DWdX, DWdY);
  float ClampedLod =
      femeRTComputeClampedLod(RawLod, /*UseExplicitLod=*/1, &Samp,
                             /*InstructionMinLod=*/MinLodClamp,
                             /*InstructionBias=*/Bias);
  FemeRTMipTrilinearPlan MipPlan = femeRTSelectMipLevels(&Img, ClampedLod);
  uint32_t Level = femeRTNearestMipLevel(MipPlan);
  uint32_t LevelWidth = femeRTMipExtent(Img.Width, Level);
  uint32_t LevelHeight = femeRTMipExtent(Img.Height, Level);
  uint32_t LevelDepth = femeRTMipExtent(Img.Depth, Level);
  int32_t X = (int32_t)__builtin_floorf(U * (float)LevelWidth) + OffsetX;
  int32_t Y = (int32_t)__builtin_floorf(V * (float)LevelHeight) + OffsetY;
  int32_t Z = (int32_t)__builtin_floorf(W * (float)LevelDepth) + OffsetZ;
  _Bool BorderX = 0, BorderY = 0, BorderZ = 0;
  int32_t AddrX = femeRTApplyAddressMode(X, (int32_t)LevelWidth,
                                         Samp.AddressU, &BorderX);
  int32_t AddrY = femeRTApplyAddressMode(Y, (int32_t)LevelHeight,
                                         Samp.AddressV, &BorderY);
  int32_t AddrZ = femeRTApplyAddressMode(Z, (int32_t)LevelDepth,
                                         Samp.AddressW, &BorderZ);
  if (BorderX || BorderY || BorderZ) {
    // Roadmap L125(v): same femeRTExpandBorderColorForFormatI32 fix as
    // `femeCpuImageSample2DV4I32`'s own identical fallback above.
    FemeRTv4i32 Border = femeRTSamplerBorderI32(&Samp, Img.Format);
    return femeRTApplyImageSwizzleI32(Border, Img.Swizzle);
  }
  return femeRTFetchTexel3DI32(&Img, Level, AddrX, AddrY, AddrZ,
                               /*ApplySwizzle=*/1);
}

__attribute__((always_inline)) FemeRTv4i32 femeCpuImageSample3DV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float W,
    float DUdX, float DUdY, float DVdX, float DVdY, float DWdX, float DWdY,
    float Lod, _Bool UseExplicitLod, float Bias, int32_t OffsetX,
    int32_t OffsetY, int32_t OffsetZ, float MinLodClamp, _Bool Mask) {
  return femeCpuImageSample3DV4I32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, U, V, W, DUdX, DUdY, DVdX, DVdY, DWdX, DWdY, Lod,
      UseExplicitLod, Bias, OffsetX, OffsetY, OffsetZ, MinLodClamp, Mask);
}

uint32_t femeCpuImageSample3DV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float W,
    float DUdX, float DUdY, float DVdX, float DVdY, float DWdX, float DWdY,
    float Lod, _Bool UseExplicitLod, float Bias, int32_t OffsetX,
    int32_t OffsetY, int32_t OffsetZ, float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.sample.3d.v4i32.status");

__attribute__((always_inline)) uint32_t femeCpuImageSample3DV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float W,
    float DUdX, float DUdY, float DVdX, float DVdY, float DWdX, float DWdY,
    float Lod, _Bool UseExplicitLod, float Bias, int32_t OffsetX,
    int32_t OffsetY, int32_t OffsetZ, float MinLodClamp, _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageSample3DV4I32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, U, V, W, DUdX, DUdY, DVdX, DVdY, DWdX, DWdY,
      Lod, UseExplicitLod, Bias, OffsetX, OffsetY, OffsetZ, MinLodClamp, Mask);
  return Ctx.Status;
}

// (Roadmap L52e) The raw, unclamped LOD `OpImageQueryLod`'s own second
// (`calculate.lod.unclamped`) lane reports, computed from the same
// texel-space "scale factor" construction `femeRTPlanImplicitLod` already
// uses for an ordinary implicit-LOD sample (`log2(Pmax)`, `Pmax` the
// larger of the footprint's two screen-axis extents) -- but, unlike that
// helper's own `Lod = 0.0f` convention for a zero-footprint (no
// measurable minification) input, `OpImageQueryLod`'s own reference
// semantics (`computeLodFromDerivates`,
// `vktShaderRenderTextureFunctionTests.cpp`) require `-infinity` here
// instead: a real sample query of a coordinate with no derivatives at all
// (e.g. every lane of a fragment-stage quad reading the exact same
// coordinate) is defined to report an unboundedly negative raw LOD, not
// the arbitrary `0.0` a real sample's own mip-level selection safely
// treats an all-zero footprint as (level 0 is a fine, if technically
// unjustified, choice for a case with nothing to minify; but a *query*
// caller is asking for the LOD value itself, so an equally-arbitrary
// `0.0` here would be an observably wrong answer, not just a merely
// suboptimal one). No anisotropy/multi-tap concept applies to a LOD query
// at all -- there is only ever one scalar LOD to report, unlike an actual
// multi-tap anisotropic sample's own per-tap levels.
__attribute__((always_inline)) static float
femeRTComputeUnclampedQueryLod(const FemeRTImageDescriptor *Img, float DUdX,
                               float DUdY, float DVdX, float DVdY) {
  float Ux = DUdX * (float)Img->Width, Uy = DUdY * (float)Img->Width;
  float Vx = DVdX * (float)Img->Height, Vy = DVdY * (float)Img->Height;
  float Px = __builtin_sqrtf(Ux * Ux + Vx * Vx);
  float Py = __builtin_sqrtf(Uy * Uy + Vy * Vy);
  float Pmax = Px > Py ? Px : Py;
  if (Pmax <= 0.0f)
    return -__builtin_inff();
  return femeRTFastLog2(Pmax);
}

// (Roadmap L194) The single-axis counterpart of
// `femeRTComputeUnclampedQueryLod` above, for a `Plain1D`/`Array1D`
// `OpImageQueryLod` -- the same texel-space "scale factor" construction,
// narrowed to this shape's own single addressed coordinate component,
// mirroring `femeRTPlanImplicitLod1D`'s own identical narrowing of
// `femeRTPlanImplicitLod` for an ordinary implicit-LOD `Plain1D`/
// `Array1D` sample. Unlike `femeRTPlanImplicitLod1D`'s own `0.0f`
// zero-footprint convention (a fine, if arbitrary, choice for a real
// sample's mip-level selection), this returns `-infinity` for a
// zero-footprint input instead, matching `femeRTComputeUnclampedQueryLod`'s
// own identical `-infinity` rationale (a query caller is asking for the
// LOD value itself, so an arbitrary `0.0` here would be an observably
// wrong answer, not just a merely suboptimal one).
__attribute__((always_inline)) static float
femeRTComputeUnclampedQueryLod1D(const FemeRTImageDescriptor *Img, float DUdX,
                                 float DUdY) {
  float Ux = DUdX * (float)Img->Width, Uy = DUdY * (float)Img->Width;
  float AbsUx = Ux < 0.0f ? -Ux : Ux;
  float AbsUy = Uy < 0.0f ? -Uy : Uy;
  float Pmax = AbsUx > AbsUy ? AbsUx : AbsUy;
  if (Pmax <= 0.0f)
    return -__builtin_inff();
  return femeRTFastLog2(Pmax);
}

// (Roadmap L229) The three-axis counterpart of
// `femeRTComputeUnclampedQueryLod` above, for a `Plain3D` `OpImageQueryLod`
// -- the same texel-space "scale factor" construction extended to a
// third, depth axis, mirroring `femeRTPlanImplicitLod3D`'s own identical
// widening of `femeRTPlanImplicitLod` for an ordinary implicit-LOD
// `Plain3D` sample (still isotropic-only, matching that function's own
// rationale: no real CTS case exercises anisotropic filtering against a
// volume texture, and Vulkan never defines a meaningfully different
// anisotropic footprint for a third axis with no screen-space analogue).
// Unlike `femeRTPlanImplicitLod3D`'s own `0.0f` zero-footprint convention
// (a fine, if arbitrary, choice for a real sample's mip-level selection),
// this returns `-infinity` for a zero-footprint input instead, matching
// `femeRTComputeUnclampedQueryLod`'s own identical `-infinity` rationale.
__attribute__((always_inline)) static float
femeRTComputeUnclampedQueryLod3D(const FemeRTImageDescriptor *Img, float DUdX,
                                 float DUdY, float DVdX, float DVdY,
                                 float DWdX, float DWdY) {
  float Ux = DUdX * (float)Img->Width, Uy = DUdY * (float)Img->Width;
  float Vx = DVdX * (float)Img->Height, Vy = DVdY * (float)Img->Height;
  float Wx = DWdX * (float)Img->Depth, Wy = DWdY * (float)Img->Depth;
  float Px = __builtin_sqrtf(Ux * Ux + Vx * Vx + Wx * Wx);
  float Py = __builtin_sqrtf(Uy * Uy + Vy * Vy + Wy * Wy);
  float Pmax = Px > Py ? Px : Py;
  if (Pmax <= 0.0f)
    return -__builtin_inff();
  return femeRTFastLog2(Pmax);
}

// (Roadmap L52e) The clamped "level" `OpImageQueryLod`'s own first
// (`calculate.lod`) lane reports: \p UnclampedLod (already biased and
// min/max-clamped by `femeRTComputeClampedLod`, the same as an ordinary
// implicit-LOD sample's own mip level derivation) further clamped to
// `Img`'s own valid mip-level range `[0, MipLevels - 1]`, then --
// mirroring the CTS reference oracle's own `computeLevelFromLod`
// (`vktShaderRenderTextureFunctionTests.cpp`) -- either rounded to the
// nearest whole level (`Samp->MipFilter == 0`, `VK_SAMPLER_MIPMAP_MODE_
// NEAREST`, the same "round to nearest, ties up" convention
// `femeRTNearestMipLevel` already uses for an ordinary nearest-mipmap
// sample) or returned as the unrounded fractional value (`MipFilter ==
// 1`, `VK_SAMPLER_MIPMAP_MODE_LINEAR`, whose real per-pixel sample would
// itself blend two adjacent levels by this same fraction, so the query
// reports that continuous value rather than rounding it away). A
// non-mipmapped image (`MipLevels <= 1`, no second level to ever pick
// between) always reports exactly `0.0`, matching the reference oracle's
// own unconditional special case for that configuration.
__attribute__((always_inline)) static float
femeRTComputeClampedQueryLevel(const FemeRTImageDescriptor *Img,
                               const FemeRTSamplerDescriptor *Samp,
                               float ClampedLod) {
  if (Img->MipLevels <= 1)
    return 0.0f;
  float MaxLevel = (float)(Img->MipLevels - 1);
  float Level = __builtin_fmaxf(0.0f, __builtin_fminf(ClampedLod, MaxLevel));
  if (Samp->MipFilter != 0) // VK_SAMPLER_MIPMAP_MODE_LINEAR.
    return Level;
  // VK_SAMPLER_MIPMAP_MODE_NEAREST: round to the nearest whole level, the
  // same "round half up" convention `femeRTNearestMipLevel` uses (a
  // `Frac == 0.5` tie rounds up), reimplemented directly on the
  // continuous `Level` here rather than routing through
  // `femeRTSelectMipLevels`'s own two-adjacent-level `FemeRTMipTrilinear
  // Plan` shape, which this scalar-result query has no use for.
  float Rounded = __builtin_floorf(Level + 0.5f);
  return __builtin_fminf(Rounded, MaxLevel);
}

// `feme.cpu.image.querylod.2d.v2f32` (roadmap L52e): `Plain2D`'s own
// `OpImageQueryLod` runtime entry point -- see `ImageCallKind::QueryLod2D`
// (`ImageCalls.h`) for its `<2 x float>` result's own lane convention
// (lane 0 the clamped level, lane 1 the raw unclamped LOD). Unlike
// `femeCpuImageSample2DV4F32`, there is no `(U, V)` coordinate operand at
// all -- a LOD query's result depends only on the coordinate's own
// screen-space derivatives and the image's dimensions, never the
// coordinate value itself -- and no `Lod`/`UseExplicitLod`/offset/
// `MinLodClamp` operands either, since `OpImageQueryLod` always measures
// an implicit LOD from real derivatives, with no explicit-LOD form and no
// per-instruction `MinLod`/`ConstOffset` image operands of its own to
// thread through. An inactive lane, an unsampled image, or a null
// sampler reads as `{0.0, 0.0}` (see "Bounds checking"), the same
// convention `femeCpuImageSample2DV4F32` uses for its own all-zero
// `Zero` case.
FemeRTv2f32 femeCpuImageQueryLod2DV2F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DUdX, float DUdY,
    float DVdX, float DVdY,
    _Bool Mask) asm("feme.cpu.image.querylod.2d.v2f32");

__attribute__((always_inline)) FemeRTv2f32 femeCpuImageQueryLod2DV2F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DUdX, float DUdY,
    float DVdX, float DVdY, _Bool Mask) {
  FemeRTv2f32 Zero = {0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);

  float UnclampedLod =
      femeRTComputeUnclampedQueryLod(&Img, DUdX, DUdY, DVdX, DVdY);
  // Roadmap L52e design note: unlike an ordinary implicit-LOD sample
  // (`femeRTPlanImplicitLod`, whose `InstructionMinLod` models SPIR-V's
  // own per-instruction `MinLod` operand), `OpImageQueryLod` has no such
  // operand of its own -- `-infinity` (a no-op floor) is always passed
  // here. `femeRTComputeClampedLod` still applies here unchanged: its own
  // sampler-bias-plus-min/max-clamp logic is exactly what a real implicit
  // sample of this same coordinate would also apply before mip-level
  // selection, matching the CTS reference oracle's own
  // `computeLevelFromLod`.
  float ClampedLod = femeRTComputeClampedLod(UnclampedLod,
                                             /*UseExplicitLod=*/1, &Samp,
                                             /*InstructionMinLod=*/-__builtin_inff(),
                                             /*InstructionBias=*/0.0f);
  float ClampedLevel = femeRTComputeClampedQueryLevel(&Img, &Samp, ClampedLod);
  return (FemeRTv2f32){ClampedLevel, UnclampedLod};
}

// `feme.cpu.image.querylod.1d.v2f32` (roadmap L194): `Plain1D`'s/
// `Array1D`'s own counterpart of `femeCpuImageQueryLod2DV2F32` above --
// HLSL's `Texture1D`/`Texture1DArray`'s own `CalculateLevelOfDetail`/
// `CalculateLevelOfDetailUnclamped` (`OpImageQueryLod` against a
// `Plain1D`/`Array1D`-shaped handle, confirmed via `spirv-dis` to share
// an identical bare-scalar coordinate and formula regardless of
// arrayness, the same way `femeCpuImageQueryLod2DV2F32` already serves
// both `Plain2D` and `Array2D`). Narrowed to this shape's own single
// addressed axis: `DUdX`/`DUdY` alone (via
// `femeRTComputeUnclampedQueryLod1D`, mirroring
// `femeRTPlanImplicitLod1D`'s own identical single-axis narrowing for an
// ordinary implicit-LOD sample), no `V` axis at all. The `<2 x float>`
// result's own lane convention (lane 0 clamped level, lane 1 raw
// unclamped LOD) and the same all-zero `{0.0, 0.0}` inactive-lane/
// unsampled-image/null-sampler convention are otherwise identical to
// `femeCpuImageQueryLod2DV2F32`'s own.
FemeRTv2f32 femeCpuImageQueryLod1DV2F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DUdX, float DUdY,
    _Bool Mask) asm("feme.cpu.image.querylod.1d.v2f32");

__attribute__((always_inline)) FemeRTv2f32 femeCpuImageQueryLod1DV2F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DUdX, float DUdY,
    _Bool Mask) {
  FemeRTv2f32 Zero = {0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);

  float UnclampedLod = femeRTComputeUnclampedQueryLod1D(&Img, DUdX, DUdY);
  // Same `-infinity` no-op `InstructionMinLod`/zero `InstructionBias`
  // convention `femeCpuImageQueryLod2DV2F32` uses -- see its own doc.
  float ClampedLod = femeRTComputeClampedLod(UnclampedLod,
                                             /*UseExplicitLod=*/1, &Samp,
                                             /*InstructionMinLod=*/-__builtin_inff(),
                                             /*InstructionBias=*/0.0f);
  float ClampedLevel = femeRTComputeClampedQueryLevel(&Img, &Samp, ClampedLod);
  return (FemeRTv2f32){ClampedLevel, UnclampedLod};
}

// `feme.cpu.image.querylod.3d.v2f32` (roadmap L229): `Plain3D`'s own
// counterpart of `femeCpuImageQueryLod2DV2F32` above -- HLSL's
// `Texture3D`'s own `CalculateLevelOfDetail`/
// `CalculateLevelOfDetailUnclamped` (`OpImageQueryLod` against a
// `Plain3D`-shaped handle, confirmed via `spirv-dis` to have a genuine
// 3-component coordinate, unlike `Plain2D`'s/`Plain1D`'s own
// arrayness-independent formula). Widened to this shape's own third,
// depth axis: `DUdX`/`DUdY`/`DVdX`/`DVdY`/`DWdX`/`DWdY` (via
// `femeRTComputeUnclampedQueryLod3D`, mirroring
// `femeRTPlanImplicitLod3D`'s own identical three-axis widening for an
// ordinary implicit-LOD sample). The `<2 x float>` result's own lane
// convention (lane 0 clamped level, lane 1 raw unclamped LOD) and the
// same all-zero `{0.0, 0.0}` inactive-lane/unsampled-image/null-sampler
// convention are otherwise identical to `femeCpuImageQueryLod2DV2F32`'s
// own.
FemeRTv2f32 femeCpuImageQueryLod3DV2F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DUdX, float DUdY,
    float DVdX, float DVdY, float DWdX, float DWdY,
    _Bool Mask) asm("feme.cpu.image.querylod.3d.v2f32");

__attribute__((always_inline)) FemeRTv2f32 femeCpuImageQueryLod3DV2F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DUdX, float DUdY,
    float DVdX, float DVdY, float DWdX, float DWdY, _Bool Mask) {
  FemeRTv2f32 Zero = {0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);

  float UnclampedLod = femeRTComputeUnclampedQueryLod3D(&Img, DUdX, DUdY, DVdX,
                                                        DVdY, DWdX, DWdY);
  // Same `-infinity` no-op `InstructionMinLod`/zero `InstructionBias`
  // convention `femeCpuImageQueryLod2DV2F32` uses -- see its own doc.
  float ClampedLod = femeRTComputeClampedLod(UnclampedLod,
                                             /*UseExplicitLod=*/1, &Samp,
                                             /*InstructionMinLod=*/-__builtin_inff(),
                                             /*InstructionBias=*/0.0f);
  float ClampedLevel = femeRTComputeClampedQueryLevel(&Img, &Samp, ClampedLod);
  return (FemeRTv2f32){ClampedLevel, UnclampedLod};
}

// `feme.cpu.image.getdimensions.2d.v2i32` (roadmap L70): a plain 2D
// image's mip-0 `(Width, Height)` extent -- GLSL's own `imageSize()`/
// `textureSize()` against a `sampler2D`/`image2D` with no explicit LOD
// argument (SPIR-V `OpImageQuerySize`, `llvm.spv.resource.getdimensions.xy`).
// Unlike every sample/fetch call above, this needs neither a sampler heap
// (a plain size query, not a filtered access) nor a coordinate of its own
// -- only the bound image's own identity. An inactive lane or an unbound
// (`!Img.Data`) handle reads as `{0, 0}`, mirroring
// `femeCpuImageQueryLod2DV2F32`'s own all-zero `Zero` case for the same
// two conditions.
FemeRTv2i32 femeCpuImageGetDimensions2DV2I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex,
    _Bool Mask) asm("feme.cpu.image.getdimensions.2d.v2i32");

__attribute__((always_inline)) FemeRTv2i32 femeCpuImageGetDimensions2DV2I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, _Bool Mask) {
  FemeRTv2i32 Zero = {0, 0};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data)
    return Zero;
  return (FemeRTv2i32){(int32_t)Img.Width, (int32_t)Img.Height};
}

// `feme.cpu.image.getdimensions.lod.2d.v2i32` (roadmap L72(d)): a plain 2D
// image's own `(Width, Height)` extent at an explicit, possibly non-zero
// mip level -- GLSL's `textureSize(sampler, lod)` (SPIR-V
// `OpImageQuerySizeLod`), unlike `femeCpuImageGetDimensions2DV2I32`'s own
// always-mip-0 query. `Lod` is clamped into `[0, MipLevels - 1]`
// defensively (mirroring `femeRTSelectMipLevels`'s own clamping of a real
// sampled LOD) before halving `Width`/`Height` that many times, the same
// `max(1, Dim >> Level)` math `Image.cpp`'s own
// `computeSubresourceLayouts` already uses to compute a real mip level's
// subresource extent. An inactive lane or an unbound (`!Img.Data`) handle
// reads as `{0, 0}`, mirroring `femeCpuImageGetDimensions2DV2I32`'s own
// identical convention.
//
// (Roadmap L75) `femeRTClampQuerySizeLodMip` below factors this same
// `Lod`-clamping step out for every other-shape
// `femeCpuImageGetDimensionsLod*` sibling this function's own doc
// introduces, so it is not repeated five more times.
__attribute__((always_inline)) static uint32_t
femeRTClampQuerySizeLodMip(const FemeRTImageDescriptor *Img, int32_t Lod) {
  uint32_t ClampedLod = Lod < 0 ? 0 : (uint32_t)Lod;
  if (ClampedLod > Img->MipLevels - 1)
    ClampedLod = Img->MipLevels - 1;
  return ClampedLod;
}

FemeRTv2i32 femeCpuImageGetDimensionsLod2DV2I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t Lod,
    _Bool Mask) asm("feme.cpu.image.getdimensions.lod.2d.v2i32");

__attribute__((always_inline)) FemeRTv2i32 femeCpuImageGetDimensionsLod2DV2I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t Lod, _Bool Mask) {
  FemeRTv2i32 Zero = {0, 0};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || Img.MipLevels == 0)
    return Zero;
  uint32_t ClampedLod = femeRTClampQuerySizeLodMip(&Img, Lod);
  uint32_t Width = Img.Width >> ClampedLod;
  uint32_t Height = Img.Height >> ClampedLod;
  return (FemeRTv2i32){(int32_t)(Width ? Width : 1),
                       (int32_t)(Height ? Height : 1)};
}

// `feme.cpu.image.getdimensions.lod.1d.i32` (roadmap L75): a plain 1D
// image's own `Width` extent at an explicit mip level -- GLSL's
// `textureSize(sampler1D, lod)`, which returns a bare scalar `int` rather
// than any vector width, unlike every other shape
// `femeCpuImageGetDimensionsLod2DV2I32` above's own doc introduces. Same
// `max(1, Width >> ClampedLod)` formula as that function's own `Width`
// lane, just with no `Height` companion (a 1D image has no second
// spatial axis). An inactive lane or an unbound handle reads as `0`,
// mirroring `femeCpuImageGetDimensionsLod2DV2I32`'s own all-zero
// convention.
int32_t femeCpuImageGetDimensionsLod1DI32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t Lod,
    _Bool Mask) asm("feme.cpu.image.getdimensions.lod.1d.i32");

__attribute__((always_inline)) int32_t femeCpuImageGetDimensionsLod1DI32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t Lod, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || Img.MipLevels == 0)
    return 0;
  uint32_t ClampedLod = femeRTClampQuerySizeLodMip(&Img, Lod);
  uint32_t Width = Img.Width >> ClampedLod;
  return (int32_t)(Width ? Width : 1);
}

// `feme.cpu.image.getdimensions.lod.1darray.v2i32` (roadmap L75): an
// arrayed 1D image's own `(Width, ArrayLayers)` extent at an explicit mip
// level -- GLSL's `textureSize(sampler1DArray, lod)`, returning
// `ivec2(width, layers)`. Unlike
// `femeCpuImageGetDimensionsLod2DV2I32`'s own second (`Height`) lane, a
// layer count never shrinks with mip level (only the physical per-layer
// extent does), so `ArrayLayers` is read unclamped/unshifted here. An
// inactive lane or an unbound handle reads as `{0, 0}`, mirroring
// `femeCpuImageGetDimensionsLod2DV2I32`'s own identical convention.
FemeRTv2i32 femeCpuImageGetDimensionsLod1DArrayV2I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t Lod,
    _Bool Mask) asm("feme.cpu.image.getdimensions.lod.1darray.v2i32");

__attribute__((always_inline)) FemeRTv2i32
femeCpuImageGetDimensionsLod1DArrayV2I32(const FemeRTImageDescriptor *ImageHeap,
                                         uint32_t ImageHeapCount,
                                         uint32_t ImageIndex, int32_t Lod,
                                         _Bool Mask) {
  FemeRTv2i32 Zero = {0, 0};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || Img.MipLevels == 0)
    return Zero;
  uint32_t ClampedLod = femeRTClampQuerySizeLodMip(&Img, Lod);
  uint32_t Width = Img.Width >> ClampedLod;
  return (FemeRTv2i32){(int32_t)(Width ? Width : 1), (int32_t)Img.ArrayLayers};
}

// `feme.cpu.image.getdimensions.lod.2darray.v3i32` (roadmap L75): an
// arrayed 2D image's own `(Width, Height, ArrayLayers)` extent at an
// explicit mip level -- GLSL's `textureSize(sampler2DArray, lod)`,
// returning `ivec3(width, height, layers)`. Like
// `femeCpuImageGetDimensionsLod1DArrayV2I32` above, only the first two
// lanes shrink with `Lod`; the third (`ArrayLayers`) does not. An
// inactive lane or an unbound handle reads as `{0, 0, 0}`, mirroring
// `femeCpuImageGetDimensionsLod2DV2I32`'s own identical convention.
FemeRTv3i32 femeCpuImageGetDimensionsLod2DArrayV3I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t Lod,
    _Bool Mask) asm("feme.cpu.image.getdimensions.lod.2darray.v3i32");

__attribute__((always_inline)) FemeRTv3i32
femeCpuImageGetDimensionsLod2DArrayV3I32(const FemeRTImageDescriptor *ImageHeap,
                                         uint32_t ImageHeapCount,
                                         uint32_t ImageIndex, int32_t Lod,
                                         _Bool Mask) {
  FemeRTv3i32 Zero = {0, 0, 0};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || Img.MipLevels == 0)
    return Zero;
  uint32_t ClampedLod = femeRTClampQuerySizeLodMip(&Img, Lod);
  uint32_t Width = Img.Width >> ClampedLod;
  uint32_t Height = Img.Height >> ClampedLod;
  return (FemeRTv3i32){(int32_t)(Width ? Width : 1),
                       (int32_t)(Height ? Height : 1),
                       (int32_t)Img.ArrayLayers};
}

// `feme.cpu.image.getdimensions.lod.3d.v3i32` (roadmap L75): a plain 3D
// (volume) image's own `(Width, Height, Depth)` extent at an explicit mip
// level -- GLSL's `textureSize(sampler3D, lod)`, returning `ivec3(width,
// height, depth)`. Unlike `femeCpuImageGetDimensionsLod2DArrayV3I32`'s own
// third (`ArrayLayers`) lane, a volume texture's `Depth` genuinely is a
// mip-chain dimension in its own right (SPIR-V/Vulkan halve a 3D image's
// depth alongside its width/height at each mip level, unlike an array's
// layer count, which never changes), so all three lanes shrink with
// `Lod` here. An inactive lane or an unbound handle reads as
// `{0, 0, 0}`, mirroring `femeCpuImageGetDimensionsLod2DV2I32`'s own
// identical convention.
FemeRTv3i32 femeCpuImageGetDimensionsLod3DV3I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t Lod,
    _Bool Mask) asm("feme.cpu.image.getdimensions.lod.3d.v3i32");

__attribute__((always_inline)) FemeRTv3i32 femeCpuImageGetDimensionsLod3DV3I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t Lod, _Bool Mask) {
  FemeRTv3i32 Zero = {0, 0, 0};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || Img.MipLevels == 0)
    return Zero;
  uint32_t ClampedLod = femeRTClampQuerySizeLodMip(&Img, Lod);
  uint32_t Width = Img.Width >> ClampedLod;
  uint32_t Height = Img.Height >> ClampedLod;
  uint32_t Depth = Img.Depth >> ClampedLod;
  return (FemeRTv3i32){(int32_t)(Width ? Width : 1),
                       (int32_t)(Height ? Height : 1),
                       (int32_t)(Depth ? Depth : 1)};
}

// `feme.cpu.image.getdimensions.lod.cubearray.v3i32` (roadmap L75): a
// cube-array image's own `(Width, Height, NumCubeArrayElements)` extent
// at an explicit mip level -- GLSL's `textureSize(samplerCubeArray,
// lod)`, returning `ivec3(width, height, numCubeArrayElements)`, where
// the third component is the *element* count, i.e. `ArrayLayers / 6`,
// not the raw face-inclusive layer count
// `FemeRTImageDescriptor::ArrayLayers` itself tracks
// (`CommandBuffer.cpp`'s own `materializeImageDescriptor` treats a
// cube(array) view as a plain view-level convention over consecutive
// array layers, so `ArrayLayers` here is always a multiple of 6 -- one
// set of 6 consecutive faces per cube-array element). Otherwise
// identical in shape/formula to
// `femeCpuImageGetDimensionsLod2DArrayV3I32` (first two lanes shrink with
// `Lod`, third does not). An inactive lane or an unbound handle reads as
// `{0, 0, 0}`, mirroring `femeCpuImageGetDimensionsLod2DV2I32`'s own
// identical convention.
FemeRTv3i32 femeCpuImageGetDimensionsLodCubeArrayV3I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t Lod,
    _Bool Mask) asm("feme.cpu.image.getdimensions.lod.cubearray.v3i32");

__attribute__((always_inline)) FemeRTv3i32
femeCpuImageGetDimensionsLodCubeArrayV3I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t Lod, _Bool Mask) {
  FemeRTv3i32 Zero = {0, 0, 0};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || Img.MipLevels == 0)
    return Zero;
  uint32_t ClampedLod = femeRTClampQuerySizeLodMip(&Img, Lod);
  uint32_t Width = Img.Width >> ClampedLod;
  uint32_t Height = Img.Height >> ClampedLod;
  return (FemeRTv3i32){(int32_t)(Width ? Width : 1),
                       (int32_t)(Height ? Height : 1),
                       (int32_t)(Img.ArrayLayers / 6)};
}

// `feme.cpu.image.querylevels.i32` (roadmap L72(d)): an image's own total
// mip-level count -- GLSL's `textureQueryLevels(sampler)` (SPIR-V
// `OpImageQueryLevels`). Unlike every other `feme.cpu.image.*` call above
// this needs neither a `Mask` (no per-invocation side effect to guard
// against) nor an explicit mip level/coordinate of its own -- only the
// bound image's own identity. An unbound (`!Img.Data`) handle reads as
// `0`, mirroring `femeCpuImageGetDimensions2DV2I32`'s own all-zero
// convention for the same condition.
int32_t femeCpuImageQueryLevelsI32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex) asm("feme.cpu.image.querylevels.i32");

__attribute__((always_inline)) int32_t
femeCpuImageQueryLevelsI32(const FemeRTImageDescriptor *ImageHeap,
                           uint32_t ImageHeapCount, uint32_t ImageIndex) {
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data)
    return 0;
  return (int32_t)Img.MipLevels;
}

// `feme.cpu.image.querysamples.i32` (roadmap L73): a multisampled image's
// own sample count -- GLSL's `textureSamples(sampler2DMS)` (SPIR-V
// `OpImageQuerySamples`). Structurally identical to
// `femeCpuImageQueryLevelsI32` immediately above (no `Mask`, no explicit
// mip level/coordinate), just reading `SampleCount` instead of
// `MipLevels`. An unbound (`!Img.Data`) handle reads as `0`, mirroring
// `femeCpuImageQueryLevelsI32`'s own identical convention.
int32_t femeCpuImageQuerySamplesI32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex) asm("feme.cpu.image.querysamples.i32");

__attribute__((always_inline)) int32_t
femeCpuImageQuerySamplesI32(const FemeRTImageDescriptor *ImageHeap,
                            uint32_t ImageHeapCount, uint32_t ImageIndex) {
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data)
    return 0;
  return (int32_t)Img.SampleCount;
}

// `feme.cpu.image.querysamplepattern.i32`: 1 for a multisampled image whose
// samples all sit at the pixel center (`FEME_IMAGE_CENTER_SAMPLES`), else 0.
int32_t femeCpuImageQuerySamplePatternI32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex) asm("feme.cpu.image.querysamplepattern.i32");

__attribute__((always_inline)) int32_t femeCpuImageQuerySamplePatternI32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex) {
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  return Img.Data && (Img.Flags & 256u) ? 1 : 0; // FEME_IMAGE_CENTER_SAMPLES.
}

// An accurate log2 for the sampler-feedback LOD, whose quantization to 1/256
// must agree with stock WARP's.
__attribute__((always_inline)) static float femeRTFeedbackLog2(float X) {
  if (!(X > 0.0f))
    return X == 0.0f ? -__builtin_inff() : __builtin_nanf("");
  if (X == __builtin_inff())
    return X;
  uint32_t Bits;
  __builtin_memcpy(&Bits, &X, sizeof(Bits));
  int32_t Exp = (int32_t)(Bits >> 23) - 127;
  if (Exp == -127)
    return -126.0f - 23.0f;
  uint32_t MantissaBits = (Bits & 0x007FFFFFu) | (127u << 23);
  float M;
  __builtin_memcpy(&M, &MantissaBits, sizeof(M));
  if (M > 1.41421356f) {
    M *= 0.5f;
    ++Exp;
  }
  double S = ((double)M - 1.0) / ((double)M + 1.0);
  double S2 = S * S;
  double Series =
      S * (1.0 + S2 * (1.0 / 3 + S2 * (1.0 / 5 + S2 * (1.0 / 7 + S2 / 9))));
  return (float)((double)Exp + Series * 2.8853900817779268);
}

// Applies a D3D address mode (`FemeRTSamplerDescriptor::AddressU` encoding)
// to integer texel coordinate \p C of an axis of \p Size texels. A border
// tap that falls outside the axis sets \p Outside.
__attribute__((always_inline)) static int32_t
femeRTFeedbackAddress(int32_t C, int32_t Size, uint32_t Mode, _Bool *Outside) {
  switch (Mode) {
  case 0: { // Wrap.
    int32_t R = C % Size;
    return R < 0 ? R + Size : R;
  }
  case 1: { // Mirror.
    int32_t Period = 2 * Size;
    int32_t R = C % Period;
    if (R < 0)
      R += Period;
    return R < Size ? R : Period - 1 - R;
  }
  case 4: // Mirror once.
    if (C < 0)
      C = -C - 1;
    break;
  case 3: // Border.
    if (C < 0 || C >= Size)
      *Outside = 1;
    break;
  default:
    break;
  }
  return C < 0 ? 0 : C >= Size ? Size - 1 : C;
}

__attribute__((always_inline)) static float femeRTFeedbackScale(float X) {
  if (X != X)
    return 0.0f;
  return X < -8388608.0f ? -8388608.0f : X > 8388608.0f ? 8388608.0f : X;
}

// Marks the feedback-map regions one point or bilinear sample at (U, V)
// touches with \p Bit.
__attribute__((always_inline)) static void
femeRTFeedbackSample(const FemeRTImageDescriptor *Map,
                     const FemeRTSamplerDescriptor *Samp, float U, float V,
                     uint32_t Layer, _Bool IsArray, _Bool Linear,
                     uint32_t Bit) {
  int32_t Width = (int32_t)Map->Width, Height = (int32_t)Map->Height;
  int32_t X[2], Y[2];
  uint32_t Taps = Linear ? 2 : 1;
  if (Linear) {
    // The low tap is the floor of the 16.8 fixed-point coordinate less half
    // a region.
    X[0] = (int32_t)__builtin_floorf(
        __builtin_rintf(femeRTFeedbackScale(U * (float)Width - 0.5f) * 256.0f) /
        256.0f);
    Y[0] = (int32_t)__builtin_floorf(
        __builtin_rintf(femeRTFeedbackScale(V * (float)Height - 0.5f) *
                        256.0f) /
        256.0f);
    X[1] = X[0] + 1;
    Y[1] = Y[0] + 1;
  } else {
    X[0] = (int32_t)__builtin_floorf(femeRTFeedbackScale(U * (float)Width));
    Y[0] = (int32_t)__builtin_floorf(femeRTFeedbackScale(V * (float)Height));
  }
  for (uint32_t J = 0; J != Taps; ++J) {
    for (uint32_t I = 0; I != Taps; ++I) {
      _Bool Outside = 0;
      int32_t TX = femeRTFeedbackAddress(X[I], Width, Samp->AddressU, &Outside);
      int32_t TY =
          femeRTFeedbackAddress(Y[J], Height, Samp->AddressV, &Outside);
      if (Outside)
        continue;
      int32_t *Word = IsArray
                          ? femeRTAtomicTexelAddress2DArray(Map, TX, TY, Layer)
                          : femeRTAtomicTexelAddress2D(Map, TX, TY);
      if (Word)
        __atomic_fetch_or((uint32_t *)Word, Bit, __ATOMIC_RELAXED);
    }
  }
}

// `feme.cpu.image.writefeedback`: WriteSamplerFeedback{,Bias,Level,Grad}
// (DXIL 174-177) into the R32_UINT feedback map `MapIndex` paired with
// texture `TextureIndex`. Each region a sample of the texture would read
// gets the bit of each mip it would read ORed in; the decode resolve turns
// these words into MinMip or MipRegionUsed data. Matches stock WARP:
//  * the LOD is the explicit level, or log2 of the longest texel-space
//    derivative (the anisotropic minor length when the sampler filters
//    anisotropically), plus the sampler and shader biases, clamped to the
//    sampler's LOD range and then the view's ResourceMinLODClamp; the
//    shader's own clamp operand is ignored;
//  * a linear mip filter marks both levels around the LOD, even on an
//    integer LOD, and a point mip filter the nearest;
//  * taps are placed in the feedback map's region grid, not the texture's
//    texel grid, including the anisotropic tap spacing.
// `Flags` bit 0 selects an array map and bit 1 an explicit-level write.
void femeCpuImageWriteFeedback(const FemeRTImageDescriptor *ImageHeap,
                               uint32_t ImageHeapCount,
                               const FemeRTSamplerDescriptor *SamplerHeap,
                               uint32_t SamplerHeapCount, uint32_t MapIndex,
                               uint32_t SamplerIndex, uint32_t TextureIndex,
                               float U, float V, float Slice, uint32_t Flags,
                               float Lod, float Bias, float DUdX, float DUdY,
                               float DVdX, float DVdY,
                               _Bool Mask) asm("feme.cpu.image.writefeedback");

__attribute__((always_inline)) void femeCpuImageWriteFeedback(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t MapIndex, uint32_t SamplerIndex, uint32_t TextureIndex, float U,
    float V, float Slice, uint32_t Flags, float Lod, float Bias, float DUdX,
    float DUdY, float DVdX, float DVdY, _Bool Mask) {
  if (!Mask)
    return;
  FemeRTImageDescriptor Map =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, MapIndex);
  FemeRTImageDescriptor Tex =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, TextureIndex);
  if (!Map.Data || !Tex.Data || !Map.Width || !Map.Height)
    return;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  _Bool IsArray = (Flags & 1u) != 0;
  _Bool IsLevel = (Flags & 2u) != 0;
  _Bool Aniso =
      !IsLevel && (Samp.Flags & 2u); // FEME_SAMPLER_ANISOTROPY_ENABLE.

  float Ratio = 1.0f, LineX = 0.0f, LineY = 0.0f;
  float L;
  if (IsLevel) {
    L = Lod + Samp.LodBias;
  } else {
    float AX = DUdX * (float)Tex.Width, AY = DVdX * (float)Tex.Height;
    float BX = DUdY * (float)Tex.Width, BY = DVdY * (float)Tex.Height;
    float SqX = AX * AX + AY * AY, SqY = BX * BX + BY * BY;
    if (Aniso) {
      float Det = __builtin_fabsf(AX * BY - AY * BX);
      _Bool XMajor = SqX > SqY;
      float Major = __builtin_sqrtf(XMajor ? SqX : SqY);
      LineX = (XMajor ? AX : BX) / Major;
      LineY = (XMajor ? AY : BY) / Major;
      Ratio = Major * Major / Det;
      float MaxAniso = Samp.MaxAnisotropy;
      float MaxLength;
      if (Ratio > MaxAniso) {
        Ratio = MaxAniso;
        MaxLength = Major / Ratio;
      } else {
        MaxLength = Det / Major;
      }
      if (MaxLength < 1.0f) {
        Ratio = Ratio * MaxLength;
        if (!(Ratio > 1.0f))
          Ratio = 1.0f;
        MaxLength = 1.0f;
      }
      if (Ratio != Ratio)
        Ratio = 1.0f;
      if (LineX != LineX || LineY != LineY)
        LineX = LineY = 0.0f;
      L = femeRTFeedbackLog2(MaxLength) + Samp.LodBias;
    } else {
      float Longest = SqX > SqY ? SqX : SqY;
      L = 0.5f * femeRTFeedbackLog2(Longest) + Samp.LodBias;
    }
    L += Bias;
  }
  if (L != L)
    L = 0.0f;
  if (L < Samp.MinLod)
    L = Samp.MinLod;
  if (L > Samp.MaxLod)
    L = Samp.MaxLod;
  float ViewMinLod = (float)(Tex.Flags >> 16) * (1.0f / 256.0f);
  if (L < ViewMinLod)
    L = ViewMinLod;

  uint32_t LastMip = Tex.MipLevels ? Tex.MipLevels - 1 : 0;
  uint32_t Mips[2];
  uint32_t MipCount;
  if (Samp.MipFilter) {
    float Fixed = __builtin_rintf(femeRTFeedbackScale(L) * 256.0f);
    uint32_t Low = Fixed > 0.0f ? (uint32_t)Fixed >> 8 : 0;
    Mips[0] = Low < LastMip ? Low : LastMip;
    Mips[1] = Mips[0] + 1 < LastMip ? Mips[0] + 1 : LastMip;
    MipCount = 2;
  } else {
    float Fixed = __builtin_rintf(femeRTFeedbackScale(L + 0.5f) * 256.0f);
    uint32_t Level = Fixed > 0.0f ? (uint32_t)Fixed >> 8 : 0;
    Mips[0] = Level < LastMip ? Level : LastMip;
    MipCount = 1;
  }
  _Bool Linear = L > 0.0f ? Samp.MinFilter != 0 : Samp.MagFilter != 0;

  uint32_t Layer = 0;
  if (IsArray) {
    float R = __builtin_rintf(femeRTFeedbackScale(Slice));
    uint32_t Last = Map.ArrayLayers ? Map.ArrayLayers - 1 : 0;
    Layer = R < 0.0f ? 0 : (uint32_t)R > Last ? Last : (uint32_t)R;
  }

  // Anisotropic taps step along the major axis in units of the feedback
  // map's regions.
  float StepU = LineX / (float)Map.Width, StepV = LineY / (float)Map.Height;
  for (uint32_t M = 0; M != MipCount; ++M) {
    uint32_t Bit = 1u << Mips[M];
    if (!Aniso || Ratio <= 1.0f) {
      femeRTFeedbackSample(&Map, &Samp, U, V, Layer, IsArray, Linear, Bit);
    } else if (Ratio <= 2.0f) {
      float Offset = (Ratio - 1.0f) * 0.5f;
      femeRTFeedbackSample(&Map, &Samp, U - Offset * StepU, V - Offset * StepV,
                           Layer, IsArray, Linear, Bit);
      femeRTFeedbackSample(&Map, &Samp, U + Offset * StepU, V + Offset * StepV,
                           Layer, IsArray, Linear, Bit);
    } else {
      uint32_t Taps = (uint32_t)Samp.MaxAnisotropy;
      if (Taps < 1)
        Taps = 1;
      if (Taps > 16)
        Taps = 16;
      float Step = Ratio / (float)(Taps + 1);
      float Offset = -0.5f * Ratio + Step;
      for (uint32_t T = 0; T != Taps; ++T, Offset += Step)
        femeRTFeedbackSample(&Map, &Samp, U + Offset * StepU,
                             V + Offset * StepV, Layer, IsArray, Linear, Bit);
    }
  }
}

// `feme.cpu.image.is_mapped.i1` (roadmap ENV6(b)(1)): whether `ImageIndex`
// names a real, bound descriptor rather than an out-of-range index or an
// unwritten/zero-initialized heap slot -- structurally identical to
// `femeCpuImageQueryLevelsI32`/`femeCpuImageQuerySamplesI32` immediately
// above (no `Mask`, no explicit mip level/coordinate), just surfacing
// `femeRTLoadImageDescriptor`'s own existing `Data != NULL` bounds-checked
// "is this a real descriptor" fact directly, instead of reading one of its
// fields. The sole caller is `lowerFragmentSubpassLoad`'s
// `VK_ATTACHMENT_UNUSED` subpass-input fallback (FragmentWrapper.cpp):
// deciding, per lane, whether the subpass-input heap's own indexed slot was
// ever populated by `CommandBuffer.cpp`'s `buildSubpassInputHeap`, or
// whether to fall back to reading the `subpassInput` variable's own bound
// descriptor out of the ordinary image heap instead.
_Bool femeCpuImageIsMappedI1(const FemeRTImageDescriptor *ImageHeap,
                             uint32_t ImageHeapCount,
                             uint32_t ImageIndex) asm("feme.cpu.image.is_mapped.i1");

__attribute__((always_inline)) _Bool
femeCpuImageIsMappedI1(const FemeRTImageDescriptor *ImageHeap,
                       uint32_t ImageHeapCount, uint32_t ImageIndex) {
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  return Img.Data != 0;
}

// `feme.cpu.image.samplecmp.2d.f32`: depth-comparison samples a 2D sampled
// image, comparing `Dref` against each fetched texel's first (depth)
// component via `Samp->CompareFunc`, then filters the per-texel 0/1
// comparison results with the same point/bilinear weights a color sample
// would use -- hardware "percentage-closer filtering" behaviour, not a
// filtered depth value compared once.
// (Roadmap H17) The single-level body of `femeCpuImageSampleCmp2DF32`
// below, factored out so the caller can call it once per level and
// trilinearly blend the two results, the same way `femeRTSampleFiltered2D`
// blends an ordinary color sample's two levels. (Roadmap L48) `Layer`
// generalizes what used to be a hard-coded 0, so `Array2D`/`Cube`/
// `CubeArray`'s own new depth-comparison entry points below can reuse this
// same per-level body, mirroring how `femeRTSampleFiltered2D`'s own
// `Layer` parameter is shared across every ordinary-sample shape.
// (Roadmap L50d) `OffsetX`/`OffsetY` generalize what used to be a
// hard-coded zero, mirroring `femeRTSampleFiltered2D`'s own
// `OffsetX`/`OffsetY` parameters (roadmap L26) for the same
// `ConstOffset` image operand, now threaded through for a depth-comparison
// sample against `Plain2D`/`Array2D` (SPIR-V forbids `ConstOffset` against
// `Cube`/`CubeArray`, so their own callers below still always pass zero).
__attribute__((always_inline)) static float
femeRTSampleCmp2DAtLevel(const FemeRTImageDescriptor *Img,
                         const FemeRTSamplerDescriptor *Samp, float U, float V,
                         uint32_t Layer, uint32_t Level, float Dref,
                         _Bool UseLinear, int32_t OffsetX, int32_t OffsetY) {
  _Bool IsFixedPointDepth = femeRTIsFixedPointDepthFormat(Img->Format);
  if (!UseLinear) { // Point (nearest).
    uint32_t LevelWidth = femeRTMipExtent(Img->Width, Level);
    uint32_t LevelHeight = femeRTMipExtent(Img->Height, Level);
    int32_t X = (int32_t)__builtin_floorf(U * (float)LevelWidth) + OffsetX;
    int32_t Y = (int32_t)__builtin_floorf(V * (float)LevelHeight) + OffsetY;
    _Bool BorderX = 0, BorderY = 0;
    int32_t AddrX = femeRTApplyAddressMode(X, (int32_t)LevelWidth,
                                           Samp->AddressU, &BorderX);
    int32_t AddrY = femeRTApplyAddressMode(Y, (int32_t)LevelHeight,
                                           Samp->AddressV, &BorderY);
    FemeRTv4f32 T =
        femeRTFetchTexel2D(Img, Level, Layer, AddrX, AddrY,
                           /*Sample=*/0, BorderX || BorderY, Samp->BorderColor,
                           /*ApplySwizzle=*/0);
    return femeRTApplyCompare(Samp->CompareFunc, Dref, T[0], IsFixedPointDepth);
  }

  FemeRTBilinearSupport S =
      femeRTComputeBilinearSupport(Img, U, V, Samp, Level, OffsetX, OffsetY);
  FemeRTv4f32 T00 =
      femeRTFetchTexel2D(Img, Level, Layer, S.X0, S.Y0, /*Sample=*/0,
                         S.BorderX0 || S.BorderY0, Samp->BorderColor,
                         /*ApplySwizzle=*/0);
  femeRTResidencyTap(Img, femeRTResidencyWeight(S.Wx));
  FemeRTv4f32 T10 =
      femeRTFetchTexel2D(Img, Level, Layer, S.X1, S.Y0, /*Sample=*/0,
                         S.BorderX1 || S.BorderY0, Samp->BorderColor,
                         /*ApplySwizzle=*/0);
  femeRTResidencyTap(Img, femeRTResidencyWeight(S.Wy));
  FemeRTv4f32 T01 =
      femeRTFetchTexel2D(Img, Level, Layer, S.X0, S.Y1, /*Sample=*/0,
                         S.BorderX0 || S.BorderY1, Samp->BorderColor,
                         /*ApplySwizzle=*/0);
  femeRTResidencyTap(Img, femeRTResidencyWeight(S.Wx) &&
                              femeRTResidencyWeight(S.Wy));
  FemeRTv4f32 T11 =
      femeRTFetchTexel2D(Img, Level, Layer, S.X1, S.Y1, /*Sample=*/0,
                         S.BorderX1 || S.BorderY1, Samp->BorderColor,
                         /*ApplySwizzle=*/0);
  femeRTResidencyTap(Img, 1);
  float C00 = femeRTApplyCompare(Samp->CompareFunc, Dref, T00[0], IsFixedPointDepth);
  float C10 = femeRTApplyCompare(Samp->CompareFunc, Dref, T10[0], IsFixedPointDepth);
  float C01 = femeRTApplyCompare(Samp->CompareFunc, Dref, T01[0], IsFixedPointDepth);
  float C11 = femeRTApplyCompare(Samp->CompareFunc, Dref, T11[0], IsFixedPointDepth);
  float Top = C00 + (C10 - C00) * S.Wx;
  float Bottom = C01 + (C11 - C01) * S.Wx;
  return Top + (Bottom - Top) * S.Wy;
}

// (Roadmap L52(c)) `MinLodClamp` generalizes what used to be a hard-coded
// `-infinity`, mirroring `femeCpuImageSample2DV4F32`'s own `MinLodClamp`
// parameter (roadmap L26) for the same `MinLod` image operand, now
// threaded through for a depth-comparison sample too (SPIR-V's own
// `MinLod` image operand is legal against a `samplecmp`/
// `samplecmplevelzero`/`samplecmp_clamp`/`samplecmpgrad{,_clamp}` alike,
// unlike `ConstOffset`, which forbids `Cube`/`CubeArray`). (Roadmap
// L52(b)) `Bias` likewise generalizes what used to be a hard-coded
// `0.0f`, threading SPIR-V's own `Bias` image operand
// (`spv_resource_samplecmpbias{,_clamp}`) through to the same
// `femeRTComputeClampedLod` parameter an ordinary sample's own bias
// already uses; the non-bias intrinsic forms still pass zero. (Roadmap
// L66(c)) `DUdX`/`DUdY`/`DVdX`/`DVdY` generalize what used to always be
// implicitly zero: for an implicit-LOD call (`UseExplicitLod` false),
// these now drive a real `femeRTPlanImplicitLod` derivative-based LOD
// calculation instead of the always-level-0 result a zero-derivative
// input would still give (mathematically identical for a caller with no
// real derivatives to give -- `femeRTPlanImplicitLod` computes `Pmax <=
// 0` -> `Lod = 0.0`, provably the same value `femeRTComputeClampedLod`
// alone always produced here before this row). `samplecmplevelzero`'s own
// `UseExplicitLod = 1` case is unaffected: it still calls
// `femeRTComputeClampedLod` directly, exactly as before.
float femeCpuImageSampleCmp2DF32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float DUdX,
    float DUdY, float DVdX, float DVdY, float Lod, _Bool UseExplicitLod,
    float Dref, float Bias, int32_t OffsetX, int32_t OffsetY, float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.samplecmp.2d.f32");

__attribute__((always_inline)) static float femeCpuImageSampleCmp2DF32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float U, float V, float DUdX, float DUdY, float DVdX, float DVdY, float Lod,
    _Bool UseExplicitLod, float Dref, float Bias, int32_t OffsetX,
    int32_t OffsetY, float MinLodClamp, _Bool Mask) {
  if (!Mask)
    return 0.0f;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return 0.0f;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  float ClampedLod;
  if (UseExplicitLod) {
    ClampedLod = femeRTComputeClampedLod(Lod, UseExplicitLod, &Samp,
                                         /*InstructionMinLod=*/MinLodClamp,
                                         /*InstructionBias=*/Bias);
  } else {
    FemeRTImplicitLodPlan Plan =
        femeRTPlanImplicitLod(&Img, &Samp, DUdX, DUdY, DVdX, DVdY,
                              /*InstructionMinLod=*/MinLodClamp,
                              /*InstructionBias=*/Bias);
    ClampedLod = Plan.ClampedLod;
  }
  _Bool UseLinear = femeRTUseLinearFilter(ClampedLod, &Samp);
  FemeRTMipTrilinearPlan MipPlan = femeRTSelectMipLevels(&Img, ClampedLod);
  _Bool Trilinear = Samp.MipFilter == 1 && MipPlan.Level0 != MipPlan.Level1;
  uint32_t Level0 = Trilinear ? MipPlan.Level0 : femeRTNearestMipLevel(MipPlan);
  femeRTResidencyLevel(&Img, Trilinear ? MipPlan.Frac : 0.0f, /*Upper=*/0);
  float Lo =
      femeRTSampleCmp2DAtLevel(&Img, &Samp, U, V, /*Layer=*/0, Level0, Dref,
                               UseLinear, OffsetX, OffsetY);
  if (!Trilinear)
    return Lo;
  femeRTResidencyLevel(&Img, MipPlan.Frac, /*Upper=*/1);
  float Hi = femeRTSampleCmp2DAtLevel(&Img, &Samp, U, V, /*Layer=*/0,
                                      MipPlan.Level1, Dref, UseLinear, OffsetX,
                                      OffsetY);
  femeRTResidencyLevel(&Img, 0.0f, /*Upper=*/0);
  return Lo + (Hi - Lo) * MipPlan.Frac;
}

__attribute__((always_inline)) float femeCpuImageSampleCmp2DF32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float DUdX,
    float DUdY, float DVdX, float DVdY, float Lod, _Bool UseExplicitLod,
    float Dref, float Bias, int32_t OffsetX, int32_t OffsetY, float MinLodClamp,
    _Bool Mask) {
  return femeCpuImageSampleCmp2DF32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, U, V, DUdX, DUdY, DVdX, DVdY, Lod, UseExplicitLod, Dref,
      Bias, OffsetX, OffsetY, MinLodClamp, Mask);
}

uint32_t femeCpuImageSampleCmp2DF32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float DUdX,
    float DUdY, float DVdX, float DVdY, float Lod, _Bool UseExplicitLod,
    float Dref, float Bias, int32_t OffsetX, int32_t OffsetY, float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.samplecmp.2d.f32.status");

__attribute__((always_inline)) uint32_t femeCpuImageSampleCmp2DF32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float DUdX,
    float DUdY, float DVdX, float DVdY, float Lod, _Bool UseExplicitLod,
    float Dref, float Bias, int32_t OffsetX, int32_t OffsetY, float MinLodClamp,
    _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageSampleCmp2DF32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, U, V, DUdX, DUdY, DVdX, DVdY, Lod,
      UseExplicitLod, Dref, Bias, OffsetX, OffsetY, MinLodClamp, Mask);
  return Ctx.Status;
}

// `feme.cpu.image.gathercmp.2d.v4f32` (roadmap L7d): `Plain2D`
// depth-comparison gather -- SPIR-V's `OpImageDrefGather`, HLSL's
// `Texture2D::GatherCmp()`. Unlike `femeCpuImageSampleCmp2DF32`'s own
// single bilinearly-*filtered* depth-comparison result, this returns a
// full `<4 x float>`: one 0/1 comparison result per each of the four
// texels the identical bilinear "footprint" `femeRTComputeBilinearSupport`
// already computes for an ordinary filtered sample at the same
// coordinate would blend between (SPIR-V/Vulkan's own fixed
// gather-footprint convention: a gather instruction always reads exactly
// the four texels a bilinear filter at the same coordinate would use,
// never actually blending them). A gather instruction always operates at
// mip level 0 -- unlike `femeRTSampleCmp2DAtLevel`'s own `Level`
// parameter, there is no explicit-LOD/implicit-LOD choice to make here at
// all, per the SPIR-V spec.
//
// The four components are packed in SPIR-V/Vulkan's own fixed gather
// result ordering (confirmed against a real `offload-test-suite` case's
// own documented expected values, `Vk.SampledTexture2D.GatherCmp.test.
// yaml`): result[0] is the texel at the *lower* X, *upper* Y corner of the
// footprint (`(X0, Y1)`); result[1] is `(X1, Y1)`; result[2] is `(X1,
// Y0)`; result[3] is `(X0, Y0)` -- i.e. counter-clockwise starting from
// the "upper-left" corner, matching HLSL's own documented `Gather`/
// `GatherCmp` component ordering.
FemeRTv4f32 femeCpuImageGatherCmp2DV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float Dref,
    int32_t OffsetX, int32_t OffsetY,
    _Bool Mask) asm("feme.cpu.image.gathercmp.2d.v4f32");

__attribute__((always_inline)) static FemeRTv4f32
femeCpuImageGatherCmp2DV4F32Impl(FemeRTResidencyCtx *femeRTResidency,
                                 const FemeRTImageDescriptor *ImageHeap,
                                 uint32_t ImageHeapCount,
                                 const FemeRTSamplerDescriptor *SamplerHeap,
                                 uint32_t SamplerHeapCount, uint32_t ImageIndex,
                                 uint32_t SamplerIndex, float U, float V,
                                 float Dref, int32_t OffsetX, int32_t OffsetY,
                                 _Bool Mask) {
  FemeRTv4f32 Zero = {0.0f, 0.0f, 0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  _Bool IsFixedPointDepth = femeRTIsFixedPointDepthFormat(Img.Format);
  FemeRTBilinearSupport S = femeRTComputeBilinearSupport(
      &Img, U, V, &Samp, /*Level=*/0, OffsetX, OffsetY);
  FemeRTv4f32 T00 =
      femeRTFetchTexel2D(&Img, /*Level=*/0, /*Layer=*/0, S.X0, S.Y0,
                        /*Sample=*/0, S.BorderX0 || S.BorderY0,
                        Samp.BorderColor, /*ApplySwizzle=*/0);
  femeRTResidencyTap(&Img, femeRTResidencyWeight(S.Wx));
  FemeRTv4f32 T10 =
      femeRTFetchTexel2D(&Img, /*Level=*/0, /*Layer=*/0, S.X1, S.Y0,
                        /*Sample=*/0, S.BorderX1 || S.BorderY0,
                        Samp.BorderColor, /*ApplySwizzle=*/0);
  femeRTResidencyTap(&Img, femeRTResidencyWeight(S.Wy));
  FemeRTv4f32 T01 =
      femeRTFetchTexel2D(&Img, /*Level=*/0, /*Layer=*/0, S.X0, S.Y1,
                        /*Sample=*/0, S.BorderX0 || S.BorderY1,
                        Samp.BorderColor, /*ApplySwizzle=*/0);
  femeRTResidencyTap(&Img, femeRTResidencyWeight(S.Wx) &&
                               femeRTResidencyWeight(S.Wy));
  FemeRTv4f32 T11 =
      femeRTFetchTexel2D(&Img, /*Level=*/0, /*Layer=*/0, S.X1, S.Y1,
                        /*Sample=*/0, S.BorderX1 || S.BorderY1,
                        Samp.BorderColor, /*ApplySwizzle=*/0);
  femeRTResidencyTap(&Img, 1);
  FemeRTv4f32 Result;
  Result[0] = femeRTApplyCompare(Samp.CompareFunc, Dref, T01[0], IsFixedPointDepth);
  Result[1] = femeRTApplyCompare(Samp.CompareFunc, Dref, T11[0], IsFixedPointDepth);
  Result[2] = femeRTApplyCompare(Samp.CompareFunc, Dref, T10[0], IsFixedPointDepth);
  Result[3] = femeRTApplyCompare(Samp.CompareFunc, Dref, T00[0], IsFixedPointDepth);
  return Result;
}

__attribute__((always_inline)) FemeRTv4f32 femeCpuImageGatherCmp2DV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float Dref,
    int32_t OffsetX, int32_t OffsetY, _Bool Mask) {
  return femeCpuImageGatherCmp2DV4F32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, U, V, Dref, OffsetX, OffsetY, Mask);
}

uint32_t femeCpuImageGatherCmp2DV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float Dref,
    int32_t OffsetX, int32_t OffsetY,
    _Bool Mask) asm("feme.cpu.image.gathercmp.2d.v4f32.status");

__attribute__((always_inline)) uint32_t femeCpuImageGatherCmp2DV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float Dref,
    int32_t OffsetX, int32_t OffsetY, _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageGatherCmp2DV4F32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, U, V, Dref, OffsetX, OffsetY, Mask);
  return Ctx.Status;
}

// `feme.cpu.image.gathercmp.2d.offsets.v4f32` (roadmap L202(a)): the
// `ConstOffsets`-plural counterpart of `femeCpuImageGatherCmp2DV4F32`
// above, mirroring `femeCpuImageGather2DOffsetsV4F32`'s own relationship
// to `femeCpuImageGather2DV4F32` -- each of the four gathered corners
// uses its own independent `(OffsetXn, OffsetYn)` pair
// (`femeRTComputeGatherOffsetsSupport`) rather than every corner sharing
// one, comparing each tap's depth component against `Dref` exactly like
// `femeCpuImageGatherCmp2DV4F32`'s own single-offset path does.
FemeRTv4f32 femeCpuImageGatherCmp2DOffsetsV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float Dref,
    int32_t OffsetX0, int32_t OffsetY0, int32_t OffsetX1, int32_t OffsetY1,
    int32_t OffsetX2, int32_t OffsetY2, int32_t OffsetX3, int32_t OffsetY3,
    _Bool Mask) asm("feme.cpu.image.gathercmp.2d.offsets.v4f32");

__attribute__((always_inline)) static FemeRTv4f32
femeCpuImageGatherCmp2DOffsetsV4F32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float U, float V, float Dref, int32_t OffsetX0, int32_t OffsetY0,
    int32_t OffsetX1, int32_t OffsetY1, int32_t OffsetX2, int32_t OffsetY2,
    int32_t OffsetX3, int32_t OffsetY3, _Bool Mask) {
  FemeRTv4f32 Zero = {0.0f, 0.0f, 0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  _Bool IsFixedPointDepth = femeRTIsFixedPointDepthFormat(Img.Format);
  FemeRTGatherOffsetsSupport S = femeRTComputeGatherOffsetsSupport(
      &Img, U, V, &Samp, /*Level=*/0, OffsetX0, OffsetY0, OffsetX1, OffsetY1,
      OffsetX2, OffsetY2, OffsetX3, OffsetY3);
  FemeRTv4f32 Result;
  for (int I = 0; I != 4; ++I) {
    FemeRTv4f32 T =
        femeRTFetchTexel2D(&Img, /*Level=*/0, /*Layer=*/0, S.X[I], S.Y[I],
                          /*Sample=*/0, S.Border[I], Samp.BorderColor,
                          /*ApplySwizzle=*/0);
    Result[I] = femeRTApplyCompare(Samp.CompareFunc, Dref, T[0], IsFixedPointDepth);
  }
  return Result;
}

__attribute__((always_inline)) FemeRTv4f32 femeCpuImageGatherCmp2DOffsetsV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float Dref,
    int32_t OffsetX0, int32_t OffsetY0, int32_t OffsetX1, int32_t OffsetY1,
    int32_t OffsetX2, int32_t OffsetY2, int32_t OffsetX3, int32_t OffsetY3,
    _Bool Mask) {
  return femeCpuImageGatherCmp2DOffsetsV4F32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, U, V, Dref, OffsetX0, OffsetY0, OffsetX1, OffsetY1,
      OffsetX2, OffsetY2, OffsetX3, OffsetY3, Mask);
}

uint32_t femeCpuImageGatherCmp2DOffsetsV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float Dref,
    int32_t OffsetX0, int32_t OffsetY0, int32_t OffsetX1, int32_t OffsetY1,
    int32_t OffsetX2, int32_t OffsetY2, int32_t OffsetX3, int32_t OffsetY3,
    _Bool Mask) asm("feme.cpu.image.gathercmp.2d.offsets.v4f32.status");

__attribute__((always_inline)) uint32_t
femeCpuImageGatherCmp2DOffsetsV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V, float Dref,
    int32_t OffsetX0, int32_t OffsetY0, int32_t OffsetX1, int32_t OffsetY1,
    int32_t OffsetX2, int32_t OffsetY2, int32_t OffsetX3, int32_t OffsetY3,
    _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageGatherCmp2DOffsetsV4F32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, U, V, Dref, OffsetX0, OffsetY0, OffsetX1,
      OffsetY1, OffsetX2, OffsetY2, OffsetX3, OffsetY3, Mask);
  return Ctx.Status;
}

// `feme.cpu.image.gather.2d.v4f32` (roadmap L7g): `Plain2D`
// non-depth-comparison gather -- SPIR-V's `OpImageGather`, HLSL's
// `Texture2D::Gather{,Red,Green,Blue,Alpha}()`. Structurally identical to
// `femeCpuImageGatherCmp2DV4F32` above (same fixed bilinear "footprint"
// via `femeRTComputeBilinearSupport`, same fixed result ordering
// (`result[0]` is `(X0, Y1)`; `result[1]` is `(X1, Y1)`; `result[2]` is
// `(X1, Y0)`; `result[3]` is `(X0, Y0)`), same mip-level-0-only
// restriction), but each result component is one of the four sampled
// texel's own `Component` channel (0=R, 1=G, 2=B, 3=A -- `Component` is
// clamped into `[0, 3]` for an out-of-spec value, mirroring
// `femeRTFetchTexel2D`'s own out-of-range-reads-as-border/zero philosophy
// rather than reading undefined memory), never a depth comparison.
FemeRTv4f32 femeCpuImageGather2DV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    int32_t Component, int32_t OffsetX, int32_t OffsetY,
    _Bool Mask) asm("feme.cpu.image.gather.2d.v4f32");

__attribute__((always_inline)) static FemeRTv4f32 femeCpuImageGather2DV4F32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float U, float V, int32_t Component, int32_t OffsetX, int32_t OffsetY,
    _Bool Mask) {
  FemeRTv4f32 Zero = {0.0f, 0.0f, 0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  uint32_t Chan = (uint32_t)Component > 3u ? 3u : (uint32_t)Component;
  FemeRTBilinearSupport S = femeRTComputeBilinearSupport(
      &Img, U, V, &Samp, /*Level=*/0, OffsetX, OffsetY);
  // Roadmap L125(g): each gathered neighbor now goes through the same
  // per-texel component-substitution + swizzle pipeline a plain sample
  // would (`ApplySwizzle=1`), per the Vulkan spec's "Texel Gathering"
  // section ("Each texel is then converted to an RGBA value according to
  // component substitution and then swizzled") -- `Chan` (SPIR-V's
  // `Component` operand) selects a channel of that already-swizzled RGBA
  // result, not the raw unswizzled texel.
  FemeRTv4f32 T00 =
      femeRTFetchTexel2D(&Img, /*Level=*/0, /*Layer=*/0, S.X0, S.Y0,
                        /*Sample=*/0, S.BorderX0 || S.BorderY0,
                        Samp.BorderColor, /*ApplySwizzle=*/1);
  femeRTResidencyTap(&Img, femeRTResidencyWeight(S.Wx));
  FemeRTv4f32 T10 =
      femeRTFetchTexel2D(&Img, /*Level=*/0, /*Layer=*/0, S.X1, S.Y0,
                        /*Sample=*/0, S.BorderX1 || S.BorderY0,
                        Samp.BorderColor, /*ApplySwizzle=*/1);
  femeRTResidencyTap(&Img, femeRTResidencyWeight(S.Wy));
  FemeRTv4f32 T01 =
      femeRTFetchTexel2D(&Img, /*Level=*/0, /*Layer=*/0, S.X0, S.Y1,
                        /*Sample=*/0, S.BorderX0 || S.BorderY1,
                        Samp.BorderColor, /*ApplySwizzle=*/1);
  femeRTResidencyTap(&Img, femeRTResidencyWeight(S.Wx) &&
                               femeRTResidencyWeight(S.Wy));
  FemeRTv4f32 T11 =
      femeRTFetchTexel2D(&Img, /*Level=*/0, /*Layer=*/0, S.X1, S.Y1,
                        /*Sample=*/0, S.BorderX1 || S.BorderY1,
                        Samp.BorderColor, /*ApplySwizzle=*/1);
  femeRTResidencyTap(&Img, 1);
  FemeRTv4f32 Result;
  Result[0] = T01[Chan];
  Result[1] = T11[Chan];
  Result[2] = T10[Chan];
  Result[3] = T00[Chan];
  return Result;
}

__attribute__((always_inline)) FemeRTv4f32 femeCpuImageGather2DV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    int32_t Component, int32_t OffsetX, int32_t OffsetY, _Bool Mask) {
  return femeCpuImageGather2DV4F32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, U, V, Component, OffsetX, OffsetY, Mask);
}

uint32_t femeCpuImageGather2DV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    int32_t Component, int32_t OffsetX, int32_t OffsetY,
    _Bool Mask) asm("feme.cpu.image.gather.2d.v4f32.status");

__attribute__((always_inline)) uint32_t femeCpuImageGather2DV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    int32_t Component, int32_t OffsetX, int32_t OffsetY, _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageGather2DV4F32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, U, V, Component, OffsetX, OffsetY, Mask);
  return Ctx.Status;
}

// `feme.cpu.image.gather.2d.offsets.v4f32` (roadmap L125(n)): the
// `ConstOffsets`-plural counterpart of `femeCpuImageGather2DV4F32` above
// -- structurally identical (same fixed result ordering, same mip-level-0-
// only restriction, same swizzle-then-select-`Chan` pipeline), but each of
// the four gathered corners uses its own independent `(OffsetXn, OffsetYn)`
// pair (`femeRTComputeGatherOffsetsSupport`) rather than every corner
// sharing one (`femeRTComputeBilinearSupport`).
FemeRTv4f32 femeCpuImageGather2DOffsetsV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    int32_t Component, int32_t OffsetX0, int32_t OffsetY0, int32_t OffsetX1,
    int32_t OffsetY1, int32_t OffsetX2, int32_t OffsetY2, int32_t OffsetX3,
    int32_t OffsetY3, _Bool Mask) asm("feme.cpu.image.gather.2d.offsets.v4f32");

__attribute__((always_inline)) static FemeRTv4f32
femeCpuImageGather2DOffsetsV4F32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float U, float V, int32_t Component, int32_t OffsetX0, int32_t OffsetY0,
    int32_t OffsetX1, int32_t OffsetY1, int32_t OffsetX2, int32_t OffsetY2,
    int32_t OffsetX3, int32_t OffsetY3, _Bool Mask) {
  FemeRTv4f32 Zero = {0.0f, 0.0f, 0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  uint32_t Chan = (uint32_t)Component > 3u ? 3u : (uint32_t)Component;
  FemeRTGatherOffsetsSupport S = femeRTComputeGatherOffsetsSupport(
      &Img, U, V, &Samp, /*Level=*/0, OffsetX0, OffsetY0, OffsetX1, OffsetY1,
      OffsetX2, OffsetY2, OffsetX3, OffsetY3);
  FemeRTv4f32 Result;
  for (int I = 0; I != 4; ++I) {
    FemeRTv4f32 T =
        femeRTFetchTexel2D(&Img, /*Level=*/0, /*Layer=*/0, S.X[I], S.Y[I],
                          /*Sample=*/0, S.Border[I], Samp.BorderColor,
                          /*ApplySwizzle=*/1);
    Result[I] = T[Chan];
  }
  return Result;
}

__attribute__((always_inline)) FemeRTv4f32 femeCpuImageGather2DOffsetsV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    int32_t Component, int32_t OffsetX0, int32_t OffsetY0, int32_t OffsetX1,
    int32_t OffsetY1, int32_t OffsetX2, int32_t OffsetY2, int32_t OffsetX3,
    int32_t OffsetY3, _Bool Mask) {
  return femeCpuImageGather2DOffsetsV4F32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, U, V, Component, OffsetX0, OffsetY0, OffsetX1, OffsetY1,
      OffsetX2, OffsetY2, OffsetX3, OffsetY3, Mask);
}

uint32_t femeCpuImageGather2DOffsetsV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    int32_t Component, int32_t OffsetX0, int32_t OffsetY0, int32_t OffsetX1,
    int32_t OffsetY1, int32_t OffsetX2, int32_t OffsetY2, int32_t OffsetX3,
    int32_t OffsetY3,
    _Bool Mask) asm("feme.cpu.image.gather.2d.offsets.v4f32.status");

__attribute__((always_inline)) uint32_t femeCpuImageGather2DOffsetsV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    int32_t Component, int32_t OffsetX0, int32_t OffsetY0, int32_t OffsetX1,
    int32_t OffsetY1, int32_t OffsetX2, int32_t OffsetY2, int32_t OffsetX3,
    int32_t OffsetY3, _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageGather2DOffsetsV4F32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, U, V, Component, OffsetX0, OffsetY0, OffsetX1,
      OffsetY1, OffsetX2, OffsetY2, OffsetX3, OffsetY3, Mask);
  return Ctx.Status;
}

// `feme.cpu.image.gather.2d.v4i32` (roadmap L125(k)): the integer-channel
// (`usampler2D`/`isampler2D`) counterpart of `femeCpuImageGather2DV4F32`
// above -- identical bilinear-footprint/result-ordering/mip-level-0-only
// structure, but each tap reads through `femeRTFetchTexel2DI32` and
// returns `<4 x i32>`. Any tap whose `FemeRTBilinearSupport` marks it
// `CLAMP_TO_BORDER`-out-of-bounds falls back to
// `femeRTExpandBorderColorForFormatI32`'s own per-format-masked border
// default (roadmap L125(v)) rather than reading an address
// `femeRTApplyAddressMode` has already clamped in place.
FemeRTv4i32 femeCpuImageGather2DV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    int32_t Component, int32_t OffsetX, int32_t OffsetY,
    _Bool Mask) asm("feme.cpu.image.gather.2d.v4i32");

__attribute__((always_inline)) static FemeRTv4i32 femeCpuImageGather2DV4I32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float U, float V, int32_t Component, int32_t OffsetX, int32_t OffsetY,
    _Bool Mask) {
  FemeRTv4i32 Zero = {0, 0, 0, 0};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  uint32_t Chan = (uint32_t)Component > 3u ? 3u : (uint32_t)Component;
  FemeRTBilinearSupport S = femeRTComputeBilinearSupport(
      &Img, U, V, &Samp, /*Level=*/0, OffsetX, OffsetY);
  // Roadmap L125(q): the per-tap integer border default must go through
  // the image view's own swizzle just like every in-bounds tap already
  // does (`ApplySwizzle=1` below) -- previously returned unswizzled,
  // confirmed via a real CTS case,
  // `sampler.border_swizzle.r16_sint.barg.transparent_black.gather_3.*`,
  // to select the wrong (pre-swizzle) channel whenever every tap in the
  // gather footprint fell on the border. Roadmap L125(v): the default
  // itself now also comes from `Samp`'s own real border color (via
  // `femeRTExpandBorderColorForFormatI32`), not a fixed `{0, 0, 0, 1}`
  // literal -- see that helper's own comment for why.
  FemeRTv4i32 IntBorder = femeRTApplyImageSwizzleI32(
      femeRTSamplerBorderI32(&Samp, Img.Format), Img.Swizzle);
  FemeRTv4i32 T00 =
      (S.BorderX0 || S.BorderY0)
          ? femeRTResidentBorderI32(&Img, /*Level=*/0, /*Layer=*/0, S.X0, S.Y0,
                                    IntBorder)
          : femeRTFetchTexel2DI32(&Img, /*Level=*/0, /*Layer=*/0, S.X0, S.Y0,
                                  /*Sample=*/0,
                                  /*ApplySwizzle=*/1);
  femeRTResidencyTap(&Img, femeRTResidencyWeight(S.Wx));
  FemeRTv4i32 T10 =
      (S.BorderX1 || S.BorderY0)
          ? femeRTResidentBorderI32(&Img, /*Level=*/0, /*Layer=*/0, S.X1, S.Y0,
                                    IntBorder)
          : femeRTFetchTexel2DI32(&Img, /*Level=*/0, /*Layer=*/0, S.X1, S.Y0,
                                  /*Sample=*/0,
                                  /*ApplySwizzle=*/1);
  femeRTResidencyTap(&Img, femeRTResidencyWeight(S.Wy));
  FemeRTv4i32 T01 =
      (S.BorderX0 || S.BorderY1)
          ? femeRTResidentBorderI32(&Img, /*Level=*/0, /*Layer=*/0, S.X0, S.Y1,
                                    IntBorder)
          : femeRTFetchTexel2DI32(&Img, /*Level=*/0, /*Layer=*/0, S.X0, S.Y1,
                                  /*Sample=*/0,
                                  /*ApplySwizzle=*/1);
  femeRTResidencyTap(&Img, femeRTResidencyWeight(S.Wx) &&
                               femeRTResidencyWeight(S.Wy));
  FemeRTv4i32 T11 =
      (S.BorderX1 || S.BorderY1)
          ? femeRTResidentBorderI32(&Img, /*Level=*/0, /*Layer=*/0, S.X1, S.Y1,
                                    IntBorder)
          : femeRTFetchTexel2DI32(&Img, /*Level=*/0, /*Layer=*/0, S.X1, S.Y1,
                                  /*Sample=*/0,
                                  /*ApplySwizzle=*/1);
  femeRTResidencyTap(&Img, 1);
  FemeRTv4i32 Result;
  Result[0] = T01[Chan];
  Result[1] = T11[Chan];
  Result[2] = T10[Chan];
  Result[3] = T00[Chan];
  return Result;
}

__attribute__((always_inline)) FemeRTv4i32 femeCpuImageGather2DV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    int32_t Component, int32_t OffsetX, int32_t OffsetY, _Bool Mask) {
  return femeCpuImageGather2DV4I32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, U, V, Component, OffsetX, OffsetY, Mask);
}

uint32_t femeCpuImageGather2DV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    int32_t Component, int32_t OffsetX, int32_t OffsetY,
    _Bool Mask) asm("feme.cpu.image.gather.2d.v4i32.status");

__attribute__((always_inline)) uint32_t femeCpuImageGather2DV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    int32_t Component, int32_t OffsetX, int32_t OffsetY, _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageGather2DV4I32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, U, V, Component, OffsetX, OffsetY, Mask);
  return Ctx.Status;
}

// `feme.cpu.image.gather.2d.offsets.v4i32` (roadmap L125(n)): the
// `ConstOffsets`-plural counterpart of `femeCpuImageGather2DV4I32` above,
// mirroring `femeCpuImageGather2DOffsetsV4F32`'s own relationship to
// `femeCpuImageGather2DV4F32` -- same per-tap independent-offset
// `femeRTComputeGatherOffsetsSupport`, same swizzled integer border
// default (roadmap L125(q)/L125(v)).
FemeRTv4i32 femeCpuImageGather2DOffsetsV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    int32_t Component, int32_t OffsetX0, int32_t OffsetY0, int32_t OffsetX1,
    int32_t OffsetY1, int32_t OffsetX2, int32_t OffsetY2, int32_t OffsetX3,
    int32_t OffsetY3, _Bool Mask) asm("feme.cpu.image.gather.2d.offsets.v4i32");

__attribute__((always_inline)) static FemeRTv4i32
femeCpuImageGather2DOffsetsV4I32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float U, float V, int32_t Component, int32_t OffsetX0, int32_t OffsetY0,
    int32_t OffsetX1, int32_t OffsetY1, int32_t OffsetX2, int32_t OffsetY2,
    int32_t OffsetX3, int32_t OffsetY3, _Bool Mask) {
  FemeRTv4i32 Zero = {0, 0, 0, 0};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  uint32_t Chan = (uint32_t)Component > 3u ? 3u : (uint32_t)Component;
  FemeRTGatherOffsetsSupport S = femeRTComputeGatherOffsetsSupport(
      &Img, U, V, &Samp, /*Level=*/0, OffsetX0, OffsetY0, OffsetX1, OffsetY1,
      OffsetX2, OffsetY2, OffsetX3, OffsetY3);
  FemeRTv4i32 IntBorder = femeRTApplyImageSwizzleI32(
      femeRTSamplerBorderI32(&Samp, Img.Format), Img.Swizzle);
  FemeRTv4i32 Result;
  for (int I = 0; I != 4; ++I) {
    FemeRTv4i32 T =
        S.Border[I] ? femeRTResidentBorderI32(&Img, /*Level=*/0, /*Layer=*/0,
                                              S.X[I], S.Y[I], IntBorder)
                    : femeRTFetchTexel2DI32(&Img, /*Level=*/0, /*Layer=*/0,
                                            S.X[I], S.Y[I], /*Sample=*/0,
                                            /*ApplySwizzle=*/1);
    Result[I] = T[Chan];
  }
  return Result;
}

__attribute__((always_inline)) FemeRTv4i32 femeCpuImageGather2DOffsetsV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    int32_t Component, int32_t OffsetX0, int32_t OffsetY0, int32_t OffsetX1,
    int32_t OffsetY1, int32_t OffsetX2, int32_t OffsetY2, int32_t OffsetX3,
    int32_t OffsetY3, _Bool Mask) {
  return femeCpuImageGather2DOffsetsV4I32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, U, V, Component, OffsetX0, OffsetY0, OffsetX1, OffsetY1,
      OffsetX2, OffsetY2, OffsetX3, OffsetY3, Mask);
}

uint32_t femeCpuImageGather2DOffsetsV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    int32_t Component, int32_t OffsetX0, int32_t OffsetY0, int32_t OffsetX1,
    int32_t OffsetY1, int32_t OffsetX2, int32_t OffsetY2, int32_t OffsetX3,
    int32_t OffsetY3,
    _Bool Mask) asm("feme.cpu.image.gather.2d.offsets.v4i32.status");

__attribute__((always_inline)) uint32_t femeCpuImageGather2DOffsetsV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    int32_t Component, int32_t OffsetX0, int32_t OffsetY0, int32_t OffsetX1,
    int32_t OffsetY1, int32_t OffsetX2, int32_t OffsetY2, int32_t OffsetX3,
    int32_t OffsetY3, _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageGather2DOffsetsV4I32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, U, V, Component, OffsetX0, OffsetY0, OffsetX1,
      OffsetY1, OffsetX2, OffsetY2, OffsetX3, OffsetY3, Mask);
  return Ctx.Status;
}

// `feme.cpu.image.load.2d.v4f32`: reads one texel of a 2D image (sampled or
// storage) at integer coordinates `(X, Y)`, sample `Sample` (roadmap F8c;
// always `0` for a single-sample image or a caller with no per-sample
// index of its own -- see `ImageCalls.h`'s `createLoad2D` comment), and
// explicit mip `Mip`, with no sampler, no addressing mode and no filtering
// (DXIL's `Load`/Vulkan's `OpImageFetch`/`OpImageRead`): an out-of-range
// coordinate reads as zero rather than applying any address mode, since
// there is no sampler to supply one.
// Addressed Direct3D SRV loads use component mappings; Vulkan storage reads do
// not. The descriptor opt-in keeps the latter's existing semantics unchanged.
__attribute__((always_inline)) static _Bool
femeRTImageLoadUsesSwizzle(const FemeRTImageDescriptor *Img) {
  return (Img->Flags & 8u) != 0; // FEME_IMAGE_LOAD_SWIZZLE.
}

FemeRTv4f32
femeCpuImageLoad2DV4F32(const FemeRTImageDescriptor *ImageHeap,
                        uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X,
                        int32_t Y, uint32_t Mip, uint32_t Sample,
                        _Bool Mask) asm("feme.cpu.image.load.2d.v4f32");

__attribute__((always_inline)) static FemeRTv4f32 femeCpuImageLoad2DV4F32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y,
    uint32_t Mip, uint32_t Sample, _Bool Mask) {
  FemeRTv4f32 Zero = {0.0f, 0.0f, 0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  Zero = femeRTImageOOBValue(&Img);
  // Stock checks an out-of-range load at index 0.
  femeRTAccumulateResidency(&Img, Mip, 0, X, Y, 0);
  if (!Img.Data || Mip >= Img.MipLevels || Mip >= Img.MipLayoutCount ||
      Mip >= 32 || Sample >= Img.SampleCount)
    return Zero;
  if (X < 0 || Y < 0 || (uint32_t)X >= femeRTMipExtent(Img.Width, Mip) ||
      (uint32_t)Y >= femeRTMipExtent(Img.Height, Mip))
    return Zero;
  static const float NoBorder[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  return femeRTFetchTexel2D(&Img, Mip, /*Layer=*/0, X, Y, Sample,
                            /*UseBorder=*/0, NoBorder,
                            femeRTImageLoadUsesSwizzle(&Img));
}

__attribute__((always_inline)) FemeRTv4f32
femeCpuImageLoad2DV4F32(const FemeRTImageDescriptor *ImageHeap,
                        uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X,
                        int32_t Y, uint32_t Mip, uint32_t Sample, _Bool Mask) {
  return femeCpuImageLoad2DV4F32Impl(0, ImageHeap, ImageHeapCount, ImageIndex,
                                     X, Y, Mip, Sample, Mask);
}

uint32_t femeCpuImageLoad2DV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Mip, uint32_t Sample,
    _Bool Mask) asm("feme.cpu.image.load.2d.v4f32.status");

__attribute__((always_inline)) uint32_t femeCpuImageLoad2DV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Mip, uint32_t Sample,
    _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageLoad2DV4F32Impl(&Ctx, ImageHeap, ImageHeapCount, ImageIndex,
                                    X, Y, Mip, Sample, Mask);
  return Ctx.Status;
}

// `feme.cpu.image.load.2d.v4i32` (roadmap E26): the integer-format
// counterpart of `feme.cpu.image.load.2d.v4f32` above -- same bounds
// checking and no-sampler/no-filtering semantics, decoded through
// `femeRTUnpackImageTexelI32`'s `_UINT`/`_SINT` table instead of
// `femeRTUnpackImageTexel`'s float one. Takes a `Sample` operand (roadmap
// H19g), mirroring `feme.cpu.image.load.2d.v4f32`'s own.
FemeRTv4i32
femeCpuImageLoad2DV4I32(const FemeRTImageDescriptor *ImageHeap,
                        uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X,
                        int32_t Y, uint32_t Mip, uint32_t Sample,
                        _Bool Mask) asm("feme.cpu.image.load.2d.v4i32");

__attribute__((always_inline)) static FemeRTv4i32 femeCpuImageLoad2DV4I32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y,
    uint32_t Mip, uint32_t Sample, _Bool Mask) {
  FemeRTv4i32 Zero = {0, 0, 0, 0};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  Zero = femeRTImageOOBValueI32(&Img);
  // Stock checks an out-of-range load at index 0.
  femeRTAccumulateResidency(&Img, Mip, 0, X, Y, 0);
  if (!Img.Data || Mip >= Img.MipLevels || Mip >= Img.MipLayoutCount ||
      Mip >= 32 || Sample >= Img.SampleCount)
    return Zero;
  if (X < 0 || Y < 0 || (uint32_t)X >= femeRTMipExtent(Img.Width, Mip) ||
      (uint32_t)Y >= femeRTMipExtent(Img.Height, Mip))
    return Zero;
  return femeRTFetchTexel2DI32(&Img, Mip, /*Layer=*/0, X, Y, Sample,
                               femeRTImageLoadUsesSwizzle(&Img));
}

__attribute__((always_inline)) FemeRTv4i32
femeCpuImageLoad2DV4I32(const FemeRTImageDescriptor *ImageHeap,
                        uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X,
                        int32_t Y, uint32_t Mip, uint32_t Sample, _Bool Mask) {
  return femeCpuImageLoad2DV4I32Impl(0, ImageHeap, ImageHeapCount, ImageIndex,
                                     X, Y, Mip, Sample, Mask);
}

uint32_t femeCpuImageLoad2DV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Mip, uint32_t Sample,
    _Bool Mask) asm("feme.cpu.image.load.2d.v4i32.status");

__attribute__((always_inline)) uint32_t femeCpuImageLoad2DV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Mip, uint32_t Sample,
    _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageLoad2DV4I32Impl(&Ctx, ImageHeap, ImageHeapCount, ImageIndex,
                                    X, Y, Mip, Sample, Mask);
  return Ctx.Status;
}

// `feme.cpu.image.store.2d.v4f32` (roadmap H19a): writes one texel of a 2D
// storage image at integer coordinates `(X, Y)`, mip level 0, array layer
// 0, sample 0 (see `femeRTStoreTexel2D`'s own scope comment) -- Vulkan's
// `OpImageWrite`. An unbound (`!Img.Data`) or masked-off write is silently
// dropped, mirroring `femeCpuImageLoad2DV4F32`'s own unbound-read-as-zero
// treatment.
void femeCpuImageStore2DV4F32(const FemeRTImageDescriptor *ImageHeap,
                              uint32_t ImageHeapCount, uint32_t ImageIndex,
                              int32_t X, int32_t Y, FemeRTv4f32 Texel,
                              _Bool Mask) asm("feme.cpu.image.store.2d.v4f32");

__attribute__((always_inline)) void femeCpuImageStore2DV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, FemeRTv4f32 Texel,
    _Bool Mask) {
  if (!Mask)
    return;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  femeRTStoreTexel2D(&Img, X, Y, Texel);
}

// `feme.cpu.image.store.2d.v4i32` (roadmap H19a): the integer-format
// counterpart of `feme.cpu.image.store.2d.v4f32` above.
void femeCpuImageStore2DV4I32(const FemeRTImageDescriptor *ImageHeap,
                              uint32_t ImageHeapCount, uint32_t ImageIndex,
                              int32_t X, int32_t Y, FemeRTv4i32 Texel,
                              _Bool Mask) asm("feme.cpu.image.store.2d.v4i32");

__attribute__((always_inline)) void femeCpuImageStore2DV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, FemeRTv4i32 Texel,
    _Bool Mask) {
  if (!Mask)
    return;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  femeRTStoreTexel2DI32(&Img, X, Y, Texel);
}

// `feme.cpu.image.atomic.add.2d.i32` (roadmap H8v): `OpAtomicIAdd` against
// a plain, non-arrayed, single-32-bit-scalar storage image (`R32_SINT`/
// `R32_UINT`) -- adds \p Value to the texel at `(X, Y)`, mip level 0,
// array layer 0, returning the pre-op value. Uses a real hardware atomic
// (`__atomic_fetch_add`, sequentially consistent) rather than a plain
// load-modify-store, since `Executor.cpp`'s own tiled dispatch (roadmap
// R33) runs separate shader invocations on separate host threads, exactly
// like a real GPU's own concurrent invocations. An unbound image or an
// out-of-bounds/masked-off access returns 0, mirroring
// `femeCpuImageLoad2DV4I32`'s own unbound-read-as-zero treatment (there is
// no well-defined "old value" to return in either case).
int32_t femeCpuImageAtomicAdd2D(const FemeRTImageDescriptor *ImageHeap,
                                uint32_t ImageHeapCount, uint32_t ImageIndex,
                                int32_t X, int32_t Y, int32_t Value,
                                _Bool Mask) asm("feme.cpu.image.atomic.add.2d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicAdd2D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2D(&Img, X, Y);
  if (!Addr)
    return 0;
  return __atomic_fetch_add(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.sub.2d.i32` (roadmap H8v): `OpAtomicISub`'s
// counterpart to `feme.cpu.image.atomic.add.2d.i32` above. See its doc for
// the shared bounds/threading rationale.
int32_t femeCpuImageAtomicSub2D(const FemeRTImageDescriptor *ImageHeap,
                                uint32_t ImageHeapCount, uint32_t ImageIndex,
                                int32_t X, int32_t Y, int32_t Value,
                                _Bool Mask) asm("feme.cpu.image.atomic.sub.2d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicSub2D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2D(&Img, X, Y);
  if (!Addr)
    return 0;
  return __atomic_fetch_sub(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.and.2d.i32` (roadmap H8v): `OpAtomicAnd`'s
// counterpart to `feme.cpu.image.atomic.add.2d.i32` above.
int32_t femeCpuImageAtomicAnd2D(const FemeRTImageDescriptor *ImageHeap,
                                uint32_t ImageHeapCount, uint32_t ImageIndex,
                                int32_t X, int32_t Y, int32_t Value,
                                _Bool Mask) asm("feme.cpu.image.atomic.and.2d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicAnd2D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2D(&Img, X, Y);
  if (!Addr)
    return 0;
  return __atomic_fetch_and(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.or.2d.i32` (roadmap H8v): `OpAtomicOr`'s
// counterpart to `feme.cpu.image.atomic.add.2d.i32` above.
int32_t femeCpuImageAtomicOr2D(const FemeRTImageDescriptor *ImageHeap,
                               uint32_t ImageHeapCount, uint32_t ImageIndex,
                               int32_t X, int32_t Y, int32_t Value,
                               _Bool Mask) asm("feme.cpu.image.atomic.or.2d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicOr2D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2D(&Img, X, Y);
  if (!Addr)
    return 0;
  return __atomic_fetch_or(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.xor.2d.i32` (roadmap H8v): `OpAtomicXor`'s
// counterpart to `feme.cpu.image.atomic.add.2d.i32` above.
int32_t femeCpuImageAtomicXor2D(const FemeRTImageDescriptor *ImageHeap,
                                uint32_t ImageHeapCount, uint32_t ImageIndex,
                                int32_t X, int32_t Y, int32_t Value,
                                _Bool Mask) asm("feme.cpu.image.atomic.xor.2d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicXor2D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2D(&Img, X, Y);
  if (!Addr)
    return 0;
  return __atomic_fetch_xor(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.smax.2d.i32` (roadmap H8v): `OpAtomicSMax`'s
// counterpart to `feme.cpu.image.atomic.add.2d.i32` above -- a signed
// maximum, operating on the texel address's own `int32_t *` type directly.
int32_t
femeCpuImageAtomicSMax2D(const FemeRTImageDescriptor *ImageHeap,
                         uint32_t ImageHeapCount, uint32_t ImageIndex,
                         int32_t X, int32_t Y, int32_t Value,
                         _Bool Mask) asm("feme.cpu.image.atomic.smax.2d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicSMax2D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2D(&Img, X, Y);
  if (!Addr)
    return 0;
  return __atomic_fetch_max(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.smin.2d.i32` (roadmap H8v): `OpAtomicSMin`'s
// counterpart to `feme.cpu.image.atomic.add.2d.i32` above -- a signed
// minimum, mirroring `femeCpuImageAtomicSMax2D`'s own signed-comparison
// treatment.
int32_t
femeCpuImageAtomicSMin2D(const FemeRTImageDescriptor *ImageHeap,
                         uint32_t ImageHeapCount, uint32_t ImageIndex,
                         int32_t X, int32_t Y, int32_t Value,
                         _Bool Mask) asm("feme.cpu.image.atomic.smin.2d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicSMin2D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2D(&Img, X, Y);
  if (!Addr)
    return 0;
  return __atomic_fetch_min(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.umax.2d.i32` (roadmap H8v): `OpAtomicUMax`'s
// counterpart to `feme.cpu.image.atomic.add.2d.i32` above -- an *unsigned*
// maximum, requiring a cast to `uint32_t *` so `__atomic_fetch_max`
// compares \p Value bitwise-reinterpreted as unsigned rather than signed
// (mirroring the signed/unsigned split every other `femeRT*` integer
// helper already makes at the `_SINT`/`_UINT` format boundary).
int32_t
femeCpuImageAtomicUMax2D(const FemeRTImageDescriptor *ImageHeap,
                         uint32_t ImageHeapCount, uint32_t ImageIndex,
                         int32_t X, int32_t Y, int32_t Value,
                         _Bool Mask) asm("feme.cpu.image.atomic.umax.2d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicUMax2D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2D(&Img, X, Y);
  if (!Addr)
    return 0;
  uint32_t UValue = (uint32_t)Value;
  return (int32_t)__atomic_fetch_max((uint32_t *)Addr, UValue,
                                     __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.umin.2d.i32` (roadmap H8v): `OpAtomicUMin`'s
// counterpart to `feme.cpu.image.atomic.add.2d.i32` above -- an unsigned
// minimum, mirroring `femeCpuImageAtomicUMax2D`'s own unsigned-comparison
// treatment.
int32_t
femeCpuImageAtomicUMin2D(const FemeRTImageDescriptor *ImageHeap,
                         uint32_t ImageHeapCount, uint32_t ImageIndex,
                         int32_t X, int32_t Y, int32_t Value,
                         _Bool Mask) asm("feme.cpu.image.atomic.umin.2d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicUMin2D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2D(&Img, X, Y);
  if (!Addr)
    return 0;
  uint32_t UValue = (uint32_t)Value;
  return (int32_t)__atomic_fetch_min((uint32_t *)Addr, UValue,
                                     __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.exchange.2d.i32` (roadmap H8v):
// `OpAtomicExchange`'s counterpart to `feme.cpu.image.atomic.add.2d.i32`
// above -- an unconditional swap, returning the pre-op value.
int32_t femeCpuImageAtomicExchange2D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Value,
    _Bool Mask) asm("feme.cpu.image.atomic.exchange.2d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicExchange2D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2D(&Img, X, Y);
  if (!Addr)
    return 0;
  return __atomic_exchange_n(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.compare_exchange.2d.i32` (roadmap H8v):
// `OpAtomicCompareExchange`'s counterpart to
// `feme.cpu.image.atomic.add.2d.i32` above -- the texel is only replaced
// with \p Value when it currently equals \p Comparator, but the value
// returned is always the pre-op value in memory either way, matching
// `OpAtomicCompareExchange`'s own result semantics (see
// `__atomic_compare_exchange_n`'s own identical "expected updated in
// place on failure" behavior, which is exactly what this needs).
int32_t femeCpuImageAtomicCompareExchange2D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Comparator,
    int32_t Value,
    _Bool Mask) asm("feme.cpu.image.atomic.compare_exchange.2d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicCompareExchange2D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Comparator,
    int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2D(&Img, X, Y);
  if (!Addr)
    return 0;
  int32_t Expected = Comparator;
  __atomic_compare_exchange_n(Addr, &Expected, Value, /*weak=*/0,
                              __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
  return Expected;
}

// ===--- `1d` image-atomic runtime entry points (roadmap L244) ---===

// `feme.cpu.image.atomic.add.1d.i32` (roadmap L244): `OpAtomicIAdd`'s
// counterpart to `feme.cpu.image.atomic.add.2d.i32`, applied
// instead to a plain, non-arrayed 1D storage image.
int32_t
femeCpuImageAtomicAdd1D(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.add.1d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicAdd1D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress1D(&Img, X);
  if (!Addr)
    return 0;
  return __atomic_fetch_add(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.sub.1d.i32` (roadmap L244): `OpAtomicISub`'s
// counterpart to `feme.cpu.image.atomic.sub.2d.i32`, applied
// instead to a plain, non-arrayed 1D storage image.
int32_t
femeCpuImageAtomicSub1D(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.sub.1d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicSub1D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress1D(&Img, X);
  if (!Addr)
    return 0;
  return __atomic_fetch_sub(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.and.1d.i32` (roadmap L244): `OpAtomicAnd`'s
// counterpart to `feme.cpu.image.atomic.and.2d.i32`, applied
// instead to a plain, non-arrayed 1D storage image.
int32_t
femeCpuImageAtomicAnd1D(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.and.1d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicAnd1D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress1D(&Img, X);
  if (!Addr)
    return 0;
  return __atomic_fetch_and(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.or.1d.i32` (roadmap L244): `OpAtomicOr`'s
// counterpart to `feme.cpu.image.atomic.or.2d.i32`, applied
// instead to a plain, non-arrayed 1D storage image.
int32_t
femeCpuImageAtomicOr1D(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.or.1d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicOr1D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress1D(&Img, X);
  if (!Addr)
    return 0;
  return __atomic_fetch_or(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.xor.1d.i32` (roadmap L244): `OpAtomicXor`'s
// counterpart to `feme.cpu.image.atomic.xor.2d.i32`, applied
// instead to a plain, non-arrayed 1D storage image.
int32_t
femeCpuImageAtomicXor1D(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.xor.1d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicXor1D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress1D(&Img, X);
  if (!Addr)
    return 0;
  return __atomic_fetch_xor(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.smax.1d.i32` (roadmap L244): `OpAtomicSMax`'s
// counterpart to `feme.cpu.image.atomic.smax.2d.i32`, applied
// instead to a plain, non-arrayed 1D storage image -- a signed comparison.
int32_t
femeCpuImageAtomicSMax1D(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.smax.1d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicSMax1D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress1D(&Img, X);
  if (!Addr)
    return 0;
  return __atomic_fetch_max(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.smin.1d.i32` (roadmap L244): `OpAtomicSMin`'s
// counterpart to `feme.cpu.image.atomic.smin.2d.i32`, applied
// instead to a plain, non-arrayed 1D storage image -- a signed comparison.
int32_t
femeCpuImageAtomicSMin1D(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.smin.1d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicSMin1D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress1D(&Img, X);
  if (!Addr)
    return 0;
  return __atomic_fetch_min(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.umax.1d.i32` (roadmap L244): `OpAtomicUMax`'s
// counterpart to `feme.cpu.image.atomic.umax.2d.i32`, applied
// instead to a plain, non-arrayed 1D storage image -- a unsigned comparison.
int32_t
femeCpuImageAtomicUMax1D(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.umax.1d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicUMax1D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress1D(&Img, X);
  if (!Addr)
    return 0;
  return (int32_t)__atomic_fetch_max((uint32_t *)Addr, (uint32_t)Value,
                                     __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.umin.1d.i32` (roadmap L244): `OpAtomicUMin`'s
// counterpart to `feme.cpu.image.atomic.umin.2d.i32`, applied
// instead to a plain, non-arrayed 1D storage image -- a unsigned comparison.
int32_t
femeCpuImageAtomicUMin1D(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.umin.1d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicUMin1D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress1D(&Img, X);
  if (!Addr)
    return 0;
  return (int32_t)__atomic_fetch_min((uint32_t *)Addr, (uint32_t)Value,
                                     __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.exchange.1d.i32` (roadmap L244): `OpAtomicExchange`'s
// counterpart to `feme.cpu.image.atomic.exchange.2d.i32`, applied
// instead to a plain, non-arrayed 1D storage image.
int32_t
femeCpuImageAtomicExchange1D(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.exchange.1d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicExchange1D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress1D(&Img, X);
  if (!Addr)
    return 0;
  return __atomic_exchange_n(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.compare_exchange.1d.i32` (roadmap L244):
// `OpAtomicCompareExchange`'s counterpart to
// `feme.cpu.image.atomic.add.1d.i32` above, mirroring
// `femeCpuImageAtomicCompareExchange2D`'s own identical semantics,
// applied instead to the same shape `femeCpuImageAtomicAdd1D`
// above documents.
int32_t femeCpuImageAtomicCompareExchange1D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Comparator, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.compare_exchange.1d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicCompareExchange1D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Comparator, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress1D(&Img, X);
  if (!Addr)
    return 0;
  int32_t Expected = Comparator;
  __atomic_compare_exchange_n(Addr, &Expected, Value, /*weak=*/0,
                              __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
  return Expected;
}

// ===--- `1darray` image-atomic runtime entry points (roadmap L244) ---===

// `feme.cpu.image.atomic.add.1darray.i32` (roadmap L244): `OpAtomicIAdd`'s
// counterpart to `feme.cpu.image.atomic.add.2d.i32`, applied
// instead to an arrayed 1D storage image (`Layer` is the array layer).
int32_t
femeCpuImageAtomicAdd1DArray(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Layer, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.add.1darray.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicAdd1DArray(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Layer, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress1DArray(&Img, X, (uint32_t)Layer);
  if (!Addr)
    return 0;
  return __atomic_fetch_add(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.sub.1darray.i32` (roadmap L244): `OpAtomicISub`'s
// counterpart to `feme.cpu.image.atomic.sub.2d.i32`, applied
// instead to an arrayed 1D storage image (`Layer` is the array layer).
int32_t
femeCpuImageAtomicSub1DArray(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Layer, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.sub.1darray.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicSub1DArray(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Layer, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress1DArray(&Img, X, (uint32_t)Layer);
  if (!Addr)
    return 0;
  return __atomic_fetch_sub(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.and.1darray.i32` (roadmap L244): `OpAtomicAnd`'s
// counterpart to `feme.cpu.image.atomic.and.2d.i32`, applied
// instead to an arrayed 1D storage image (`Layer` is the array layer).
int32_t
femeCpuImageAtomicAnd1DArray(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Layer, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.and.1darray.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicAnd1DArray(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Layer, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress1DArray(&Img, X, (uint32_t)Layer);
  if (!Addr)
    return 0;
  return __atomic_fetch_and(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.or.1darray.i32` (roadmap L244): `OpAtomicOr`'s
// counterpart to `feme.cpu.image.atomic.or.2d.i32`, applied
// instead to an arrayed 1D storage image (`Layer` is the array layer).
int32_t
femeCpuImageAtomicOr1DArray(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Layer, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.or.1darray.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicOr1DArray(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Layer, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress1DArray(&Img, X, (uint32_t)Layer);
  if (!Addr)
    return 0;
  return __atomic_fetch_or(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.xor.1darray.i32` (roadmap L244): `OpAtomicXor`'s
// counterpart to `feme.cpu.image.atomic.xor.2d.i32`, applied
// instead to an arrayed 1D storage image (`Layer` is the array layer).
int32_t
femeCpuImageAtomicXor1DArray(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Layer, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.xor.1darray.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicXor1DArray(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Layer, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress1DArray(&Img, X, (uint32_t)Layer);
  if (!Addr)
    return 0;
  return __atomic_fetch_xor(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.smax.1darray.i32` (roadmap L244): `OpAtomicSMax`'s
// counterpart to `feme.cpu.image.atomic.smax.2d.i32`, applied
// instead to an arrayed 1D storage image (`Layer` is the array layer) -- a signed comparison.
int32_t
femeCpuImageAtomicSMax1DArray(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Layer, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.smax.1darray.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicSMax1DArray(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Layer, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress1DArray(&Img, X, (uint32_t)Layer);
  if (!Addr)
    return 0;
  return __atomic_fetch_max(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.smin.1darray.i32` (roadmap L244): `OpAtomicSMin`'s
// counterpart to `feme.cpu.image.atomic.smin.2d.i32`, applied
// instead to an arrayed 1D storage image (`Layer` is the array layer) -- a signed comparison.
int32_t
femeCpuImageAtomicSMin1DArray(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Layer, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.smin.1darray.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicSMin1DArray(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Layer, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress1DArray(&Img, X, (uint32_t)Layer);
  if (!Addr)
    return 0;
  return __atomic_fetch_min(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.umax.1darray.i32` (roadmap L244): `OpAtomicUMax`'s
// counterpart to `feme.cpu.image.atomic.umax.2d.i32`, applied
// instead to an arrayed 1D storage image (`Layer` is the array layer) -- a unsigned comparison.
int32_t
femeCpuImageAtomicUMax1DArray(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Layer, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.umax.1darray.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicUMax1DArray(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Layer, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress1DArray(&Img, X, (uint32_t)Layer);
  if (!Addr)
    return 0;
  return (int32_t)__atomic_fetch_max((uint32_t *)Addr, (uint32_t)Value,
                                     __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.umin.1darray.i32` (roadmap L244): `OpAtomicUMin`'s
// counterpart to `feme.cpu.image.atomic.umin.2d.i32`, applied
// instead to an arrayed 1D storage image (`Layer` is the array layer) -- a unsigned comparison.
int32_t
femeCpuImageAtomicUMin1DArray(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Layer, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.umin.1darray.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicUMin1DArray(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Layer, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress1DArray(&Img, X, (uint32_t)Layer);
  if (!Addr)
    return 0;
  return (int32_t)__atomic_fetch_min((uint32_t *)Addr, (uint32_t)Value,
                                     __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.exchange.1darray.i32` (roadmap L244): `OpAtomicExchange`'s
// counterpart to `feme.cpu.image.atomic.exchange.2d.i32`, applied
// instead to an arrayed 1D storage image (`Layer` is the array layer).
int32_t
femeCpuImageAtomicExchange1DArray(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Layer, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.exchange.1darray.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicExchange1DArray(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Layer, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress1DArray(&Img, X, (uint32_t)Layer);
  if (!Addr)
    return 0;
  return __atomic_exchange_n(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.compare_exchange.1darray.i32` (roadmap L244):
// `OpAtomicCompareExchange`'s counterpart to
// `feme.cpu.image.atomic.add.1darray.i32` above, mirroring
// `femeCpuImageAtomicCompareExchange2D`'s own identical semantics,
// applied instead to the same shape `femeCpuImageAtomicAdd1DArray`
// above documents.
int32_t femeCpuImageAtomicCompareExchange1DArray(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Layer, int32_t Comparator, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.compare_exchange.1darray.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicCompareExchange1DArray(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Layer, int32_t Comparator, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress1DArray(&Img, X, (uint32_t)Layer);
  if (!Addr)
    return 0;
  int32_t Expected = Comparator;
  __atomic_compare_exchange_n(Addr, &Expected, Value, /*weak=*/0,
                              __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
  return Expected;
}

// ===--- `2darray` image-atomic runtime entry points (roadmap L244) ---===

// `feme.cpu.image.atomic.add.2darray.i32` (roadmap L244): `OpAtomicIAdd`'s
// counterpart to `feme.cpu.image.atomic.add.2d.i32`, applied
// instead to an arrayed 2D storage image, or a genuine storage cube array
// with its already-flattened `layer * 6 + face` passed as `Layer` (roadmap
// L232).
int32_t
femeCpuImageAtomicAdd2DArray(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.add.2darray.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicAdd2DArray(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DArray(&Img, X, Y, (uint32_t)Layer);
  if (!Addr)
    return 0;
  return __atomic_fetch_add(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.sub.2darray.i32` (roadmap L244): `OpAtomicISub`'s
// counterpart to `feme.cpu.image.atomic.sub.2d.i32`, applied
// instead to an arrayed 2D storage image, or a genuine storage cube array
// with its already-flattened `layer * 6 + face` passed as `Layer` (roadmap
// L232).
int32_t
femeCpuImageAtomicSub2DArray(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.sub.2darray.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicSub2DArray(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DArray(&Img, X, Y, (uint32_t)Layer);
  if (!Addr)
    return 0;
  return __atomic_fetch_sub(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.and.2darray.i32` (roadmap L244): `OpAtomicAnd`'s
// counterpart to `feme.cpu.image.atomic.and.2d.i32`, applied
// instead to an arrayed 2D storage image, or a genuine storage cube array
// with its already-flattened `layer * 6 + face` passed as `Layer` (roadmap
// L232).
int32_t
femeCpuImageAtomicAnd2DArray(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.and.2darray.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicAnd2DArray(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DArray(&Img, X, Y, (uint32_t)Layer);
  if (!Addr)
    return 0;
  return __atomic_fetch_and(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.or.2darray.i32` (roadmap L244): `OpAtomicOr`'s
// counterpart to `feme.cpu.image.atomic.or.2d.i32`, applied
// instead to an arrayed 2D storage image, or a genuine storage cube array
// with its already-flattened `layer * 6 + face` passed as `Layer` (roadmap
// L232).
int32_t
femeCpuImageAtomicOr2DArray(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.or.2darray.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicOr2DArray(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DArray(&Img, X, Y, (uint32_t)Layer);
  if (!Addr)
    return 0;
  return __atomic_fetch_or(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.xor.2darray.i32` (roadmap L244): `OpAtomicXor`'s
// counterpart to `feme.cpu.image.atomic.xor.2d.i32`, applied
// instead to an arrayed 2D storage image, or a genuine storage cube array
// with its already-flattened `layer * 6 + face` passed as `Layer` (roadmap
// L232).
int32_t
femeCpuImageAtomicXor2DArray(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.xor.2darray.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicXor2DArray(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DArray(&Img, X, Y, (uint32_t)Layer);
  if (!Addr)
    return 0;
  return __atomic_fetch_xor(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.smax.2darray.i32` (roadmap L244): `OpAtomicSMax`'s
// counterpart to `feme.cpu.image.atomic.smax.2d.i32`, applied
// instead to an arrayed 2D storage image, or a genuine storage cube array
// with its already-flattened `layer * 6 + face` passed as `Layer` (roadmap
// L232) -- a signed comparison.
int32_t
femeCpuImageAtomicSMax2DArray(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.smax.2darray.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicSMax2DArray(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DArray(&Img, X, Y, (uint32_t)Layer);
  if (!Addr)
    return 0;
  return __atomic_fetch_max(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.smin.2darray.i32` (roadmap L244): `OpAtomicSMin`'s
// counterpart to `feme.cpu.image.atomic.smin.2d.i32`, applied
// instead to an arrayed 2D storage image, or a genuine storage cube array
// with its already-flattened `layer * 6 + face` passed as `Layer` (roadmap
// L232) -- a signed comparison.
int32_t
femeCpuImageAtomicSMin2DArray(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.smin.2darray.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicSMin2DArray(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DArray(&Img, X, Y, (uint32_t)Layer);
  if (!Addr)
    return 0;
  return __atomic_fetch_min(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.umax.2darray.i32` (roadmap L244): `OpAtomicUMax`'s
// counterpart to `feme.cpu.image.atomic.umax.2d.i32`, applied
// instead to an arrayed 2D storage image, or a genuine storage cube array
// with its already-flattened `layer * 6 + face` passed as `Layer` (roadmap
// L232) -- a unsigned comparison.
int32_t
femeCpuImageAtomicUMax2DArray(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.umax.2darray.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicUMax2DArray(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DArray(&Img, X, Y, (uint32_t)Layer);
  if (!Addr)
    return 0;
  return (int32_t)__atomic_fetch_max((uint32_t *)Addr, (uint32_t)Value,
                                     __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.umin.2darray.i32` (roadmap L244): `OpAtomicUMin`'s
// counterpart to `feme.cpu.image.atomic.umin.2d.i32`, applied
// instead to an arrayed 2D storage image, or a genuine storage cube array
// with its already-flattened `layer * 6 + face` passed as `Layer` (roadmap
// L232) -- a unsigned comparison.
int32_t
femeCpuImageAtomicUMin2DArray(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.umin.2darray.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicUMin2DArray(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DArray(&Img, X, Y, (uint32_t)Layer);
  if (!Addr)
    return 0;
  return (int32_t)__atomic_fetch_min((uint32_t *)Addr, (uint32_t)Value,
                                     __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.exchange.2darray.i32` (roadmap L244): `OpAtomicExchange`'s
// counterpart to `feme.cpu.image.atomic.exchange.2d.i32`, applied
// instead to an arrayed 2D storage image, or a genuine storage cube array
// with its already-flattened `layer * 6 + face` passed as `Layer` (roadmap
// L232).
int32_t
femeCpuImageAtomicExchange2DArray(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.exchange.2darray.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicExchange2DArray(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DArray(&Img, X, Y, (uint32_t)Layer);
  if (!Addr)
    return 0;
  return __atomic_exchange_n(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.compare_exchange.2darray.i32` (roadmap L244):
// `OpAtomicCompareExchange`'s counterpart to
// `feme.cpu.image.atomic.add.2darray.i32` above, mirroring
// `femeCpuImageAtomicCompareExchange2D`'s own identical semantics,
// applied instead to the same shape `femeCpuImageAtomicAdd2DArray`
// above documents.
int32_t femeCpuImageAtomicCompareExchange2DArray(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, int32_t Comparator, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.compare_exchange.2darray.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicCompareExchange2DArray(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, int32_t Comparator, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DArray(&Img, X, Y, (uint32_t)Layer);
  if (!Addr)
    return 0;
  int32_t Expected = Comparator;
  __atomic_compare_exchange_n(Addr, &Expected, Value, /*weak=*/0,
                              __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
  return Expected;
}

// ===--- `3d` image-atomic runtime entry points (roadmap L244) ---===

// `feme.cpu.image.atomic.add.3d.i32` (roadmap L244): `OpAtomicIAdd`'s
// counterpart to `feme.cpu.image.atomic.add.2d.i32`, applied
// instead to a plain 3D storage image (`Z` is the depth slice, always mip level 0).
int32_t
femeCpuImageAtomicAdd3D(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.add.3d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicAdd3D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress3D(&Img, X, Y, Z);
  if (!Addr)
    return 0;
  return __atomic_fetch_add(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.sub.3d.i32` (roadmap L244): `OpAtomicISub`'s
// counterpart to `feme.cpu.image.atomic.sub.2d.i32`, applied
// instead to a plain 3D storage image (`Z` is the depth slice, always mip level 0).
int32_t
femeCpuImageAtomicSub3D(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.sub.3d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicSub3D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress3D(&Img, X, Y, Z);
  if (!Addr)
    return 0;
  return __atomic_fetch_sub(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.and.3d.i32` (roadmap L244): `OpAtomicAnd`'s
// counterpart to `feme.cpu.image.atomic.and.2d.i32`, applied
// instead to a plain 3D storage image (`Z` is the depth slice, always mip level 0).
int32_t
femeCpuImageAtomicAnd3D(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.and.3d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicAnd3D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress3D(&Img, X, Y, Z);
  if (!Addr)
    return 0;
  return __atomic_fetch_and(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.or.3d.i32` (roadmap L244): `OpAtomicOr`'s
// counterpart to `feme.cpu.image.atomic.or.2d.i32`, applied
// instead to a plain 3D storage image (`Z` is the depth slice, always mip level 0).
int32_t
femeCpuImageAtomicOr3D(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.or.3d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicOr3D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress3D(&Img, X, Y, Z);
  if (!Addr)
    return 0;
  return __atomic_fetch_or(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.xor.3d.i32` (roadmap L244): `OpAtomicXor`'s
// counterpart to `feme.cpu.image.atomic.xor.2d.i32`, applied
// instead to a plain 3D storage image (`Z` is the depth slice, always mip level 0).
int32_t
femeCpuImageAtomicXor3D(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.xor.3d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicXor3D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress3D(&Img, X, Y, Z);
  if (!Addr)
    return 0;
  return __atomic_fetch_xor(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.smax.3d.i32` (roadmap L244): `OpAtomicSMax`'s
// counterpart to `feme.cpu.image.atomic.smax.2d.i32`, applied
// instead to a plain 3D storage image (`Z` is the depth slice, always mip level 0) -- a signed comparison.
int32_t
femeCpuImageAtomicSMax3D(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.smax.3d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicSMax3D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress3D(&Img, X, Y, Z);
  if (!Addr)
    return 0;
  return __atomic_fetch_max(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.smin.3d.i32` (roadmap L244): `OpAtomicSMin`'s
// counterpart to `feme.cpu.image.atomic.smin.2d.i32`, applied
// instead to a plain 3D storage image (`Z` is the depth slice, always mip level 0) -- a signed comparison.
int32_t
femeCpuImageAtomicSMin3D(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.smin.3d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicSMin3D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress3D(&Img, X, Y, Z);
  if (!Addr)
    return 0;
  return __atomic_fetch_min(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.umax.3d.i32` (roadmap L244): `OpAtomicUMax`'s
// counterpart to `feme.cpu.image.atomic.umax.2d.i32`, applied
// instead to a plain 3D storage image (`Z` is the depth slice, always mip level 0) -- a unsigned comparison.
int32_t
femeCpuImageAtomicUMax3D(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.umax.3d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicUMax3D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress3D(&Img, X, Y, Z);
  if (!Addr)
    return 0;
  return (int32_t)__atomic_fetch_max((uint32_t *)Addr, (uint32_t)Value,
                                     __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.umin.3d.i32` (roadmap L244): `OpAtomicUMin`'s
// counterpart to `feme.cpu.image.atomic.umin.2d.i32`, applied
// instead to a plain 3D storage image (`Z` is the depth slice, always mip level 0) -- a unsigned comparison.
int32_t
femeCpuImageAtomicUMin3D(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.umin.3d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicUMin3D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress3D(&Img, X, Y, Z);
  if (!Addr)
    return 0;
  return (int32_t)__atomic_fetch_min((uint32_t *)Addr, (uint32_t)Value,
                                     __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.exchange.3d.i32` (roadmap L244): `OpAtomicExchange`'s
// counterpart to `feme.cpu.image.atomic.exchange.2d.i32`, applied
// instead to a plain 3D storage image (`Z` is the depth slice, always mip level 0).
int32_t
femeCpuImageAtomicExchange3D(const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.exchange.3d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicExchange3D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress3D(&Img, X, Y, Z);
  if (!Addr)
    return 0;
  return __atomic_exchange_n(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.compare_exchange.3d.i32` (roadmap L244):
// `OpAtomicCompareExchange`'s counterpart to
// `feme.cpu.image.atomic.add.3d.i32` above, mirroring
// `femeCpuImageAtomicCompareExchange2D`'s own identical semantics,
// applied instead to the same shape `femeCpuImageAtomicAdd3D`
// above documents.
int32_t femeCpuImageAtomicCompareExchange3D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, int32_t Comparator, int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.compare_exchange.3d.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicCompareExchange3D(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, int32_t Comparator, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress3D(&Img, X, Y, Z);
  if (!Addr)
    return 0;
  int32_t Expected = Comparator;
  __atomic_compare_exchange_n(Addr, &Expected, Value, /*weak=*/0,
                              __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
  return Expected;
}

// `feme.cpu.image.atomic.add.2dms.i32` (roadmap L415): `OpAtomicAdd`'s counterpart to
// `femeCpuImageAtomicAdd2D` above, applied instead to a plain, non-arrayed
// multisampled 2D storage image -- \p Sample selects which of the image's
// per-texel samples this atomic addresses, via
// `femeRTAtomicTexelAddress2DMS`'s own per-sample addressing (mirroring
// `femeRTStoreTexel2DMS`'s own `Sample` operand on the ordinary-store
// side).
int32_t femeCpuImageAtomicAdd2DMS(const FemeRTImageDescriptor *ImageHeap,
                          uint32_t ImageHeapCount, uint32_t ImageIndex,
                          int32_t X, int32_t Y, uint32_t Sample,
                          int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.add.2dms.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicAdd2DMS(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Sample,
    int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DMS(&Img, X, Y, Sample);
  if (!Addr)
    return 0;
  return __atomic_fetch_add(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.sub.2dms.i32` (roadmap L415): `OpAtomicSub`'s counterpart to
// `femeCpuImageAtomicSub2D` above, applied instead to a plain, non-arrayed
// multisampled 2D storage image -- \p Sample selects which of the image's
// per-texel samples this atomic addresses, via
// `femeRTAtomicTexelAddress2DMS`'s own per-sample addressing (mirroring
// `femeRTStoreTexel2DMS`'s own `Sample` operand on the ordinary-store
// side).
int32_t femeCpuImageAtomicSub2DMS(const FemeRTImageDescriptor *ImageHeap,
                          uint32_t ImageHeapCount, uint32_t ImageIndex,
                          int32_t X, int32_t Y, uint32_t Sample,
                          int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.sub.2dms.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicSub2DMS(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Sample,
    int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DMS(&Img, X, Y, Sample);
  if (!Addr)
    return 0;
  return __atomic_fetch_sub(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.and.2dms.i32` (roadmap L415): `OpAtomicAnd`'s counterpart to
// `femeCpuImageAtomicAnd2D` above, applied instead to a plain, non-arrayed
// multisampled 2D storage image -- \p Sample selects which of the image's
// per-texel samples this atomic addresses, via
// `femeRTAtomicTexelAddress2DMS`'s own per-sample addressing (mirroring
// `femeRTStoreTexel2DMS`'s own `Sample` operand on the ordinary-store
// side).
int32_t femeCpuImageAtomicAnd2DMS(const FemeRTImageDescriptor *ImageHeap,
                          uint32_t ImageHeapCount, uint32_t ImageIndex,
                          int32_t X, int32_t Y, uint32_t Sample,
                          int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.and.2dms.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicAnd2DMS(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Sample,
    int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DMS(&Img, X, Y, Sample);
  if (!Addr)
    return 0;
  return __atomic_fetch_and(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.or.2dms.i32` (roadmap L415): `OpAtomicOr`'s counterpart to
// `femeCpuImageAtomicOr2D` above, applied instead to a plain, non-arrayed
// multisampled 2D storage image -- \p Sample selects which of the image's
// per-texel samples this atomic addresses, via
// `femeRTAtomicTexelAddress2DMS`'s own per-sample addressing (mirroring
// `femeRTStoreTexel2DMS`'s own `Sample` operand on the ordinary-store
// side).
int32_t femeCpuImageAtomicOr2DMS(const FemeRTImageDescriptor *ImageHeap,
                          uint32_t ImageHeapCount, uint32_t ImageIndex,
                          int32_t X, int32_t Y, uint32_t Sample,
                          int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.or.2dms.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicOr2DMS(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Sample,
    int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DMS(&Img, X, Y, Sample);
  if (!Addr)
    return 0;
  return __atomic_fetch_or(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.xor.2dms.i32` (roadmap L415): `OpAtomicXor`'s counterpart to
// `femeCpuImageAtomicXor2D` above, applied instead to a plain, non-arrayed
// multisampled 2D storage image -- \p Sample selects which of the image's
// per-texel samples this atomic addresses, via
// `femeRTAtomicTexelAddress2DMS`'s own per-sample addressing (mirroring
// `femeRTStoreTexel2DMS`'s own `Sample` operand on the ordinary-store
// side).
int32_t femeCpuImageAtomicXor2DMS(const FemeRTImageDescriptor *ImageHeap,
                          uint32_t ImageHeapCount, uint32_t ImageIndex,
                          int32_t X, int32_t Y, uint32_t Sample,
                          int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.xor.2dms.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicXor2DMS(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Sample,
    int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DMS(&Img, X, Y, Sample);
  if (!Addr)
    return 0;
  return __atomic_fetch_xor(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.smax.2dms.i32` (roadmap L415): `OpAtomicSMax`'s counterpart to
// `femeCpuImageAtomicSMax2D` above, applied instead to a plain, non-arrayed
// multisampled 2D storage image -- \p Sample selects which of the image's
// per-texel samples this atomic addresses, via
// `femeRTAtomicTexelAddress2DMS`'s own per-sample addressing (mirroring
// `femeRTStoreTexel2DMS`'s own `Sample` operand on the ordinary-store
// side).
int32_t femeCpuImageAtomicSMax2DMS(const FemeRTImageDescriptor *ImageHeap,
                          uint32_t ImageHeapCount, uint32_t ImageIndex,
                          int32_t X, int32_t Y, uint32_t Sample,
                          int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.smax.2dms.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicSMax2DMS(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Sample,
    int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DMS(&Img, X, Y, Sample);
  if (!Addr)
    return 0;
  return __atomic_fetch_max(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.smin.2dms.i32` (roadmap L415): `OpAtomicSMin`'s counterpart to
// `femeCpuImageAtomicSMin2D` above, applied instead to a plain, non-arrayed
// multisampled 2D storage image -- \p Sample selects which of the image's
// per-texel samples this atomic addresses, via
// `femeRTAtomicTexelAddress2DMS`'s own per-sample addressing (mirroring
// `femeRTStoreTexel2DMS`'s own `Sample` operand on the ordinary-store
// side).
int32_t femeCpuImageAtomicSMin2DMS(const FemeRTImageDescriptor *ImageHeap,
                          uint32_t ImageHeapCount, uint32_t ImageIndex,
                          int32_t X, int32_t Y, uint32_t Sample,
                          int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.smin.2dms.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicSMin2DMS(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Sample,
    int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DMS(&Img, X, Y, Sample);
  if (!Addr)
    return 0;
  return __atomic_fetch_min(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.umax.2dms.i32` (roadmap L415): `OpAtomicUMax`'s counterpart to
// `femeCpuImageAtomicUMax2D` above, applied instead to a plain, non-arrayed
// multisampled 2D storage image -- \p Sample selects which of the image's
// per-texel samples this atomic addresses, via
// `femeRTAtomicTexelAddress2DMS`'s own per-sample addressing (mirroring
// `femeRTStoreTexel2DMS`'s own `Sample` operand on the ordinary-store
// side).
int32_t femeCpuImageAtomicUMax2DMS(const FemeRTImageDescriptor *ImageHeap,
                          uint32_t ImageHeapCount, uint32_t ImageIndex,
                          int32_t X, int32_t Y, uint32_t Sample,
                          int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.umax.2dms.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicUMax2DMS(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Sample,
    int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DMS(&Img, X, Y, Sample);
  if (!Addr)
    return 0;
  uint32_t UValue = (uint32_t)Value;
  return (int32_t)__atomic_fetch_max((uint32_t *)Addr, UValue,
                                     __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.umin.2dms.i32` (roadmap L415): `OpAtomicUMin`'s counterpart to
// `femeCpuImageAtomicUMin2D` above, applied instead to a plain, non-arrayed
// multisampled 2D storage image -- \p Sample selects which of the image's
// per-texel samples this atomic addresses, via
// `femeRTAtomicTexelAddress2DMS`'s own per-sample addressing (mirroring
// `femeRTStoreTexel2DMS`'s own `Sample` operand on the ordinary-store
// side).
int32_t femeCpuImageAtomicUMin2DMS(const FemeRTImageDescriptor *ImageHeap,
                          uint32_t ImageHeapCount, uint32_t ImageIndex,
                          int32_t X, int32_t Y, uint32_t Sample,
                          int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.umin.2dms.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicUMin2DMS(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Sample,
    int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DMS(&Img, X, Y, Sample);
  if (!Addr)
    return 0;
  uint32_t UValue = (uint32_t)Value;
  return (int32_t)__atomic_fetch_min((uint32_t *)Addr, UValue,
                                     __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.exchange.2dms.i32` (roadmap L415): `OpAtomicExchange`'s counterpart to
// `femeCpuImageAtomicExchange2D` above, applied instead to a plain, non-arrayed
// multisampled 2D storage image -- \p Sample selects which of the image's
// per-texel samples this atomic addresses, via
// `femeRTAtomicTexelAddress2DMS`'s own per-sample addressing (mirroring
// `femeRTStoreTexel2DMS`'s own `Sample` operand on the ordinary-store
// side).
int32_t femeCpuImageAtomicExchange2DMS(const FemeRTImageDescriptor *ImageHeap,
                          uint32_t ImageHeapCount, uint32_t ImageIndex,
                          int32_t X, int32_t Y, uint32_t Sample,
                          int32_t Value, _Bool Mask) asm("feme.cpu.image.atomic.exchange.2dms.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicExchange2DMS(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Sample,
    int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DMS(&Img, X, Y, Sample);
  if (!Addr)
    return 0;
  return __atomic_exchange_n(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.compare_exchange.2dms.i32` (roadmap L415): `OpAtomicCompareExchange`'s counterpart to
// `femeCpuImageAtomicCompareExchange2D` above, applied instead to a plain,
// non-arrayed multisampled 2D storage image, mirroring
// `femeCpuImageAtomicAdd2DMS`'s own `Sample` operand.
int32_t femeCpuImageAtomicCompareExchange2DMS(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Sample,
    int32_t Comparator, int32_t Value,
    _Bool Mask) asm("feme.cpu.image.atomic.compare_exchange.2dms.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicCompareExchange2DMS(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Sample,
    int32_t Comparator, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DMS(&Img, X, Y, Sample);
  if (!Addr)
    return 0;
  int32_t Expected = Comparator;
  __atomic_compare_exchange_n(Addr, &Expected, Value, /*weak=*/0,
                              __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
  return Expected;
}

// `feme.cpu.image.atomic.add.2darrayms.i32` (roadmap L415): `OpAtomicAdd`'s counterpart to
// `femeCpuImageAtomicAdd2D` above, applied instead to an arrayed *and*
// multisampled 2D storage image -- combines `femeCpuImageAtomicAdd2DArray`'s
// own integer \p Layer operand and `femeCpuImageAtomicAdd2DMS`'s own
// integer \p Sample operand, via `femeRTAtomicTexelAddress2DArrayMS`'s own
// combined addressing (mirroring `femeRTStoreTexel2DArrayMS`'s own
// combined `Layer`/`Sample` operands on the ordinary-store side).
int32_t femeCpuImageAtomicAdd2DArrayMS(const FemeRTImageDescriptor *ImageHeap,
                               uint32_t ImageHeapCount, uint32_t ImageIndex,
                               int32_t X, int32_t Y, uint32_t Layer,
                               uint32_t Sample, int32_t Value,
                               _Bool Mask) asm("feme.cpu.image.atomic.add.2darrayms.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicAdd2DArrayMS(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Layer,
    uint32_t Sample, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DArrayMS(&Img, X, Y, Layer, Sample);
  if (!Addr)
    return 0;
  return __atomic_fetch_add(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.sub.2darrayms.i32` (roadmap L415): `OpAtomicSub`'s counterpart to
// `femeCpuImageAtomicSub2D` above, applied instead to an arrayed *and*
// multisampled 2D storage image -- combines `femeCpuImageAtomicSub2DArray`'s
// own integer \p Layer operand and `femeCpuImageAtomicSub2DMS`'s own
// integer \p Sample operand, via `femeRTAtomicTexelAddress2DArrayMS`'s own
// combined addressing (mirroring `femeRTStoreTexel2DArrayMS`'s own
// combined `Layer`/`Sample` operands on the ordinary-store side).
int32_t femeCpuImageAtomicSub2DArrayMS(const FemeRTImageDescriptor *ImageHeap,
                               uint32_t ImageHeapCount, uint32_t ImageIndex,
                               int32_t X, int32_t Y, uint32_t Layer,
                               uint32_t Sample, int32_t Value,
                               _Bool Mask) asm("feme.cpu.image.atomic.sub.2darrayms.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicSub2DArrayMS(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Layer,
    uint32_t Sample, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DArrayMS(&Img, X, Y, Layer, Sample);
  if (!Addr)
    return 0;
  return __atomic_fetch_sub(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.and.2darrayms.i32` (roadmap L415): `OpAtomicAnd`'s counterpart to
// `femeCpuImageAtomicAnd2D` above, applied instead to an arrayed *and*
// multisampled 2D storage image -- combines `femeCpuImageAtomicAnd2DArray`'s
// own integer \p Layer operand and `femeCpuImageAtomicAnd2DMS`'s own
// integer \p Sample operand, via `femeRTAtomicTexelAddress2DArrayMS`'s own
// combined addressing (mirroring `femeRTStoreTexel2DArrayMS`'s own
// combined `Layer`/`Sample` operands on the ordinary-store side).
int32_t femeCpuImageAtomicAnd2DArrayMS(const FemeRTImageDescriptor *ImageHeap,
                               uint32_t ImageHeapCount, uint32_t ImageIndex,
                               int32_t X, int32_t Y, uint32_t Layer,
                               uint32_t Sample, int32_t Value,
                               _Bool Mask) asm("feme.cpu.image.atomic.and.2darrayms.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicAnd2DArrayMS(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Layer,
    uint32_t Sample, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DArrayMS(&Img, X, Y, Layer, Sample);
  if (!Addr)
    return 0;
  return __atomic_fetch_and(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.or.2darrayms.i32` (roadmap L415): `OpAtomicOr`'s counterpart to
// `femeCpuImageAtomicOr2D` above, applied instead to an arrayed *and*
// multisampled 2D storage image -- combines `femeCpuImageAtomicOr2DArray`'s
// own integer \p Layer operand and `femeCpuImageAtomicOr2DMS`'s own
// integer \p Sample operand, via `femeRTAtomicTexelAddress2DArrayMS`'s own
// combined addressing (mirroring `femeRTStoreTexel2DArrayMS`'s own
// combined `Layer`/`Sample` operands on the ordinary-store side).
int32_t femeCpuImageAtomicOr2DArrayMS(const FemeRTImageDescriptor *ImageHeap,
                               uint32_t ImageHeapCount, uint32_t ImageIndex,
                               int32_t X, int32_t Y, uint32_t Layer,
                               uint32_t Sample, int32_t Value,
                               _Bool Mask) asm("feme.cpu.image.atomic.or.2darrayms.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicOr2DArrayMS(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Layer,
    uint32_t Sample, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DArrayMS(&Img, X, Y, Layer, Sample);
  if (!Addr)
    return 0;
  return __atomic_fetch_or(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.xor.2darrayms.i32` (roadmap L415): `OpAtomicXor`'s counterpart to
// `femeCpuImageAtomicXor2D` above, applied instead to an arrayed *and*
// multisampled 2D storage image -- combines `femeCpuImageAtomicXor2DArray`'s
// own integer \p Layer operand and `femeCpuImageAtomicXor2DMS`'s own
// integer \p Sample operand, via `femeRTAtomicTexelAddress2DArrayMS`'s own
// combined addressing (mirroring `femeRTStoreTexel2DArrayMS`'s own
// combined `Layer`/`Sample` operands on the ordinary-store side).
int32_t femeCpuImageAtomicXor2DArrayMS(const FemeRTImageDescriptor *ImageHeap,
                               uint32_t ImageHeapCount, uint32_t ImageIndex,
                               int32_t X, int32_t Y, uint32_t Layer,
                               uint32_t Sample, int32_t Value,
                               _Bool Mask) asm("feme.cpu.image.atomic.xor.2darrayms.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicXor2DArrayMS(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Layer,
    uint32_t Sample, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DArrayMS(&Img, X, Y, Layer, Sample);
  if (!Addr)
    return 0;
  return __atomic_fetch_xor(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.smax.2darrayms.i32` (roadmap L415): `OpAtomicSMax`'s counterpart to
// `femeCpuImageAtomicSMax2D` above, applied instead to an arrayed *and*
// multisampled 2D storage image -- combines `femeCpuImageAtomicSMax2DArray`'s
// own integer \p Layer operand and `femeCpuImageAtomicSMax2DMS`'s own
// integer \p Sample operand, via `femeRTAtomicTexelAddress2DArrayMS`'s own
// combined addressing (mirroring `femeRTStoreTexel2DArrayMS`'s own
// combined `Layer`/`Sample` operands on the ordinary-store side).
int32_t femeCpuImageAtomicSMax2DArrayMS(const FemeRTImageDescriptor *ImageHeap,
                               uint32_t ImageHeapCount, uint32_t ImageIndex,
                               int32_t X, int32_t Y, uint32_t Layer,
                               uint32_t Sample, int32_t Value,
                               _Bool Mask) asm("feme.cpu.image.atomic.smax.2darrayms.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicSMax2DArrayMS(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Layer,
    uint32_t Sample, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DArrayMS(&Img, X, Y, Layer, Sample);
  if (!Addr)
    return 0;
  return __atomic_fetch_max(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.smin.2darrayms.i32` (roadmap L415): `OpAtomicSMin`'s counterpart to
// `femeCpuImageAtomicSMin2D` above, applied instead to an arrayed *and*
// multisampled 2D storage image -- combines `femeCpuImageAtomicSMin2DArray`'s
// own integer \p Layer operand and `femeCpuImageAtomicSMin2DMS`'s own
// integer \p Sample operand, via `femeRTAtomicTexelAddress2DArrayMS`'s own
// combined addressing (mirroring `femeRTStoreTexel2DArrayMS`'s own
// combined `Layer`/`Sample` operands on the ordinary-store side).
int32_t femeCpuImageAtomicSMin2DArrayMS(const FemeRTImageDescriptor *ImageHeap,
                               uint32_t ImageHeapCount, uint32_t ImageIndex,
                               int32_t X, int32_t Y, uint32_t Layer,
                               uint32_t Sample, int32_t Value,
                               _Bool Mask) asm("feme.cpu.image.atomic.smin.2darrayms.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicSMin2DArrayMS(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Layer,
    uint32_t Sample, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DArrayMS(&Img, X, Y, Layer, Sample);
  if (!Addr)
    return 0;
  return __atomic_fetch_min(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.umax.2darrayms.i32` (roadmap L415): `OpAtomicUMax`'s counterpart to
// `femeCpuImageAtomicUMax2D` above, applied instead to an arrayed *and*
// multisampled 2D storage image -- combines `femeCpuImageAtomicUMax2DArray`'s
// own integer \p Layer operand and `femeCpuImageAtomicUMax2DMS`'s own
// integer \p Sample operand, via `femeRTAtomicTexelAddress2DArrayMS`'s own
// combined addressing (mirroring `femeRTStoreTexel2DArrayMS`'s own
// combined `Layer`/`Sample` operands on the ordinary-store side).
int32_t femeCpuImageAtomicUMax2DArrayMS(const FemeRTImageDescriptor *ImageHeap,
                               uint32_t ImageHeapCount, uint32_t ImageIndex,
                               int32_t X, int32_t Y, uint32_t Layer,
                               uint32_t Sample, int32_t Value,
                               _Bool Mask) asm("feme.cpu.image.atomic.umax.2darrayms.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicUMax2DArrayMS(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Layer,
    uint32_t Sample, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DArrayMS(&Img, X, Y, Layer, Sample);
  if (!Addr)
    return 0;
  uint32_t UValue = (uint32_t)Value;
  return (int32_t)__atomic_fetch_max((uint32_t *)Addr, UValue,
                                     __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.umin.2darrayms.i32` (roadmap L415): `OpAtomicUMin`'s counterpart to
// `femeCpuImageAtomicUMin2D` above, applied instead to an arrayed *and*
// multisampled 2D storage image -- combines `femeCpuImageAtomicUMin2DArray`'s
// own integer \p Layer operand and `femeCpuImageAtomicUMin2DMS`'s own
// integer \p Sample operand, via `femeRTAtomicTexelAddress2DArrayMS`'s own
// combined addressing (mirroring `femeRTStoreTexel2DArrayMS`'s own
// combined `Layer`/`Sample` operands on the ordinary-store side).
int32_t femeCpuImageAtomicUMin2DArrayMS(const FemeRTImageDescriptor *ImageHeap,
                               uint32_t ImageHeapCount, uint32_t ImageIndex,
                               int32_t X, int32_t Y, uint32_t Layer,
                               uint32_t Sample, int32_t Value,
                               _Bool Mask) asm("feme.cpu.image.atomic.umin.2darrayms.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicUMin2DArrayMS(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Layer,
    uint32_t Sample, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DArrayMS(&Img, X, Y, Layer, Sample);
  if (!Addr)
    return 0;
  uint32_t UValue = (uint32_t)Value;
  return (int32_t)__atomic_fetch_min((uint32_t *)Addr, UValue,
                                     __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.exchange.2darrayms.i32` (roadmap L415): `OpAtomicExchange`'s counterpart to
// `femeCpuImageAtomicExchange2D` above, applied instead to an arrayed *and*
// multisampled 2D storage image -- combines `femeCpuImageAtomicExchange2DArray`'s
// own integer \p Layer operand and `femeCpuImageAtomicExchange2DMS`'s own
// integer \p Sample operand, via `femeRTAtomicTexelAddress2DArrayMS`'s own
// combined addressing (mirroring `femeRTStoreTexel2DArrayMS`'s own
// combined `Layer`/`Sample` operands on the ordinary-store side).
int32_t femeCpuImageAtomicExchange2DArrayMS(const FemeRTImageDescriptor *ImageHeap,
                               uint32_t ImageHeapCount, uint32_t ImageIndex,
                               int32_t X, int32_t Y, uint32_t Layer,
                               uint32_t Sample, int32_t Value,
                               _Bool Mask) asm("feme.cpu.image.atomic.exchange.2darrayms.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicExchange2DArrayMS(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Layer,
    uint32_t Sample, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DArrayMS(&Img, X, Y, Layer, Sample);
  if (!Addr)
    return 0;
  return __atomic_exchange_n(Addr, Value, __ATOMIC_SEQ_CST);
}

// `feme.cpu.image.atomic.compare_exchange.2darrayms.i32` (roadmap L415): `OpAtomicCompareExchange`'s counterpart to
// `femeCpuImageAtomicCompareExchange2D` above, applied instead to an
// arrayed *and* multisampled 2D storage image, mirroring
// `femeCpuImageAtomicAdd2DArrayMS`'s own `Layer`/`Sample` operands.
int32_t femeCpuImageAtomicCompareExchange2DArrayMS(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Layer,
    uint32_t Sample, int32_t Comparator, int32_t Value,
    _Bool Mask) asm("feme.cpu.image.atomic.compare_exchange.2darrayms.i32");

__attribute__((always_inline)) int32_t femeCpuImageAtomicCompareExchange2DArrayMS(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Layer,
    uint32_t Sample, int32_t Comparator, int32_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int32_t *Addr = femeRTAtomicTexelAddress2DArrayMS(&Img, X, Y, Layer, Sample);
  if (!Addr)
    return 0;
  int32_t Expected = Comparator;
  __atomic_compare_exchange_n(Addr, &Expected, Value, /*weak=*/0,
                              __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
  return Expected;
}

// `feme.cpu.image.store.2darray.v4f32` (roadmap H19b): the arrayed
// counterpart of `feme.cpu.image.store.2d.v4f32` above, adding an integer
// `Layer` operand -- SPIR-V's `OpImageWrite` array-layer coordinate is
// always an integer, like `OpImageFetch`'s (see
// `femeCpuImageLoad2DArrayV4F32`'s own identical comment).
void femeCpuImageStore2DArrayV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer,
    FemeRTv4f32 Texel, _Bool Mask) asm("feme.cpu.image.store.2darray.v4f32");

__attribute__((always_inline)) void femeCpuImageStore2DArrayV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer,
    FemeRTv4f32 Texel, _Bool Mask) {
  if (!Mask || Layer < 0)
    return;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  femeRTStoreTexel2DArray(&Img, X, Y, (uint32_t)Layer, Texel);
}

// `feme.cpu.image.store.2darray.v4i32` (roadmap H19b): the integer-format
// counterpart of `feme.cpu.image.store.2darray.v4f32` above.
void femeCpuImageStore2DArrayV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer,
    FemeRTv4i32 Texel, _Bool Mask) asm("feme.cpu.image.store.2darray.v4i32");

__attribute__((always_inline)) void femeCpuImageStore2DArrayV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer,
    FemeRTv4i32 Texel, _Bool Mask) {
  if (!Mask || Layer < 0)
    return;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  femeRTStoreTexel2DArrayI32(&Img, X, Y, (uint32_t)Layer, Texel);
}

// `feme.cpu.image.store.2dms.v4f32` (roadmap H19g): the multisampled
// counterpart of `feme.cpu.image.store.2d.v4f32` above, adding an integer
// `Sample` operand -- SPIR-V's `OpImageWrite` sample-index coordinate is
// always an integer, like the array-layer coordinate
// `feme.cpu.image.store.2darray.v4f32` above takes.
void femeCpuImageStore2DMSV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Sample,
    FemeRTv4f32 Texel, _Bool Mask) asm("feme.cpu.image.store.2dms.v4f32");

__attribute__((always_inline)) void femeCpuImageStore2DMSV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Sample,
    FemeRTv4f32 Texel, _Bool Mask) {
  if (!Mask)
    return;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  femeRTStoreTexel2DMS(&Img, X, Y, Sample, Texel);
}

// `feme.cpu.image.store.2dms.v4i32` (roadmap H19g): the integer-format
// counterpart of `feme.cpu.image.store.2dms.v4f32` above.
void femeCpuImageStore2DMSV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Sample,
    FemeRTv4i32 Texel, _Bool Mask) asm("feme.cpu.image.store.2dms.v4i32");

__attribute__((always_inline)) void femeCpuImageStore2DMSV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, uint32_t Sample,
    FemeRTv4i32 Texel, _Bool Mask) {
  if (!Mask)
    return;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  femeRTStoreTexel2DMSI32(&Img, X, Y, Sample, Texel);
}

// `feme.cpu.image.store.2darrayms.v4f32` (roadmap H19m): the
// arrayed-*and*-multisampled counterpart of `feme.cpu.image.store.2d.v4f32`
// above, combining `feme.cpu.image.store.2darray.v4f32`'s own integer
// `Layer` operand and `feme.cpu.image.store.2dms.v4f32`'s own integer
// `Sample` operand -- a new, dedicated entry point rather than a widened
// `Store2DArray`/`Store2DMS`, since neither existing one had a spare
// operand slot for the other axis (see `ImageCalls.h`'s own
// `Store2DArrayMS` comment).
void femeCpuImageStore2DArrayMSV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer,
    uint32_t Sample, FemeRTv4f32 Texel,
    _Bool Mask) asm("feme.cpu.image.store.2darrayms.v4f32");

__attribute__((always_inline)) void femeCpuImageStore2DArrayMSV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer,
    uint32_t Sample, FemeRTv4f32 Texel, _Bool Mask) {
  if (!Mask || Layer < 0)
    return;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  femeRTStoreTexel2DArrayMS(&Img, X, Y, (uint32_t)Layer, Sample, Texel);
}

// `feme.cpu.image.store.2darrayms.v4i32` (roadmap H19m): the
// integer-format counterpart of `feme.cpu.image.store.2darrayms.v4f32`
// above.
void femeCpuImageStore2DArrayMSV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer,
    uint32_t Sample, FemeRTv4i32 Texel,
    _Bool Mask) asm("feme.cpu.image.store.2darrayms.v4i32");

__attribute__((always_inline)) void femeCpuImageStore2DArrayMSV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer,
    uint32_t Sample, FemeRTv4i32 Texel, _Bool Mask) {
  if (!Mask || Layer < 0)
    return;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  femeRTStoreTexel2DArrayMSI32(&Img, X, Y, (uint32_t)Layer, Sample, Texel);
}

// `feme.cpu.image.load.1d.v4f32` (roadmap H19c): the plain-1D counterpart
// of `feme.cpu.image.load.2d.v4f32` above, taking a single integer `X`
// texel coordinate instead of an `(X, Y)` pair -- see
// `femeRTFetchTexel1D`'s own comment for why `Y == 0` needs no new
// addressing math.
FemeRTv4f32
femeCpuImageLoad1DV4F32(const FemeRTImageDescriptor *ImageHeap,
                        uint32_t ImageHeapCount, uint32_t ImageIndex,
                        int32_t X, uint32_t Mip, uint32_t Sample,
                        _Bool Mask) asm("feme.cpu.image.load.1d.v4f32");

__attribute__((always_inline)) FemeRTv4f32 femeCpuImageLoad1DV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, uint32_t Mip, uint32_t Sample,
    _Bool Mask) {
  FemeRTv4f32 Zero = {0.0f, 0.0f, 0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  Zero = femeRTImageOOBValue(&Img);
  if (!Img.Data || Mip >= Img.MipLevels || Mip >= Img.MipLayoutCount ||
      Mip >= 32)
    return Zero;
  if (X < 0 || (uint32_t)X >= femeRTMipExtent(Img.Width, Mip))
    return Zero;
  static const float NoBorder[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  return femeRTFetchTexel1D(&Img, Mip, X, Sample, /*UseBorder=*/0, NoBorder,
                            femeRTImageLoadUsesSwizzle(&Img));
}

// `feme.cpu.image.load.1d.v4i32` (roadmap H19c): the integer-format
// counterpart of `feme.cpu.image.load.1d.v4f32` above.
FemeRTv4i32
femeCpuImageLoad1DV4I32(const FemeRTImageDescriptor *ImageHeap,
                        uint32_t ImageHeapCount, uint32_t ImageIndex,
                        int32_t X, uint32_t Mip,
                        _Bool Mask) asm("feme.cpu.image.load.1d.v4i32");

__attribute__((always_inline)) FemeRTv4i32 femeCpuImageLoad1DV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, uint32_t Mip, _Bool Mask) {
  FemeRTv4i32 Zero = {0, 0, 0, 0};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  Zero = femeRTImageOOBValueI32(&Img);
  if (!Img.Data || Mip >= Img.MipLevels || Mip >= Img.MipLayoutCount ||
      Mip >= 32)
    return Zero;
  if (X < 0 || (uint32_t)X >= femeRTMipExtent(Img.Width, Mip))
    return Zero;
  return femeRTFetchTexel1DI32(&Img, Mip, X, femeRTImageLoadUsesSwizzle(&Img));
}

// `feme.cpu.image.store.1d.v4f32` (roadmap H19c): writes one texel of a 1D
// storage image at integer coordinate `X`, mip level 0 (see
// `femeRTStoreTexel1D`'s own scope comment) -- Vulkan's `OpImageWrite`.
void femeCpuImageStore1DV4F32(const FemeRTImageDescriptor *ImageHeap,
                              uint32_t ImageHeapCount, uint32_t ImageIndex,
                              int32_t X, FemeRTv4f32 Texel,
                              _Bool Mask) asm("feme.cpu.image.store.1d.v4f32");

__attribute__((always_inline)) void femeCpuImageStore1DV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, FemeRTv4f32 Texel, _Bool Mask) {
  if (!Mask)
    return;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  femeRTStoreTexel1D(&Img, X, Texel);
}

// `feme.cpu.image.store.1d.v4i32` (roadmap H19c): the integer-format
// counterpart of `feme.cpu.image.store.1d.v4f32` above.
void femeCpuImageStore1DV4I32(const FemeRTImageDescriptor *ImageHeap,
                              uint32_t ImageHeapCount, uint32_t ImageIndex,
                              int32_t X, FemeRTv4i32 Texel,
                              _Bool Mask) asm("feme.cpu.image.store.1d.v4i32");

__attribute__((always_inline)) void femeCpuImageStore1DV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, FemeRTv4i32 Texel, _Bool Mask) {
  if (!Mask)
    return;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  femeRTStoreTexel1DI32(&Img, X, Texel);
}

// `feme.cpu.image.load.1darray.v4f32` (roadmap H19e): the arrayed-1D
// counterpart of `feme.cpu.image.load.1d.v4f32` above, adding an integer
// `Layer` operand -- mirroring exactly how `feme.cpu.image.load.2darray.
// v4f32` extends `feme.cpu.image.load.2d.v4f32`.
FemeRTv4f32 femeCpuImageLoad1DArrayV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Layer, uint32_t Mip,
    uint32_t Sample, _Bool Mask) asm("feme.cpu.image.load.1darray.v4f32");

__attribute__((always_inline)) FemeRTv4f32 femeCpuImageLoad1DArrayV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Layer, uint32_t Mip,
    uint32_t Sample, _Bool Mask) {
  FemeRTv4f32 Zero = {0.0f, 0.0f, 0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  Zero = femeRTImageOOBValue(&Img);
  if (!Img.Data || Mip >= Img.MipLevels || Mip >= Img.MipLayoutCount ||
      Mip >= 32)
    return Zero;
  if (X < 0 || Layer < 0 || (uint32_t)X >= femeRTMipExtent(Img.Width, Mip) ||
      (uint32_t)Layer >= Img.ArrayLayers)
    return Zero;
  static const float NoBorder[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  return femeRTFetchTexel1DArray(&Img, Mip, X, (uint32_t)Layer, Sample,
                                 /*UseBorder=*/0, NoBorder,
                                 femeRTImageLoadUsesSwizzle(&Img));
}

// `feme.cpu.image.load.1darray.v4i32` (roadmap H19e): the integer-format
// counterpart of `feme.cpu.image.load.1darray.v4f32` above.
FemeRTv4i32 femeCpuImageLoad1DArrayV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Layer, uint32_t Mip,
    _Bool Mask) asm("feme.cpu.image.load.1darray.v4i32");

__attribute__((always_inline)) FemeRTv4i32 femeCpuImageLoad1DArrayV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Layer, uint32_t Mip,
    _Bool Mask) {
  FemeRTv4i32 Zero = {0, 0, 0, 0};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  Zero = femeRTImageOOBValueI32(&Img);
  if (!Img.Data || Mip >= Img.MipLevels || Mip >= Img.MipLayoutCount ||
      Mip >= 32)
    return Zero;
  if (X < 0 || Layer < 0 || (uint32_t)X >= femeRTMipExtent(Img.Width, Mip) ||
      (uint32_t)Layer >= Img.ArrayLayers)
    return Zero;
  return femeRTFetchTexel1DArrayI32(&Img, Mip, X, (uint32_t)Layer,
                                    femeRTImageLoadUsesSwizzle(&Img));
}

// `feme.cpu.image.store.1darray.v4f32` (roadmap H19e): writes one texel of
// an arrayed 1D storage image at integer coordinate `X`, array layer
// `Layer`, mip level 0 -- Vulkan's `OpImageWrite`, mirroring
// `feme.cpu.image.store.2darray.v4f32`'s own shape.
void femeCpuImageStore1DArrayV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Layer, FemeRTv4f32 Texel,
    _Bool Mask) asm("feme.cpu.image.store.1darray.v4f32");

__attribute__((always_inline)) void femeCpuImageStore1DArrayV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Layer, FemeRTv4f32 Texel,
    _Bool Mask) {
  if (!Mask || Layer < 0)
    return;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  femeRTStoreTexel1DArray(&Img, X, (uint32_t)Layer, Texel);
}

// `feme.cpu.image.store.1darray.v4i32` (roadmap H19e): the integer-format
// counterpart of `feme.cpu.image.store.1darray.v4f32` above.
void femeCpuImageStore1DArrayV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Layer, FemeRTv4i32 Texel,
    _Bool Mask) asm("feme.cpu.image.store.1darray.v4i32");

__attribute__((always_inline)) void femeCpuImageStore1DArrayV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Layer, FemeRTv4i32 Texel,
    _Bool Mask) {
  if (!Mask || Layer < 0)
    return;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  femeRTStoreTexel1DArrayI32(&Img, X, (uint32_t)Layer, Texel);
}

// `feme.cpu.image.load.3d.v4f32` (roadmap H19c): the plain-3D counterpart
// of `feme.cpu.image.load.2d.v4f32` above, taking an `(X, Y, Z)` texel
// coordinate. Never arrayed -- SPIR-V disallows an arrayed `Dim::3D`
// image -- so, unlike `feme.cpu.image.load.2darray.v4f32`, there is no
// separate array-layer operand to carry.
FemeRTv4f32
femeCpuImageLoad3DV4F32(const FemeRTImageDescriptor *ImageHeap,
                        uint32_t ImageHeapCount, uint32_t ImageIndex,
                        int32_t X, int32_t Y, int32_t Z, uint32_t Mip,
                        uint32_t Sample,
                        _Bool Mask) asm("feme.cpu.image.load.3d.v4f32");

__attribute__((always_inline)) static FemeRTv4f32 femeCpuImageLoad3DV4F32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y,
    int32_t Z, uint32_t Mip, uint32_t Sample, _Bool Mask) {
  (void)Sample; // A real 3D image is never multisampled (Vulkan spec).
  FemeRTv4f32 Zero = {0.0f, 0.0f, 0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  Zero = femeRTImageOOBValue(&Img);
  // Stock checks an out-of-range load at index 0.
  femeRTAccumulateResidency(&Img, Mip, 0, X, Y,
                            Z < 0 ? Z : Z + (int32_t)Img.FirstDepthSlice);
  if (!Img.Data || Mip >= Img.MipLevels || Mip >= Img.MipLayoutCount ||
      Mip >= 32)
    return Zero;
  if (X < 0 || Y < 0 || Z < 0 ||
      (uint32_t)X >= femeRTMipExtent(Img.Width, Mip) ||
      (uint32_t)Y >= femeRTMipExtent(Img.Height, Mip) ||
      (uint32_t)Z >= femeRTMipExtent(Img.Depth, Mip))
    return Zero;
  static const float NoBorder[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  return femeRTFetchTexel3D(&Img, Mip, X, Y, Z, /*UseBorder=*/0, NoBorder,
                            femeRTImageLoadUsesSwizzle(&Img));
}

__attribute__((always_inline)) FemeRTv4f32 femeCpuImageLoad3DV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, uint32_t Mip,
    uint32_t Sample, _Bool Mask) {
  return femeCpuImageLoad3DV4F32Impl(0, ImageHeap, ImageHeapCount, ImageIndex,
                                     X, Y, Z, Mip, Sample, Mask);
}

uint32_t femeCpuImageLoad3DV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, uint32_t Mip,
    uint32_t Sample, _Bool Mask) asm("feme.cpu.image.load.3d.v4f32.status");

__attribute__((always_inline)) uint32_t femeCpuImageLoad3DV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, uint32_t Mip,
    uint32_t Sample, _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageLoad3DV4F32Impl(&Ctx, ImageHeap, ImageHeapCount, ImageIndex,
                                    X, Y, Z, Mip, Sample, Mask);
  return Ctx.Status;
}

// `feme.cpu.image.load.3d.v4i32` (roadmap H19c): the integer-format
// counterpart of `feme.cpu.image.load.3d.v4f32` above.
FemeRTv4i32
femeCpuImageLoad3DV4I32(const FemeRTImageDescriptor *ImageHeap,
                        uint32_t ImageHeapCount, uint32_t ImageIndex,
                        int32_t X, int32_t Y, int32_t Z, uint32_t Mip,
                        _Bool Mask) asm("feme.cpu.image.load.3d.v4i32");

__attribute__((always_inline)) static FemeRTv4i32 femeCpuImageLoad3DV4I32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X, int32_t Y,
    int32_t Z, uint32_t Mip, _Bool Mask) {
  FemeRTv4i32 Zero = {0, 0, 0, 0};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  Zero = femeRTImageOOBValueI32(&Img);
  // Stock checks an out-of-range load at index 0.
  femeRTAccumulateResidency(&Img, Mip, 0, X, Y,
                            Z < 0 ? Z : Z + (int32_t)Img.FirstDepthSlice);
  if (!Img.Data || Mip >= Img.MipLevels || Mip >= Img.MipLayoutCount ||
      Mip >= 32)
    return Zero;
  if (X < 0 || Y < 0 || Z < 0 ||
      (uint32_t)X >= femeRTMipExtent(Img.Width, Mip) ||
      (uint32_t)Y >= femeRTMipExtent(Img.Height, Mip) ||
      (uint32_t)Z >= femeRTMipExtent(Img.Depth, Mip))
    return Zero;
  return femeRTFetchTexel3DI32(&Img, Mip, X, Y, Z,
                               femeRTImageLoadUsesSwizzle(&Img));
}

__attribute__((always_inline)) FemeRTv4i32
femeCpuImageLoad3DV4I32(const FemeRTImageDescriptor *ImageHeap,
                        uint32_t ImageHeapCount, uint32_t ImageIndex, int32_t X,
                        int32_t Y, int32_t Z, uint32_t Mip, _Bool Mask) {
  return femeCpuImageLoad3DV4I32Impl(0, ImageHeap, ImageHeapCount, ImageIndex,
                                     X, Y, Z, Mip, Mask);
}

uint32_t femeCpuImageLoad3DV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, uint32_t Mip,
    _Bool Mask) asm("feme.cpu.image.load.3d.v4i32.status");

__attribute__((always_inline)) uint32_t femeCpuImageLoad3DV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, uint32_t Mip,
    _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageLoad3DV4I32Impl(&Ctx, ImageHeap, ImageHeapCount, ImageIndex,
                                    X, Y, Z, Mip, Mask);
  return Ctx.Status;
}

// `feme.cpu.image.store.3d.v4f32` (roadmap H19c): writes one texel of a 3D
// storage image at integer coordinates `(X, Y, Z)`, mip level 0 (see
// `femeRTStoreTexel3D`'s own scope comment) -- Vulkan's `OpImageWrite`.
void femeCpuImageStore3DV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, FemeRTv4f32 Texel,
    _Bool Mask) asm("feme.cpu.image.store.3d.v4f32");

__attribute__((always_inline)) void femeCpuImageStore3DV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, FemeRTv4f32 Texel,
    _Bool Mask) {
  if (!Mask)
    return;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  femeRTStoreTexel3D(&Img, X, Y, Z, Texel);
}

// `feme.cpu.image.store.3d.v4i32` (roadmap H19c): the integer-format
// counterpart of `feme.cpu.image.store.3d.v4f32` above.
void femeCpuImageStore3DV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, FemeRTv4i32 Texel,
    _Bool Mask) asm("feme.cpu.image.store.3d.v4i32");

__attribute__((always_inline)) void femeCpuImageStore3DV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, FemeRTv4i32 Texel,
    _Bool Mask) {
  if (!Mask)
    return;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  femeRTStoreTexel3DI32(&Img, X, Y, Z, Texel);
}

// Rounds `Value` to the nearest integer (per the Vulkan spec's "array
// layer... rounded to the nearest integer" rule for a sampled array
// layer) and clamps it to `[0, Count - 1]`, the same way an out-of-range
// mip level or address-mode axis already clamps rather than reading zero.
// `Count == 0` (a malformed or as-yet-uninitialized image descriptor)
// returns 0 to avoid an unsigned underflow computing `Count - 1`.
__attribute__((always_inline)) static uint32_t
femeRTRoundClampLayer(uint32_t Count, float Value) {
  if (Count == 0)
    return 0;
  float Rounded = __builtin_floorf(Value + 0.5f);
  if (Rounded < 0.0f)
    return 0;
  uint32_t Layer = (uint32_t)Rounded;
  return Layer >= Count ? Count - 1 : Layer;
}

// `feme.cpu.image.gathercmp.array2d.v4f32` (roadmap H124q): the
// `Array2D` counterpart of `femeCpuImageGatherCmp2DV4F32` above --
// identical fixed bilinear footprint/result ordering/mip-level-0-only
// restriction, except `ArrayLayer` (SPIR-V's own arrayed-gather
// coordinate, a float rounded to nearest and clamped to a valid layer by
// `femeRTRoundClampLayer`, mirroring `femeCpuImageSample2DArrayV4F32`'s
// own precedent) is threaded into each `femeRTFetchTexel2D` call's own
// `Layer` argument in place of a hard-coded `0`.
FemeRTv4f32 femeCpuImageGatherCmpArray2DV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, float Dref, int32_t OffsetX, int32_t OffsetY,
    _Bool Mask) asm("feme.cpu.image.gathercmp.array2d.v4f32");

__attribute__((always_inline)) static FemeRTv4f32
femeCpuImageGatherCmpArray2DV4F32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float U, float V, float ArrayLayer, float Dref, int32_t OffsetX,
    int32_t OffsetY, _Bool Mask) {
  FemeRTv4f32 Zero = {0.0f, 0.0f, 0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  _Bool IsFixedPointDepth = femeRTIsFixedPointDepthFormat(Img.Format);
  uint32_t Layer = femeRTRoundClampLayer(Img.ArrayLayers, ArrayLayer);
  FemeRTBilinearSupport S = femeRTComputeBilinearSupport(
      &Img, U, V, &Samp, /*Level=*/0, OffsetX, OffsetY);
  FemeRTv4f32 T00 = femeRTFetchTexel2D(&Img, /*Level=*/0, Layer, S.X0, S.Y0,
                                       /*Sample=*/0, S.BorderX0 || S.BorderY0,
                                       Samp.BorderColor, /*ApplySwizzle=*/0);
  femeRTResidencyTap(&Img, femeRTResidencyWeight(S.Wx));
  FemeRTv4f32 T10 = femeRTFetchTexel2D(&Img, /*Level=*/0, Layer, S.X1, S.Y0,
                                       /*Sample=*/0, S.BorderX1 || S.BorderY0,
                                       Samp.BorderColor, /*ApplySwizzle=*/0);
  femeRTResidencyTap(&Img, femeRTResidencyWeight(S.Wy));
  FemeRTv4f32 T01 = femeRTFetchTexel2D(&Img, /*Level=*/0, Layer, S.X0, S.Y1,
                                       /*Sample=*/0, S.BorderX0 || S.BorderY1,
                                       Samp.BorderColor, /*ApplySwizzle=*/0);
  femeRTResidencyTap(&Img, femeRTResidencyWeight(S.Wx) &&
                               femeRTResidencyWeight(S.Wy));
  FemeRTv4f32 T11 = femeRTFetchTexel2D(&Img, /*Level=*/0, Layer, S.X1, S.Y1,
                                       /*Sample=*/0, S.BorderX1 || S.BorderY1,
                                       Samp.BorderColor, /*ApplySwizzle=*/0);
  femeRTResidencyTap(&Img, 1);
  FemeRTv4f32 Result;
  Result[0] =
      femeRTApplyCompare(Samp.CompareFunc, Dref, T01[0], IsFixedPointDepth);
  Result[1] =
      femeRTApplyCompare(Samp.CompareFunc, Dref, T11[0], IsFixedPointDepth);
  Result[2] =
      femeRTApplyCompare(Samp.CompareFunc, Dref, T10[0], IsFixedPointDepth);
  Result[3] =
      femeRTApplyCompare(Samp.CompareFunc, Dref, T00[0], IsFixedPointDepth);
  return Result;
}

__attribute__((always_inline)) FemeRTv4f32 femeCpuImageGatherCmpArray2DV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, float Dref, int32_t OffsetX, int32_t OffsetY,
    _Bool Mask) {
  return femeCpuImageGatherCmpArray2DV4F32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, U, V, ArrayLayer, Dref, OffsetX, OffsetY, Mask);
}

uint32_t femeCpuImageGatherCmpArray2DV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, float Dref, int32_t OffsetX, int32_t OffsetY,
    _Bool Mask) asm("feme.cpu.image.gathercmp.array2d.v4f32.status");

__attribute__((always_inline)) uint32_t femeCpuImageGatherCmpArray2DV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, float Dref, int32_t OffsetX, int32_t OffsetY,
    _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageGatherCmpArray2DV4F32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, U, V, ArrayLayer, Dref, OffsetX, OffsetY, Mask);
  return Ctx.Status;
}

// `feme.cpu.image.gathercmp.array2d.offsets.v4f32` (roadmap L202(a)):
// the `Array2D` counterpart of `femeCpuImageGatherCmp2DOffsetsV4F32`
// above, adding `ArrayLayer` the same way
// `femeCpuImageGatherArray2DOffsetsV4F32` does to
// `femeCpuImageGather2DOffsetsV4F32`.
FemeRTv4f32 femeCpuImageGatherCmpArray2DOffsetsV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, float Dref, int32_t OffsetX0, int32_t OffsetY0,
    int32_t OffsetX1, int32_t OffsetY1, int32_t OffsetX2, int32_t OffsetY2,
    int32_t OffsetX3, int32_t OffsetY3,
    _Bool Mask) asm("feme.cpu.image.gathercmp.array2d.offsets.v4f32");

__attribute__((always_inline)) static FemeRTv4f32
femeCpuImageGatherCmpArray2DOffsetsV4F32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float U, float V, float ArrayLayer, float Dref, int32_t OffsetX0,
    int32_t OffsetY0, int32_t OffsetX1, int32_t OffsetY1, int32_t OffsetX2,
    int32_t OffsetY2, int32_t OffsetX3, int32_t OffsetY3, _Bool Mask) {
  FemeRTv4f32 Zero = {0.0f, 0.0f, 0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  _Bool IsFixedPointDepth = femeRTIsFixedPointDepthFormat(Img.Format);
  uint32_t Layer = femeRTRoundClampLayer(Img.ArrayLayers, ArrayLayer);
  FemeRTGatherOffsetsSupport S = femeRTComputeGatherOffsetsSupport(
      &Img, U, V, &Samp, /*Level=*/0, OffsetX0, OffsetY0, OffsetX1, OffsetY1,
      OffsetX2, OffsetY2, OffsetX3, OffsetY3);
  FemeRTv4f32 Result;
  for (int I = 0; I != 4; ++I) {
    FemeRTv4f32 T =
        femeRTFetchTexel2D(&Img, /*Level=*/0, Layer, S.X[I], S.Y[I],
                          /*Sample=*/0, S.Border[I], Samp.BorderColor,
                          /*ApplySwizzle=*/0);
    Result[I] = femeRTApplyCompare(Samp.CompareFunc, Dref, T[0], IsFixedPointDepth);
  }
  return Result;
}

__attribute__((always_inline)) FemeRTv4f32
femeCpuImageGatherCmpArray2DOffsetsV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, float Dref, int32_t OffsetX0, int32_t OffsetY0,
    int32_t OffsetX1, int32_t OffsetY1, int32_t OffsetX2, int32_t OffsetY2,
    int32_t OffsetX3, int32_t OffsetY3, _Bool Mask) {
  return femeCpuImageGatherCmpArray2DOffsetsV4F32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, U, V, ArrayLayer, Dref, OffsetX0, OffsetY0, OffsetX1,
      OffsetY1, OffsetX2, OffsetY2, OffsetX3, OffsetY3, Mask);
}

uint32_t femeCpuImageGatherCmpArray2DOffsetsV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, float Dref, int32_t OffsetX0, int32_t OffsetY0,
    int32_t OffsetX1, int32_t OffsetY1, int32_t OffsetX2, int32_t OffsetY2,
    int32_t OffsetX3, int32_t OffsetY3,
    _Bool Mask) asm("feme.cpu.image.gathercmp.array2d.offsets.v4f32.status");

__attribute__((always_inline)) uint32_t
femeCpuImageGatherCmpArray2DOffsetsV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, float Dref, int32_t OffsetX0, int32_t OffsetY0,
    int32_t OffsetX1, int32_t OffsetY1, int32_t OffsetX2, int32_t OffsetY2,
    int32_t OffsetX3, int32_t OffsetY3, _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageGatherCmpArray2DOffsetsV4F32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, U, V, ArrayLayer, Dref, OffsetX0, OffsetY0,
      OffsetX1, OffsetY1, OffsetX2, OffsetY2, OffsetX3, OffsetY3, Mask);
  return Ctx.Status;
}

// `feme.cpu.image.gather.array2d.v4f32` (roadmap H124q): the `Array2D`
// counterpart of `femeCpuImageGather2DV4F32` above, adding `ArrayLayer`
// the same way `femeCpuImageGatherCmpArray2DV4F32` does to
// `femeCpuImageGatherCmp2DV4F32`.
FemeRTv4f32 femeCpuImageGatherArray2DV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, int32_t Component, int32_t OffsetX, int32_t OffsetY,
    _Bool Mask) asm("feme.cpu.image.gather.array2d.v4f32");

__attribute__((always_inline)) static FemeRTv4f32
femeCpuImageGatherArray2DV4F32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float U, float V, float ArrayLayer, int32_t Component, int32_t OffsetX,
    int32_t OffsetY, _Bool Mask) {
  FemeRTv4f32 Zero = {0.0f, 0.0f, 0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  uint32_t Chan = (uint32_t)Component > 3u ? 3u : (uint32_t)Component;
  uint32_t Layer = femeRTRoundClampLayer(Img.ArrayLayers, ArrayLayer);
  FemeRTBilinearSupport S = femeRTComputeBilinearSupport(
      &Img, U, V, &Samp, /*Level=*/0, OffsetX, OffsetY);
  // Roadmap L125(g): see femeCpuImageGather2DV4F32's own comment above --
  // each gathered neighbor is swizzled before `Chan` selects from it.
  FemeRTv4f32 T00 = femeRTFetchTexel2D(&Img, /*Level=*/0, Layer, S.X0, S.Y0,
                                       /*Sample=*/0, S.BorderX0 || S.BorderY0,
                                       Samp.BorderColor, /*ApplySwizzle=*/1);
  femeRTResidencyTap(&Img, femeRTResidencyWeight(S.Wx));
  FemeRTv4f32 T10 = femeRTFetchTexel2D(&Img, /*Level=*/0, Layer, S.X1, S.Y0,
                                       /*Sample=*/0, S.BorderX1 || S.BorderY0,
                                       Samp.BorderColor, /*ApplySwizzle=*/1);
  femeRTResidencyTap(&Img, femeRTResidencyWeight(S.Wy));
  FemeRTv4f32 T01 = femeRTFetchTexel2D(&Img, /*Level=*/0, Layer, S.X0, S.Y1,
                                       /*Sample=*/0, S.BorderX0 || S.BorderY1,
                                       Samp.BorderColor, /*ApplySwizzle=*/1);
  femeRTResidencyTap(&Img, femeRTResidencyWeight(S.Wx) &&
                               femeRTResidencyWeight(S.Wy));
  FemeRTv4f32 T11 = femeRTFetchTexel2D(&Img, /*Level=*/0, Layer, S.X1, S.Y1,
                                       /*Sample=*/0, S.BorderX1 || S.BorderY1,
                                       Samp.BorderColor, /*ApplySwizzle=*/1);
  femeRTResidencyTap(&Img, 1);
  FemeRTv4f32 Result;
  Result[0] = T01[Chan];
  Result[1] = T11[Chan];
  Result[2] = T10[Chan];
  Result[3] = T00[Chan];
  return Result;
}

__attribute__((always_inline)) FemeRTv4f32 femeCpuImageGatherArray2DV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, int32_t Component, int32_t OffsetX, int32_t OffsetY,
    _Bool Mask) {
  return femeCpuImageGatherArray2DV4F32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, U, V, ArrayLayer, Component, OffsetX, OffsetY, Mask);
}

uint32_t femeCpuImageGatherArray2DV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, int32_t Component, int32_t OffsetX, int32_t OffsetY,
    _Bool Mask) asm("feme.cpu.image.gather.array2d.v4f32.status");

__attribute__((always_inline)) uint32_t femeCpuImageGatherArray2DV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, int32_t Component, int32_t OffsetX, int32_t OffsetY,
    _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageGatherArray2DV4F32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, U, V, ArrayLayer, Component, OffsetX, OffsetY,
      Mask);
  return Ctx.Status;
}

// `feme.cpu.image.gather.array2d.offsets.v4f32` (roadmap L125(n)): the
// `ConstOffsets`-plural counterpart of `femeCpuImageGatherArray2DV4F32`
// above, mirroring `femeCpuImageGather2DOffsetsV4F32`'s own relationship
// to `femeCpuImageGather2DV4F32` (adds `ArrayLayer` the same way).
FemeRTv4f32 femeCpuImageGatherArray2DOffsetsV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, int32_t Component, int32_t OffsetX0, int32_t OffsetY0,
    int32_t OffsetX1, int32_t OffsetY1, int32_t OffsetX2, int32_t OffsetY2,
    int32_t OffsetX3, int32_t OffsetY3,
    _Bool Mask) asm("feme.cpu.image.gather.array2d.offsets.v4f32");

__attribute__((always_inline)) static FemeRTv4f32
femeCpuImageGatherArray2DOffsetsV4F32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float U, float V, float ArrayLayer, int32_t Component, int32_t OffsetX0,
    int32_t OffsetY0, int32_t OffsetX1, int32_t OffsetY1, int32_t OffsetX2,
    int32_t OffsetY2, int32_t OffsetX3, int32_t OffsetY3, _Bool Mask) {
  FemeRTv4f32 Zero = {0.0f, 0.0f, 0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  uint32_t Chan = (uint32_t)Component > 3u ? 3u : (uint32_t)Component;
  uint32_t Layer = femeRTRoundClampLayer(Img.ArrayLayers, ArrayLayer);
  FemeRTGatherOffsetsSupport S = femeRTComputeGatherOffsetsSupport(
      &Img, U, V, &Samp, /*Level=*/0, OffsetX0, OffsetY0, OffsetX1, OffsetY1,
      OffsetX2, OffsetY2, OffsetX3, OffsetY3);
  FemeRTv4f32 Result;
  for (int I = 0; I != 4; ++I) {
    FemeRTv4f32 T =
        femeRTFetchTexel2D(&Img, /*Level=*/0, Layer, S.X[I], S.Y[I],
                          /*Sample=*/0, S.Border[I], Samp.BorderColor,
                          /*ApplySwizzle=*/1);
    Result[I] = T[Chan];
  }
  return Result;
}

__attribute__((always_inline)) FemeRTv4f32
femeCpuImageGatherArray2DOffsetsV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, int32_t Component, int32_t OffsetX0, int32_t OffsetY0,
    int32_t OffsetX1, int32_t OffsetY1, int32_t OffsetX2, int32_t OffsetY2,
    int32_t OffsetX3, int32_t OffsetY3, _Bool Mask) {
  return femeCpuImageGatherArray2DOffsetsV4F32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, U, V, ArrayLayer, Component, OffsetX0, OffsetY0, OffsetX1,
      OffsetY1, OffsetX2, OffsetY2, OffsetX3, OffsetY3, Mask);
}

uint32_t femeCpuImageGatherArray2DOffsetsV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, int32_t Component, int32_t OffsetX0, int32_t OffsetY0,
    int32_t OffsetX1, int32_t OffsetY1, int32_t OffsetX2, int32_t OffsetY2,
    int32_t OffsetX3, int32_t OffsetY3,
    _Bool Mask) asm("feme.cpu.image.gather.array2d.offsets.v4f32.status");

__attribute__((always_inline)) uint32_t
femeCpuImageGatherArray2DOffsetsV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, int32_t Component, int32_t OffsetX0, int32_t OffsetY0,
    int32_t OffsetX1, int32_t OffsetY1, int32_t OffsetX2, int32_t OffsetY2,
    int32_t OffsetX3, int32_t OffsetY3, _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageGatherArray2DOffsetsV4F32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, U, V, ArrayLayer, Component, OffsetX0, OffsetY0,
      OffsetX1, OffsetY1, OffsetX2, OffsetY2, OffsetX3, OffsetY3, Mask);
  return Ctx.Status;
}

// `feme.cpu.image.gather.array2d.v4i32` (roadmap L125(k)): the
// integer-channel counterpart of `femeCpuImageGatherArray2DV4F32` above,
// adding `ArrayLayer` the same way `femeCpuImageGather2DV4I32` mirrors
// `femeCpuImageGather2DV4F32`.
FemeRTv4i32 femeCpuImageGatherArray2DV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, int32_t Component, int32_t OffsetX, int32_t OffsetY,
    _Bool Mask) asm("feme.cpu.image.gather.array2d.v4i32");

__attribute__((always_inline)) static FemeRTv4i32
femeCpuImageGatherArray2DV4I32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float U, float V, float ArrayLayer, int32_t Component, int32_t OffsetX,
    int32_t OffsetY, _Bool Mask) {
  FemeRTv4i32 Zero = {0, 0, 0, 0};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  uint32_t Chan = (uint32_t)Component > 3u ? 3u : (uint32_t)Component;
  uint32_t Layer = femeRTRoundClampLayer(Img.ArrayLayers, ArrayLayer);
  FemeRTBilinearSupport S = femeRTComputeBilinearSupport(
      &Img, U, V, &Samp, /*Level=*/0, OffsetX, OffsetY);
  // Roadmap L125(q)/L125(v): see `femeCpuImageGather2DV4I32`'s own
  // identical fix above -- the integer border default must be swizzled,
  // and now comes from `Samp`'s own real border color, not a fixed
  // `{0, 0, 0, 1}` literal.
  FemeRTv4i32 IntBorder = femeRTApplyImageSwizzleI32(
      femeRTSamplerBorderI32(&Samp, Img.Format), Img.Swizzle);
  FemeRTv4i32 T00 =
      (S.BorderX0 || S.BorderY0)
          ? femeRTResidentBorderI32(&Img, /*Level=*/0, Layer, S.X0, S.Y0,
                                    IntBorder)
          : femeRTFetchTexel2DI32(&Img, /*Level=*/0, Layer, S.X0, S.Y0,
                                  /*Sample=*/0, /*ApplySwizzle=*/1);
  femeRTResidencyTap(&Img, femeRTResidencyWeight(S.Wx));
  FemeRTv4i32 T10 =
      (S.BorderX1 || S.BorderY0)
          ? femeRTResidentBorderI32(&Img, /*Level=*/0, Layer, S.X1, S.Y0,
                                    IntBorder)
          : femeRTFetchTexel2DI32(&Img, /*Level=*/0, Layer, S.X1, S.Y0,
                                  /*Sample=*/0, /*ApplySwizzle=*/1);
  femeRTResidencyTap(&Img, femeRTResidencyWeight(S.Wy));
  FemeRTv4i32 T01 =
      (S.BorderX0 || S.BorderY1)
          ? femeRTResidentBorderI32(&Img, /*Level=*/0, Layer, S.X0, S.Y1,
                                    IntBorder)
          : femeRTFetchTexel2DI32(&Img, /*Level=*/0, Layer, S.X0, S.Y1,
                                  /*Sample=*/0, /*ApplySwizzle=*/1);
  femeRTResidencyTap(&Img, femeRTResidencyWeight(S.Wx) &&
                               femeRTResidencyWeight(S.Wy));
  FemeRTv4i32 T11 =
      (S.BorderX1 || S.BorderY1)
          ? femeRTResidentBorderI32(&Img, /*Level=*/0, Layer, S.X1, S.Y1,
                                    IntBorder)
          : femeRTFetchTexel2DI32(&Img, /*Level=*/0, Layer, S.X1, S.Y1,
                                  /*Sample=*/0, /*ApplySwizzle=*/1);
  femeRTResidencyTap(&Img, 1);
  FemeRTv4i32 Result;
  Result[0] = T01[Chan];
  Result[1] = T11[Chan];
  Result[2] = T10[Chan];
  Result[3] = T00[Chan];
  return Result;
}

__attribute__((always_inline)) FemeRTv4i32 femeCpuImageGatherArray2DV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, int32_t Component, int32_t OffsetX, int32_t OffsetY,
    _Bool Mask) {
  return femeCpuImageGatherArray2DV4I32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, U, V, ArrayLayer, Component, OffsetX, OffsetY, Mask);
}

uint32_t femeCpuImageGatherArray2DV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, int32_t Component, int32_t OffsetX, int32_t OffsetY,
    _Bool Mask) asm("feme.cpu.image.gather.array2d.v4i32.status");

__attribute__((always_inline)) uint32_t femeCpuImageGatherArray2DV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, int32_t Component, int32_t OffsetX, int32_t OffsetY,
    _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageGatherArray2DV4I32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, U, V, ArrayLayer, Component, OffsetX, OffsetY,
      Mask);
  return Ctx.Status;
}

// `feme.cpu.image.gather.array2d.offsets.v4i32` (roadmap L125(n)): the
// `ConstOffsets`-plural counterpart of `femeCpuImageGatherArray2DV4I32`
// above, mirroring `femeCpuImageGather2DOffsetsV4I32`'s own relationship
// to `femeCpuImageGather2DV4I32` (adds `ArrayLayer` the same way).
FemeRTv4i32 femeCpuImageGatherArray2DOffsetsV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, int32_t Component, int32_t OffsetX0, int32_t OffsetY0,
    int32_t OffsetX1, int32_t OffsetY1, int32_t OffsetX2, int32_t OffsetY2,
    int32_t OffsetX3, int32_t OffsetY3,
    _Bool Mask) asm("feme.cpu.image.gather.array2d.offsets.v4i32");

__attribute__((always_inline)) static FemeRTv4i32
femeCpuImageGatherArray2DOffsetsV4I32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float U, float V, float ArrayLayer, int32_t Component, int32_t OffsetX0,
    int32_t OffsetY0, int32_t OffsetX1, int32_t OffsetY1, int32_t OffsetX2,
    int32_t OffsetY2, int32_t OffsetX3, int32_t OffsetY3, _Bool Mask) {
  FemeRTv4i32 Zero = {0, 0, 0, 0};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  uint32_t Chan = (uint32_t)Component > 3u ? 3u : (uint32_t)Component;
  uint32_t Layer = femeRTRoundClampLayer(Img.ArrayLayers, ArrayLayer);
  FemeRTGatherOffsetsSupport S = femeRTComputeGatherOffsetsSupport(
      &Img, U, V, &Samp, /*Level=*/0, OffsetX0, OffsetY0, OffsetX1, OffsetY1,
      OffsetX2, OffsetY2, OffsetX3, OffsetY3);
  FemeRTv4i32 IntBorder = femeRTApplyImageSwizzleI32(
      femeRTSamplerBorderI32(&Samp, Img.Format), Img.Swizzle);
  FemeRTv4i32 Result;
  for (int I = 0; I != 4; ++I) {
    FemeRTv4i32 T = S.Border[I]
                        ? femeRTResidentBorderI32(&Img, /*Level=*/0, Layer,
                                                  S.X[I], S.Y[I], IntBorder)
                        : femeRTFetchTexel2DI32(&Img, /*Level=*/0, Layer,
                                                S.X[I], S.Y[I], /*Sample=*/0,
                                                /*ApplySwizzle=*/1);
    Result[I] = T[Chan];
  }
  return Result;
}

__attribute__((always_inline)) FemeRTv4i32
femeCpuImageGatherArray2DOffsetsV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, int32_t Component, int32_t OffsetX0, int32_t OffsetY0,
    int32_t OffsetX1, int32_t OffsetY1, int32_t OffsetX2, int32_t OffsetY2,
    int32_t OffsetX3, int32_t OffsetY3, _Bool Mask) {
  return femeCpuImageGatherArray2DOffsetsV4I32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, U, V, ArrayLayer, Component, OffsetX0, OffsetY0, OffsetX1,
      OffsetY1, OffsetX2, OffsetY2, OffsetX3, OffsetY3, Mask);
}

uint32_t femeCpuImageGatherArray2DOffsetsV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, int32_t Component, int32_t OffsetX0, int32_t OffsetY0,
    int32_t OffsetX1, int32_t OffsetY1, int32_t OffsetX2, int32_t OffsetY2,
    int32_t OffsetX3, int32_t OffsetY3,
    _Bool Mask) asm("feme.cpu.image.gather.array2d.offsets.v4i32.status");

__attribute__((always_inline)) uint32_t
femeCpuImageGatherArray2DOffsetsV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, int32_t Component, int32_t OffsetX0, int32_t OffsetY0,
    int32_t OffsetX1, int32_t OffsetY1, int32_t OffsetX2, int32_t OffsetY2,
    int32_t OffsetX3, int32_t OffsetY3, _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageGatherArray2DOffsetsV4I32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, U, V, ArrayLayer, Component, OffsetX0, OffsetY0,
      OffsetX1, OffsetY1, OffsetX2, OffsetY2, OffsetX3, OffsetY3, Mask);
  return Ctx.Status;
}

// `feme.cpu.image.sample.2darray.v4f32` (roadmap H7b-a): the
// `Texture2DArray` counterpart of `feme.cpu.image.sample.2d.v4f32` above
// -- identical (U, V) filtering (roadmap L60(a): now including
// `femeCpuImageSample2DV4F32`'s own screen-space derivative/anisotropic-
// footprint math via `femeRTPlanImplicitLod`, and its `Bias`/`MinLodClamp`
// operands, unlike this function's own pre-L60(a) `femeRTComputeClampedLod`-
// only, always-single-tap implementation), plus `ArrayLayer` (SPIR-V's own
// arrayed-sample coordinate convention: a float, rounded to nearest and
// clamped to a valid layer by `femeRTRoundClampLayer` above). Roadmap L33:
// `OffsetX`/`OffsetY` are the same `ConstOffset` image operand
// `femeCpuImageSample2DV4F32` documents -- an ordinary Array2D sample can
// carry a real, possibly-nonzero one too now, applied to every tap
// uniformly the same way `femeCpuImageSample2DV4F32`'s own multi-tap
// anisotropic loop already does.
FemeRTv4f32 femeCpuImageSample2DArrayV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, float DUdX, float DUdY, float DVdX, float DVdY, float Lod,
    _Bool UseExplicitLod, float Bias, int32_t OffsetX, int32_t OffsetY,
    float MinLodClamp, _Bool Mask) asm("feme.cpu.image.sample.2darray.v4f32");

__attribute__((always_inline)) static FemeRTv4f32
femeCpuImageSample2DArrayV4F32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float U, float V, float ArrayLayer, float DUdX, float DUdY, float DVdX,
    float DVdY, float Lod, _Bool UseExplicitLod, float Bias, int32_t OffsetX,
    int32_t OffsetY, float MinLodClamp, _Bool Mask) {
  FemeRTv4f32 Zero = {0.0f, 0.0f, 0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  uint32_t Layer = femeRTRoundClampLayer(Img.ArrayLayers, ArrayLayer);

  if (UseExplicitLod) {
    // Mirrors `femeCpuImageSample2DV4F32`'s own explicit-LOD case:
    // `MinLodClamp`/`Bias` are always no-ops (`-INFINITY`/`0.0f`)
    // whenever `UseExplicitLod` is set.
    float ClampedLod = femeRTComputeClampedLod(Lod, /*UseExplicitLod=*/1,
                                               &Samp, MinLodClamp, Bias);
    return femeRTSampleFiltered2D(&Img, &Samp, U, V, Layer, ClampedLod, OffsetX,
                                  OffsetY);
  }

  FemeRTImplicitLodPlan Plan = femeRTPlanImplicitLod(
      &Img, &Samp, DUdX, DUdY, DVdX, DVdY, MinLodClamp, Bias);
  if (Plan.TapCount <= 1)
    return femeRTSampleFiltered2D(&Img, &Samp, U, V, Layer, Plan.ClampedLod,
                                  OffsetX, OffsetY);

  return femeRTSampleAnisotropic2D(&Img, &Samp, U, V, Layer, &Plan, OffsetX,
                                   OffsetY);
}

__attribute__((always_inline)) FemeRTv4f32 femeCpuImageSample2DArrayV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, float DUdX, float DUdY, float DVdX, float DVdY, float Lod,
    _Bool UseExplicitLod, float Bias, int32_t OffsetX, int32_t OffsetY,
    float MinLodClamp, _Bool Mask) {
  return femeCpuImageSample2DArrayV4F32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, U, V, ArrayLayer, DUdX, DUdY, DVdX, DVdY, Lod,
      UseExplicitLod, Bias, OffsetX, OffsetY, MinLodClamp, Mask);
}

uint32_t femeCpuImageSample2DArrayV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, float DUdX, float DUdY, float DVdX, float DVdY, float Lod,
    _Bool UseExplicitLod, float Bias, int32_t OffsetX, int32_t OffsetY,
    float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.sample.2darray.v4f32.status");

__attribute__((always_inline)) uint32_t femeCpuImageSample2DArrayV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, float DUdX, float DUdY, float DVdX, float DVdY, float Lod,
    _Bool UseExplicitLod, float Bias, int32_t OffsetX, int32_t OffsetY,
    float MinLodClamp, _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageSample2DArrayV4F32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, U, V, ArrayLayer, DUdX, DUdY, DVdX, DVdY, Lod,
      UseExplicitLod, Bias, OffsetX, OffsetY, MinLodClamp, Mask);
  return Ctx.Status;
}

// `feme.cpu.image.sample.1d.v4f32` (roadmap L52a): the `Texture1D`
// counterpart of `feme.cpu.image.sample.2d.v4f32`, minus its own
// screen-space-derivative/`ConstOffset` operands originally (roadmap L52a's
// own scope note: this shape's own richer additions -- mirroring
// `feme.cpu.image.sample.2d.v4f32`'s own -- deferred to keep that first
// pass minimal). Roadmap L63 now threads a real `DUdX`/`DUdY` screen-space
// partial-derivative pair through too, mirroring
// `feme.cpu.image.sample.2d.v4f32`'s own identical operands narrowed to
// this shape's single addressed coordinate component (see
// `femeRTPlanImplicitLod1D`'s own doc for why this is a dedicated helper
// rather than a reuse of `femeRTPlanImplicitLod` with zeroed `V`-axis
// arguments): an implicit-LOD sample's real mip level now reflects this
// sample's own real minification/magnification instead of always
// resolving to mip level 0 regardless of derivatives, exactly like
// `Plain2D`'s own implicit-LOD path (`UseExplicitLod` still short-circuits
// this entirely, mirroring `femeCpuImageSample2DV4F32`'s own explicit-LOD
// branch). `Bias`/`MinLodClamp` (roadmap L61(c)) thread a real
// `texture(sampler1D, u, bias)`/`MinLod`-clamp pair through to
// `femeRTComputeClampedLod`, mirroring
// `feme.cpu.image.sample.2d.v4f32`'s own identical parameters, in place
// of the previous hardcoded `0.0f`/`-inf` no-op values. `Offset` (roadmap
// L66(d)) threads a real `textureOffset(sampler1D, u, offset)` texel
// offset through to `femeRTSampleFiltered1D`'s own pre-existing `OffsetX`
// parameter (added ahead of this row but never wired up to a real
// operand until now), in place of the previous hardcoded `0` no-op
// value.
FemeRTv4f32 femeCpuImageSample1DV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float DUdX, float DUdY,
    float Lod, _Bool UseExplicitLod, float Bias, int32_t Offset,
    float MinLodClamp, _Bool Mask) asm("feme.cpu.image.sample.1d.v4f32");

__attribute__((always_inline)) FemeRTv4f32 femeCpuImageSample1DV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float DUdX, float DUdY,
    float Lod, _Bool UseExplicitLod, float Bias, int32_t Offset,
    float MinLodClamp, _Bool Mask) {
  FemeRTv4f32 Zero = {0.0f, 0.0f, 0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  // Roadmap L125(w): rescale texel-space `U` back to normalized `[0, 1)`
  // for an unnormalized-coordinate sampler -- see
  // `femeCpuImageSample2DV4F32`'s own identical rescale above.
  U = femeRTUnnormalizeCoord(
      U, Img.Width,
      (Samp.Flags & 4u) != 0); // FEME_SAMPLER_UNNORMALIZED_COORDINATES.
  float RawLod =
      UseExplicitLod ? Lod : femeRTPlanImplicitLod1D(&Img, DUdX, DUdY);
  // `UseExplicitLod=1` always, mirroring `femeRTPlanImplicitLod`'s own
  // call to `femeRTComputeClampedLod` (see its own doc comment): `RawLod`
  // is already this sample's own real starting-point LOD by this point
  // -- whether it came from an explicit `Lod` operand or was just derived
  // from real screen-space derivatives above -- so `false` here would
  // incorrectly discard it back to the hardcoded `0.0f`
  // `femeRTComputeClampedLod` itself falls back to for an actually-
  // implicit sample with no caller-derived LOD of its own to give.
  float ClampedLod =
      femeRTComputeClampedLod(RawLod, /*UseExplicitLod=*/1, &Samp,
                             /*InstructionMinLod=*/MinLodClamp,
                             /*InstructionBias=*/Bias);
  return femeRTSampleFiltered1D(&Img, &Samp, U, /*Layer=*/0, ClampedLod,
                                Offset);
}

// `feme.cpu.image.sample.1darray.v4f32` (roadmap L52a): the `Texture1DArray`
// counterpart of `feme.cpu.image.sample.1d.v4f32` above -- identical `U`
// filtering, plus `ArrayLayer` (SPIR-V's own arrayed-sample coordinate
// convention: a float, rounded to nearest and clamped to a valid layer by
// `femeRTRoundClampLayer` above), mirroring
// `feme.cpu.image.sample.2darray.v4f32`'s own precedent. `DUdX`/`DUdY`
// (roadmap L63) mirror `femeCpuImageSample1DV4F32`'s own new derivative
// parameters -- only `U` itself is ever differentiated, never
// `ArrayLayer`, mirroring `feme.cpu.image.sample.2darray.v4f32`'s own
// layer-agnostic derivative handling. `Bias`/`MinLodClamp` (roadmap
// L61(c)) mirror `femeCpuImageSample1DV4F32`'s own identical new
// parameters. `Offset` (roadmap L66(d)) mirrors
// `femeCpuImageSample1DV4F32`'s own identical new parameter -- `Array1D`'s
// own `ConstOffset` never touches `ArrayLayer`, matching `Plain1D`'s
// scalar (non-vector) offset shape.
FemeRTv4f32 femeCpuImageSample1DArrayV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float ArrayLayer,
    float DUdX, float DUdY, float Lod, _Bool UseExplicitLod, float Bias,
    int32_t Offset, float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.sample.1darray.v4f32");

__attribute__((always_inline)) FemeRTv4f32 femeCpuImageSample1DArrayV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float ArrayLayer,
    float DUdX, float DUdY, float Lod, _Bool UseExplicitLod, float Bias,
    int32_t Offset, float MinLodClamp, _Bool Mask) {
  FemeRTv4f32 Zero = {0.0f, 0.0f, 0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  float RawLod =
      UseExplicitLod ? Lod : femeRTPlanImplicitLod1D(&Img, DUdX, DUdY);
  // `UseExplicitLod=1` always -- see `femeCpuImageSample1DV4F32`'s own
  // identical comment above.
  float ClampedLod =
      femeRTComputeClampedLod(RawLod, /*UseExplicitLod=*/1, &Samp,
                             /*InstructionMinLod=*/MinLodClamp,
                             /*InstructionBias=*/Bias);
  uint32_t Layer = femeRTRoundClampLayer(Img.ArrayLayers, ArrayLayer);
  return femeRTSampleFiltered1D(&Img, &Samp, U, Layer, ClampedLod, Offset);
}

// (Roadmap L125(b)) The `Array1D` counterpart of `femeCpuImageSample1DV4I32`
// (see above), for `feme.cpu.image.sample.1darray.v4i32` -- mirrors that
// function's structure exactly, but adds `ArrayLayer` (clamped/rounded via
// the same `femeRTRoundClampLayer` helper `femeCpuImageSample1DArrayV4F32`
// immediately above uses), matching `Sample1DArray`'s own relationship to
// `Sample1D`. (Roadmap L262): `DUdX`/`DUdY`/`UseExplicitLod`/`Bias`/
// `MinLodClamp` mirror `femeCpuImageSample1DArrayV4F32`'s own identical
// parameters -- see `femeCpuImageSample2DV4I32`'s own updated doc for why
// real `Bias`/`Grad`/`MinLodClamp` support is now correct here.
FemeRTv4i32 femeCpuImageSample1DArrayV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float ArrayLayer,
    float DUdX, float DUdY, float Lod, _Bool UseExplicitLod, float Bias,
    int32_t Offset, float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.sample.1darray.v4i32");

__attribute__((always_inline)) FemeRTv4i32 femeCpuImageSample1DArrayV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float ArrayLayer,
    float DUdX, float DUdY, float Lod, _Bool UseExplicitLod, float Bias,
    int32_t Offset, float MinLodClamp, _Bool Mask) {
  FemeRTv4i32 Zero = {0, 0, 0, 0};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);

  // Roadmap L262: real `Bias`/`Grad`-derivative/`MinLodClamp` math, in
  // place of the previous hardcoded explicit-LOD-only call -- mirrors
  // `femeCpuImageSample1DArrayV4F32`'s own identical split.
  float RawLod =
      UseExplicitLod ? Lod : femeRTPlanImplicitLod1D(&Img, DUdX, DUdY);
  float ClampedLod =
      femeRTComputeClampedLod(RawLod, /*UseExplicitLod=*/1, &Samp,
                             /*InstructionMinLod=*/MinLodClamp,
                             /*InstructionBias=*/Bias);
  FemeRTMipTrilinearPlan MipPlan = femeRTSelectMipLevels(&Img, ClampedLod);
  uint32_t Level = femeRTNearestMipLevel(MipPlan);
  uint32_t Layer = femeRTRoundClampLayer(Img.ArrayLayers, ArrayLayer);
  uint32_t LevelWidth = femeRTMipExtent(Img.Width, Level);
  int32_t X = (int32_t)__builtin_floorf(U * (float)LevelWidth) + Offset;
  _Bool BorderX = 0;
  int32_t AddrX = femeRTApplyAddressMode(X, (int32_t)LevelWidth,
                                         Samp.AddressU, &BorderX);
  if (BorderX) {
    // Roadmap L125(v): same femeRTExpandBorderColorForFormatI32 fix as
    // `femeCpuImageSample2DV4I32`'s own identical fallback above.
    FemeRTv4i32 Border = femeRTSamplerBorderI32(&Samp, Img.Format);
    return femeRTApplyImageSwizzleI32(Border, Img.Swizzle);
  }
  return femeRTFetchTexel1DArrayI32(&Img, Level, AddrX, Layer,
                                    /*ApplySwizzle=*/1);
}

// (Roadmap L125(b)) The `Array2D` counterpart of `femeCpuImageSample2DV4I32`
// (see above), for `feme.cpu.image.sample.2darray.v4i32` -- mirrors that
// function's structure exactly, but adds `ArrayLayer` (clamped/rounded via
// the same `femeRTRoundClampLayer` helper `femeCpuImageSample2DArrayV4F32`
// uses), matching `Sample2DArray`'s own relationship to `Sample2D`.
// `femeRTFetchTexel2DI32` already takes a `Layer` parameter (it is the
// same helper `femeCpuImageSample2DV4I32` calls with `Layer=0`), so no new
// texel-fetch helper is needed here either. (Roadmap L262): `DUdX`/`DUdY`/
// `DVdX`/`DVdY`/`UseExplicitLod`/`Bias`/`MinLodClamp` mirror
// `femeCpuImageSample2DArrayV4F32`'s own identical parameters -- see
// `femeCpuImageSample2DV4I32`'s own updated doc for why real `Bias`/
// `Grad`/`MinLodClamp` support is now correct here; the array layer
// itself is never differentiated, mirroring `Array2D`'s own float-path
// derivative handling.
FemeRTv4i32 femeCpuImageSample2DArrayV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, float DUdX, float DUdY, float DVdX, float DVdY,
    float Lod, _Bool UseExplicitLod, float Bias, int32_t OffsetX,
    int32_t OffsetY, float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.sample.2darray.v4i32");

__attribute__((always_inline)) static FemeRTv4i32
femeCpuImageSample2DArrayV4I32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float U, float V, float ArrayLayer, float DUdX, float DUdY, float DVdX,
    float DVdY, float Lod, _Bool UseExplicitLod, float Bias, int32_t OffsetX,
    int32_t OffsetY, float MinLodClamp, _Bool Mask) {
  FemeRTv4i32 Zero = {0, 0, 0, 0};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);

  // Roadmap L262: real `Bias`/`Grad`-derivative/`MinLodClamp` math, in
  // place of the previous hardcoded explicit-LOD-only call -- mirrors
  // `femeCpuImageSample2DV4I32`'s own identical split.
  float ClampedLod;
  if (UseExplicitLod) {
    ClampedLod = femeRTComputeClampedLod(Lod, /*UseExplicitLod=*/1, &Samp,
                                         MinLodClamp, Bias);
  } else {
    FemeRTImplicitLodPlan Plan = femeRTPlanImplicitLod(
        &Img, &Samp, DUdX, DUdY, DVdX, DVdY, MinLodClamp, Bias);
    ClampedLod = Plan.ClampedLod;
  }
  FemeRTMipTrilinearPlan MipPlan = femeRTSelectMipLevels(&Img, ClampedLod);
  uint32_t Level = femeRTNearestMipLevel(MipPlan);
  uint32_t Layer = femeRTRoundClampLayer(Img.ArrayLayers, ArrayLayer);
  uint32_t LevelWidth = femeRTMipExtent(Img.Width, Level);
  uint32_t LevelHeight = femeRTMipExtent(Img.Height, Level);
  int32_t X = (int32_t)__builtin_floorf(U * (float)LevelWidth) + OffsetX;
  int32_t Y = (int32_t)__builtin_floorf(V * (float)LevelHeight) + OffsetY;
  _Bool BorderX = 0, BorderY = 0;
  int32_t AddrX = femeRTApplyAddressMode(X, (int32_t)LevelWidth,
                                         Samp.AddressU, &BorderX);
  int32_t AddrY = femeRTApplyAddressMode(Y, (int32_t)LevelHeight,
                                         Samp.AddressV, &BorderY);
  if (BorderX || BorderY) {
    // Roadmap L125(v): same femeRTExpandBorderColorForFormatI32 fix as
    // `femeCpuImageSample2DV4I32`'s own identical fallback above.
    FemeRTv4i32 Border = femeRTSamplerBorderI32(&Samp, Img.Format);
    return femeRTApplyImageSwizzleI32(Border, Img.Swizzle);
  }
  return femeRTFetchTexel2DI32(&Img, Level, Layer, AddrX, AddrY,
                               /*Sample=*/0, /*ApplySwizzle=*/1);
}

__attribute__((always_inline)) FemeRTv4i32 femeCpuImageSample2DArrayV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, float DUdX, float DUdY, float DVdX, float DVdY, float Lod,
    _Bool UseExplicitLod, float Bias, int32_t OffsetX, int32_t OffsetY,
    float MinLodClamp, _Bool Mask) {
  return femeCpuImageSample2DArrayV4I32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, U, V, ArrayLayer, DUdX, DUdY, DVdX, DVdY, Lod,
      UseExplicitLod, Bias, OffsetX, OffsetY, MinLodClamp, Mask);
}

uint32_t femeCpuImageSample2DArrayV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, float DUdX, float DUdY, float DVdX, float DVdY, float Lod,
    _Bool UseExplicitLod, float Bias, int32_t OffsetX, int32_t OffsetY,
    float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.sample.2darray.v4i32.status");

__attribute__((always_inline)) uint32_t femeCpuImageSample2DArrayV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, float DUdX, float DUdY, float DVdX, float DVdY, float Lod,
    _Bool UseExplicitLod, float Bias, int32_t OffsetX, int32_t OffsetY,
    float MinLodClamp, _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageSample2DArrayV4I32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, U, V, ArrayLayer, DUdX, DUdY, DVdX, DVdY, Lod,
      UseExplicitLod, Bias, OffsetX, OffsetY, MinLodClamp, Mask);
  return Ctx.Status;
}

// (Roadmap L54) The single-level body of `femeCpuImageSampleCmp1DF32`/
// `femeCpuImageSampleCmpArray1DF32` below, mirroring
// `femeRTSampleCmp2DAtLevel`'s own point/bilinear comparison-filtering
// logic (percentage-closer filtering: compare each fetched texel first,
// then filter the 0/1 results) but reusing the 1D(-array) fetch/addressing
// helpers (`femeRTFetchTexel1DArray`, minus the `V` axis)
// `femeRTSamplePoint1D`/ `femeRTSampleLinear1D` above already established for
// an ordinary 1D color sample. `OffsetX` (roadmap L66(k)) mirrors those two
// helpers' own identically-named parameter: a real `deqp-vk` SPIR-V capture
// confirms a 1D shadow sampler's own `ConstOffset` is the same bare scalar
// `i32` an ordinary sample's is, so it is applied to `X`/`BaseX` the same way,
// before `femeRTApplyAddressMode`.
__attribute__((always_inline)) static float
femeRTSampleCmp1DAtLevel(const FemeRTImageDescriptor *Img,
                         const FemeRTSamplerDescriptor *Samp, float U,
                         uint32_t Layer, uint32_t Level, float Dref,
                         _Bool UseLinear, int32_t OffsetX) {
  _Bool IsFixedPointDepth = femeRTIsFixedPointDepthFormat(Img->Format);
  if (!UseLinear) { // Point (nearest).
    uint32_t LevelWidth = femeRTMipExtent(Img->Width, Level);
    int32_t X = (int32_t)__builtin_floorf(U * (float)LevelWidth) + OffsetX;
    _Bool BorderX = 0;
    int32_t AddrX = femeRTApplyAddressMode(X, (int32_t)LevelWidth,
                                           Samp->AddressU, &BorderX);
    FemeRTv4f32 T = femeRTFetchTexel1DArray(Img, Level, AddrX, Layer,
                                            /*Sample=*/0, BorderX,
                                            Samp->BorderColor,
                                            /*ApplySwizzle=*/0);
    return femeRTApplyCompare(Samp->CompareFunc, Dref, T[0], IsFixedPointDepth);
  }

  uint32_t LevelWidth = femeRTMipExtent(Img->Width, Level);
  float TexelU = U * (float)LevelWidth - 0.5f;
  float FloorU = __builtin_floorf(TexelU);
  int32_t BaseX = (int32_t)FloorU + OffsetX;
  float Wx = TexelU - FloorU;
  _Bool BorderX0 = 0, BorderX1 = 0;
  int32_t X0 = femeRTApplyAddressMode(BaseX, (int32_t)LevelWidth,
                                      Samp->AddressU, &BorderX0);
  int32_t X1 = femeRTApplyAddressMode(BaseX + 1, (int32_t)LevelWidth,
                                      Samp->AddressU, &BorderX1);
  FemeRTv4f32 T0 = femeRTFetchTexel1DArray(Img, Level, X0, Layer,
                                          /*Sample=*/0, BorderX0,
                                          Samp->BorderColor,
                                          /*ApplySwizzle=*/0);
  FemeRTv4f32 T1 = femeRTFetchTexel1DArray(Img, Level, X1, Layer,
                                          /*Sample=*/0, BorderX1,
                                          Samp->BorderColor,
                                          /*ApplySwizzle=*/0);
  float C0 = femeRTApplyCompare(Samp->CompareFunc, Dref, T0[0], IsFixedPointDepth);
  float C1 = femeRTApplyCompare(Samp->CompareFunc, Dref, T1[0], IsFixedPointDepth);
  return C0 + (C1 - C0) * Wx;
}

// `feme.cpu.image.samplecmp.1d.f32` (roadmap L54): the depth-comparison
// counterpart of `feme.cpu.image.sample.1d.v4f32`, mirroring
// `feme.cpu.image.samplecmp.2d.f32`'s own trilinear-blend body above
// (`femeRTSampleCmp2DAtLevel`) but reusing `femeRTSampleCmp1DAtLevel`
// instead -- a single `U` coordinate instead of `(U, V)`, a real
// `Bias`/`MinLodClamp` pair as of roadmap L62, and a real, bare-scalar
// `Offset` as of roadmap L66(k) (see `femeRTSampleCmp1DAtLevel`'s own
// comment). (Roadmap L66(f)) `DUdX`/`DUdY` generalize what used to always
// be implicitly zero, mirroring `femeCpuImageSampleCmp2DF32`'s own
// identical `Grad` generalization (roadmap L66(c)): for an implicit-LOD
// call (`UseExplicitLod` false), these now drive a real
// `femeRTPlanImplicitLod1D` derivative-based LOD calculation -- a bare
// scalar pair, not a `(DUdX, DVdX, DUdY, DVdY)` quartet, since `Plain1D`'s
// own addressing is itself already a bare scalar `U`, mirroring
// `femeCpuImageSample1DV4F32`'s own identical `DUdX`/`DUdY` parameters for
// an ordinary sample.
float femeCpuImageSampleCmp1DF32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float DUdX, float DUdY,
    float Lod, _Bool UseExplicitLod, float Dref, float Bias, int32_t Offset,
    float MinLodClamp, _Bool Mask) asm("feme.cpu.image.samplecmp.1d.f32");

__attribute__((always_inline)) float femeCpuImageSampleCmp1DF32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float DUdX, float DUdY,
    float Lod, _Bool UseExplicitLod, float Dref, float Bias, int32_t Offset,
    float MinLodClamp, _Bool Mask) {
  if (!Mask)
    return 0.0f;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return 0.0f;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  float ClampedLod;
  if (UseExplicitLod) {
    ClampedLod = femeRTComputeClampedLod(Lod, UseExplicitLod, &Samp,
                                         /*InstructionMinLod=*/MinLodClamp,
                                         /*InstructionBias=*/Bias);
  } else {
    float RawLod = femeRTPlanImplicitLod1D(&Img, DUdX, DUdY);
    ClampedLod = femeRTComputeClampedLod(RawLod, /*UseExplicitLod=*/1, &Samp,
                                         /*InstructionMinLod=*/MinLodClamp,
                                         /*InstructionBias=*/Bias);
  }
  _Bool UseLinear = femeRTUseLinearFilter(ClampedLod, &Samp);
  FemeRTMipTrilinearPlan MipPlan = femeRTSelectMipLevels(&Img, ClampedLod);
  _Bool Trilinear = Samp.MipFilter == 1 && MipPlan.Level0 != MipPlan.Level1;
  uint32_t Level0 = Trilinear ? MipPlan.Level0 : femeRTNearestMipLevel(MipPlan);
  femeRTResidencyLevel(&Img, Trilinear ? MipPlan.Frac : 0.0f, /*Upper=*/0);
  float Lo = femeRTSampleCmp1DAtLevel(&Img, &Samp, U, /*Layer=*/0, Level0, Dref,
                                      UseLinear, Offset);
  if (!Trilinear)
    return Lo;
  femeRTResidencyLevel(&Img, MipPlan.Frac, /*Upper=*/1);
  float Hi = femeRTSampleCmp1DAtLevel(&Img, &Samp, U, /*Layer=*/0,
                                      MipPlan.Level1, Dref, UseLinear, Offset);
  femeRTResidencyLevel(&Img, 0.0f, /*Upper=*/0);
  return Lo + (Hi - Lo) * MipPlan.Frac;
}

// `feme.cpu.image.samplecmp.1darray.f32` (roadmap L54): the
// `Texture1DArray` counterpart of `feme.cpu.image.samplecmp.1d.f32` above,
// mirroring `feme.cpu.image.sample.1darray.v4f32`'s own relationship to
// `feme.cpu.image.sample.1d.v4f32`. (Roadmap L66(f)) `DUdX`/`DUdY` mirror
// `femeCpuImageSampleCmp1DF32`'s own identical new parameters -- only `U`,
// never `ArrayLayer`, is ever differentiated. (Roadmap L66(k)) `Offset`
// mirrors that function's own new, bare-scalar `Offset` parameter --
// `Array1D`'s own `ConstOffset` never touches `ArrayLayer` either.
float femeCpuImageSampleCmpArray1DF32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float ArrayLayer,
    float DUdX, float DUdY, float Lod, _Bool UseExplicitLod, float Dref,
    float Bias, int32_t Offset, float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.samplecmp.1darray.f32");

__attribute__((always_inline)) float femeCpuImageSampleCmpArray1DF32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float ArrayLayer,
    float DUdX, float DUdY, float Lod, _Bool UseExplicitLod, float Dref,
    float Bias, int32_t Offset, float MinLodClamp, _Bool Mask) {
  if (!Mask)
    return 0.0f;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return 0.0f;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  float ClampedLod;
  if (UseExplicitLod) {
    ClampedLod = femeRTComputeClampedLod(Lod, UseExplicitLod, &Samp,
                                         /*InstructionMinLod=*/MinLodClamp,
                                         /*InstructionBias=*/Bias);
  } else {
    float RawLod = femeRTPlanImplicitLod1D(&Img, DUdX, DUdY);
    ClampedLod = femeRTComputeClampedLod(RawLod, /*UseExplicitLod=*/1, &Samp,
                                         /*InstructionMinLod=*/MinLodClamp,
                                         /*InstructionBias=*/Bias);
  }
  uint32_t Layer = femeRTRoundClampLayer(Img.ArrayLayers, ArrayLayer);
  _Bool UseLinear = femeRTUseLinearFilter(ClampedLod, &Samp);
  FemeRTMipTrilinearPlan MipPlan = femeRTSelectMipLevels(&Img, ClampedLod);
  _Bool Trilinear = Samp.MipFilter == 1 && MipPlan.Level0 != MipPlan.Level1;
  uint32_t Level0 = Trilinear ? MipPlan.Level0 : femeRTNearestMipLevel(MipPlan);
  femeRTResidencyLevel(&Img, Trilinear ? MipPlan.Frac : 0.0f, /*Upper=*/0);
  float Lo = femeRTSampleCmp1DAtLevel(&Img, &Samp, U, Layer, Level0, Dref,
                                      UseLinear, Offset);
  if (!Trilinear)
    return Lo;
  femeRTResidencyLevel(&Img, MipPlan.Frac, /*Upper=*/1);
  float Hi = femeRTSampleCmp1DAtLevel(&Img, &Samp, U, Layer, MipPlan.Level1,
                                      Dref, UseLinear, Offset);
  femeRTResidencyLevel(&Img, 0.0f, /*Upper=*/0);
  return Lo + (Hi - Lo) * MipPlan.Frac;
}

// `feme.cpu.image.samplecmp.2darray.f32` (roadmap L48): the
// `Texture2DArray` counterpart of `feme.cpu.image.samplecmp.2d.f32` above
// -- identical (U, V) depth-comparison filtering, plus `ArrayLayer`
// (SPIR-V's own arrayed-sample coordinate convention: a float, rounded to
// nearest and clamped to a valid layer by `femeRTRoundClampLayer`,
// mirroring `femeCpuImageSample2DArrayV4F32`'s own precedent). `OffsetX`/
// `OffsetY` (roadmap L50d) mirror `femeCpuImageSampleCmp2DF32`'s own new
// `ConstOffset` operand; `MinLodClamp` (roadmap L52(c)) mirrors its own
// new `MinLod` clamp operand. `DUdX`/`DUdY`/`DVdX`/`DVdY` (roadmap
// L66(g)) mirror `femeCpuImageSampleCmp2DF32`'s own identically-named
// `Grad` operands, driving the same real `femeRTPlanImplicitLod`
// derivative-based LOD calculation on the implicit-LOD path -- only
// `U`/`V`, never `ArrayLayer`, is ever differentiated, matching
// `femeCpuImageSample2DArrayV4F32`'s own identical precedent for an
// ordinary sample.
float femeCpuImageSampleCmpArray2DF32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, float DUdX, float DUdY, float DVdX, float DVdY, float Lod,
    _Bool UseExplicitLod, float Dref, float Bias, int32_t OffsetX,
    int32_t OffsetY, float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.samplecmp.2darray.f32");

__attribute__((always_inline)) static float femeCpuImageSampleCmpArray2DF32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float U, float V, float ArrayLayer, float DUdX, float DUdY, float DVdX,
    float DVdY, float Lod, _Bool UseExplicitLod, float Dref, float Bias,
    int32_t OffsetX, int32_t OffsetY, float MinLodClamp, _Bool Mask) {
  if (!Mask)
    return 0.0f;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u)) // FEME_IMAGE_SAMPLED.
    return 0.0f;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  float ClampedLod;
  if (UseExplicitLod) {
    ClampedLod = femeRTComputeClampedLod(Lod, UseExplicitLod, &Samp,
                                         /*InstructionMinLod=*/MinLodClamp,
                                         /*InstructionBias=*/Bias);
  } else {
    FemeRTImplicitLodPlan Plan =
        femeRTPlanImplicitLod(&Img, &Samp, DUdX, DUdY, DVdX, DVdY,
                              /*InstructionMinLod=*/MinLodClamp,
                              /*InstructionBias=*/Bias);
    ClampedLod = Plan.ClampedLod;
  }
  _Bool UseLinear = femeRTUseLinearFilter(ClampedLod, &Samp);
  FemeRTMipTrilinearPlan MipPlan = femeRTSelectMipLevels(&Img, ClampedLod);
  _Bool Trilinear = Samp.MipFilter == 1 && MipPlan.Level0 != MipPlan.Level1;
  uint32_t Level0 = Trilinear ? MipPlan.Level0 : femeRTNearestMipLevel(MipPlan);
  uint32_t Layer = femeRTRoundClampLayer(Img.ArrayLayers, ArrayLayer);
  femeRTResidencyLevel(&Img, Trilinear ? MipPlan.Frac : 0.0f, /*Upper=*/0);
  float Lo = femeRTSampleCmp2DAtLevel(&Img, &Samp, U, V, Layer, Level0, Dref,
                                     UseLinear, OffsetX, OffsetY);
  if (!Trilinear)
    return Lo;
  femeRTResidencyLevel(&Img, MipPlan.Frac, /*Upper=*/1);
  float Hi = femeRTSampleCmp2DAtLevel(&Img, &Samp, U, V, Layer,
                                      MipPlan.Level1, Dref, UseLinear, OffsetX,
                                      OffsetY);
  femeRTResidencyLevel(&Img, 0.0f, /*Upper=*/0);
  return Lo + (Hi - Lo) * MipPlan.Frac;
}

__attribute__((always_inline)) float femeCpuImageSampleCmpArray2DF32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, float DUdX, float DUdY, float DVdX, float DVdY, float Lod,
    _Bool UseExplicitLod, float Dref, float Bias, int32_t OffsetX,
    int32_t OffsetY, float MinLodClamp, _Bool Mask) {
  return femeCpuImageSampleCmpArray2DF32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, U, V, ArrayLayer, DUdX, DUdY, DVdX, DVdY, Lod,
      UseExplicitLod, Dref, Bias, OffsetX, OffsetY, MinLodClamp, Mask);
}

uint32_t femeCpuImageSampleCmpArray2DF32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, float DUdX, float DUdY, float DVdX, float DVdY, float Lod,
    _Bool UseExplicitLod, float Dref, float Bias, int32_t OffsetX,
    int32_t OffsetY, float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.samplecmp.2darray.f32.status");

__attribute__((always_inline)) uint32_t femeCpuImageSampleCmpArray2DF32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float U, float V,
    float ArrayLayer, float DUdX, float DUdY, float DVdX, float DVdY, float Lod,
    _Bool UseExplicitLod, float Dref, float Bias, int32_t OffsetX,
    int32_t OffsetY, float MinLodClamp, _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageSampleCmpArray2DF32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, U, V, ArrayLayer, DUdX, DUdY, DVdX, DVdY, Lod,
      UseExplicitLod, Dref, Bias, OffsetX, OffsetY, MinLodClamp, Mask);
  return Ctx.Status;
}

// `feme.cpu.image.load.2darray.v4f32` (roadmap H7b-a): the
// `Texture2DArray` counterpart of `feme.cpu.image.load.2d.v4f32` above --
// same bounds checking and no-sampler/no-filtering semantics, plus an
// explicit integer `Layer` (SPIR-V's `OpImageFetch` array-layer coordinate
// is always an integer, never a float, unlike the sampled path above).
FemeRTv4f32 femeCpuImageLoad2DArrayV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, uint32_t Mip,
    uint32_t Sample, _Bool Mask) asm("feme.cpu.image.load.2darray.v4f32");

__attribute__((always_inline)) static FemeRTv4f32
femeCpuImageLoad2DArrayV4F32Impl(FemeRTResidencyCtx *femeRTResidency,
                                 const FemeRTImageDescriptor *ImageHeap,
                                 uint32_t ImageHeapCount, uint32_t ImageIndex,
                                 int32_t X, int32_t Y, int32_t Layer,
                                 uint32_t Mip, uint32_t Sample, _Bool Mask) {
  FemeRTv4f32 Zero = {0.0f, 0.0f, 0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  Zero = femeRTImageOOBValue(&Img);
  // Stock checks an out-of-range load at index 0.
  femeRTAccumulateResidency(&Img, Mip, (uint32_t)Layer, X, Y, 0);
  if (!Img.Data || Mip >= Img.MipLevels || Mip >= Img.MipLayoutCount ||
      Mip >= 32 || Sample >= Img.SampleCount)
    return Zero;
  if (X < 0 || Y < 0 || Layer < 0 ||
      (uint32_t)X >= femeRTMipExtent(Img.Width, Mip) ||
      (uint32_t)Y >= femeRTMipExtent(Img.Height, Mip) ||
      (uint32_t)Layer >= Img.ArrayLayers)
    return Zero;
  static const float NoBorder[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  return femeRTFetchTexel2D(&Img, Mip, (uint32_t)Layer, X, Y, Sample,
                            /*UseBorder=*/0, NoBorder,
                            femeRTImageLoadUsesSwizzle(&Img));
}

__attribute__((always_inline)) FemeRTv4f32 femeCpuImageLoad2DArrayV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, uint32_t Mip,
    uint32_t Sample, _Bool Mask) {
  return femeCpuImageLoad2DArrayV4F32Impl(
      0, ImageHeap, ImageHeapCount, ImageIndex, X, Y, Layer, Mip, Sample, Mask);
}

uint32_t femeCpuImageLoad2DArrayV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, uint32_t Mip,
    uint32_t Sample,
    _Bool Mask) asm("feme.cpu.image.load.2darray.v4f32.status");

__attribute__((always_inline)) uint32_t femeCpuImageLoad2DArrayV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, uint32_t Mip,
    uint32_t Sample, _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageLoad2DArrayV4F32Impl(&Ctx, ImageHeap, ImageHeapCount,
                                         ImageIndex, X, Y, Layer, Mip, Sample,
                                         Mask);
  return Ctx.Status;
}

// `feme.cpu.image.load.2darray.v4i32` (roadmap H7b-a): the integer-format
// counterpart of `feme.cpu.image.load.2darray.v4f32` above, mirroring how
// `feme.cpu.image.load.2d.v4i32` relates to `feme.cpu.image.load.2d.v4f32`.
// Takes a `Sample` operand (roadmap H19m), mirroring
// `feme.cpu.image.load.2darray.v4f32`'s own -- widened in place the same
// way roadmap H19g widened `feme.cpu.image.load.2d.v4i32` to add the
// operand its float counterpart already had.
FemeRTv4i32 femeCpuImageLoad2DArrayV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, uint32_t Mip,
    uint32_t Sample, _Bool Mask) asm("feme.cpu.image.load.2darray.v4i32");

__attribute__((always_inline)) static FemeRTv4i32
femeCpuImageLoad2DArrayV4I32Impl(FemeRTResidencyCtx *femeRTResidency,
                                 const FemeRTImageDescriptor *ImageHeap,
                                 uint32_t ImageHeapCount, uint32_t ImageIndex,
                                 int32_t X, int32_t Y, int32_t Layer,
                                 uint32_t Mip, uint32_t Sample, _Bool Mask) {
  FemeRTv4i32 Zero = {0, 0, 0, 0};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  Zero = femeRTImageOOBValueI32(&Img);
  // Stock checks an out-of-range load at index 0.
  femeRTAccumulateResidency(&Img, Mip, (uint32_t)Layer, X, Y, 0);
  if (!Img.Data || Mip >= Img.MipLevels || Mip >= Img.MipLayoutCount ||
      Mip >= 32 || Sample >= Img.SampleCount)
    return Zero;
  if (X < 0 || Y < 0 || Layer < 0 ||
      (uint32_t)X >= femeRTMipExtent(Img.Width, Mip) ||
      (uint32_t)Y >= femeRTMipExtent(Img.Height, Mip) ||
      (uint32_t)Layer >= Img.ArrayLayers)
    return Zero;
  return femeRTFetchTexel2DI32(&Img, Mip, (uint32_t)Layer, X, Y, Sample,
                               femeRTImageLoadUsesSwizzle(&Img));
}

__attribute__((always_inline)) FemeRTv4i32 femeCpuImageLoad2DArrayV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, uint32_t Mip,
    uint32_t Sample, _Bool Mask) {
  return femeCpuImageLoad2DArrayV4I32Impl(
      0, ImageHeap, ImageHeapCount, ImageIndex, X, Y, Layer, Mip, Sample, Mask);
}

uint32_t femeCpuImageLoad2DArrayV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, uint32_t Mip,
    uint32_t Sample,
    _Bool Mask) asm("feme.cpu.image.load.2darray.v4i32.status");

__attribute__((always_inline)) uint32_t femeCpuImageLoad2DArrayV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Layer, uint32_t Mip,
    uint32_t Sample, _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageLoad2DArrayV4I32Impl(&Ctx, ImageHeap, ImageHeapCount,
                                         ImageIndex, X, Y, Layer, Mip, Sample,
                                         Mask);
  return Ctx.Status;
}

// The classic "major axis" cube-face-selection algorithm (Vulkan spec
// 16.3.3 "Cube Map Face Selection and Transformations", matching OpenGL
// and Direct3D's identical convention), converting a direction vector
// into which of the six faces (Vulkan's own array-layer order for a cube
// image view -- +X, -X, +Y, -Y, +Z, -Z, faces 0-5) it projects onto and
// the normalized (U, V) coordinate within that face. `Major` (the
// largest-magnitude component) is guaranteed nonzero for any
// non-degenerate direction; a literal zero vector (never produced by a
// real shader's own normalized direction, but not undefined behavior
// either) resolves to face 0 with `Major` clamped away from zero below
// to avoid a division by zero.
typedef struct {
  uint32_t Face;
  float U, V;
  // (Roadmap L56) The un-normalized numerator/denominator this face's own
  // (U, V) division came from, before the final `0.5f * (./Major + 1.0f)`
  // remap below -- exposed only so `femeRTComputeCubeUVDerivatives` can
  // apply the same quotient-rule chain to a caller's own per-invocation
  // direction-vector derivatives that this function applies to the
  // direction vector's own raw (X, Y, Z) components. `RawMajor` is
  // already clamped away from zero the same way `Major` below is.
  float RawU, RawV, RawMajor;
} FemeRTCubeFace;

__attribute__((always_inline)) static FemeRTCubeFace
femeRTSelectCubeFace(float X, float Y, float Z) {
  float AbsX = __builtin_fabsf(X), AbsY = __builtin_fabsf(Y),
        AbsZ = __builtin_fabsf(Z);
  FemeRTCubeFace R;
  float Major, U, V;
  if (AbsX >= AbsY && AbsX >= AbsZ) {
    Major = AbsX;
    if (X > 0.0f) {
      R.Face = 0; // +X.
      U = -Z;
      V = -Y;
    } else {
      R.Face = 1; // -X.
      U = Z;
      V = -Y;
    }
  } else if (AbsY >= AbsX && AbsY >= AbsZ) {
    Major = AbsY;
    if (Y > 0.0f) {
      R.Face = 2; // +Y.
      U = X;
      V = Z;
    } else {
      R.Face = 3; // -Y.
      U = X;
      V = -Z;
    }
  } else {
    Major = AbsZ;
    if (Z > 0.0f) {
      R.Face = 4; // +Z.
      U = X;
      V = -Y;
    } else {
      R.Face = 5; // -Z.
      U = -X;
      V = -Y;
    }
  }
  if (Major == 0.0f)
    Major = 1.0f; // Degenerate direction: avoid a division by zero.
  R.RawU = U;
  R.RawV = V;
  R.RawMajor = Major;
  R.U = 0.5f * (U / Major + 1.0f);
  R.V = 0.5f * (V / Major + 1.0f);
  return R;
}

// (Roadmap L56) The screen-space partial derivatives of the face-local
// `(U, V)` coordinate `femeRTSelectCubeFace` computed for `Face`, given
// the caller's own per-invocation screen-space partial derivatives of the
// direction vector's raw `(X, Y, Z)` components -- `DXdX`/`DYdX`/`DZdX`
// with respect to the screen-space X axis, `DXdY`/`DYdY`/`DZdY` with
// respect to Y (the same quad-based finite differences
// `getOrSynthesizeSample2DDerivatives` already synthesizes for a `Plain2D`
// sample's own `(DUdX, DUdY, DVdX, DVdY)`, applied here to the direction
// vector's three components instead of two already-face-local
// coordinates). This is what lets `femeRTPlanImplicitLod` -- otherwise
// unmodified, and already exhaustively tested against `Plain2D`'s own
// anisotropic-filtering CTS group -- compute a real, non-always-zero
// implicit LOD for a `Cube`/`CubeArray` sample: previously, every
// implicit-LOD cube sample resolved to mip level 0 unconditionally (no
// derivative of any kind was ever threaded through), which a real
// `dEQP-VK.texture.filtering.cube.combinations.linear_mipmap_linear.*`
// re-run confirmed was the actual root cause of that whole CTS group's
// 0/25 failure, not a bug in the trilinear blend arithmetic itself.
//
// Each face's own `(U, V) = (RawU, RawV) / RawMajor` is a ratio of two
// signed direction-vector components (or their negation, which the
// quotient rule handles identically since `d(-f)/dp == -df/dp`), so the
// same per-face sign/axis-selection table `femeRTSelectCubeFace` uses for
// `X`/`Y`/`Z` themselves applies unchanged to their derivatives; the
// ordinary calculus quotient rule, `d(N/M)/dp = (dN/dp*M - N*dM/dp)/M^2`,
// then turns those into `d(U)/dp`/`d(V)/dp` (the outer `0.5f*(./Major+1)`
// remap's own derivative is just that result scaled by 0.5, since the
// `+1.0f` term is constant).
typedef struct {
  float DUdX, DUdY, DVdX, DVdY;
} FemeRTCubeUVDerivatives;

__attribute__((always_inline)) static FemeRTCubeUVDerivatives
femeRTComputeCubeUVDerivatives(uint32_t Face, float RawMajor, float DXdX,
                               float DXdY, float DYdX, float DYdY, float DZdX,
                               float DZdY) {
  float DRawUdX, DRawUdY, DRawVdX, DRawVdY;
  switch (Face) {
  case 0: // +X: U=-Z, V=-Y, Major=X.
    DRawUdX = -DZdX;
    DRawUdY = -DZdY;
    DRawVdX = -DYdX;
    DRawVdY = -DYdY;
    break;
  case 1: // -X: U=Z, V=-Y, Major=-X.
    DRawUdX = DZdX;
    DRawUdY = DZdY;
    DRawVdX = -DYdX;
    DRawVdY = -DYdY;
    break;
  case 2: // +Y: U=X, V=Z, Major=Y.
    DRawUdX = DXdX;
    DRawUdY = DXdY;
    DRawVdX = DZdX;
    DRawVdY = DZdY;
    break;
  case 3: // -Y: U=X, V=-Z, Major=-Y.
    DRawUdX = DXdX;
    DRawUdY = DXdY;
    DRawVdX = -DZdX;
    DRawVdY = -DZdY;
    break;
  case 4: // +Z: U=X, V=-Y, Major=Z.
    DRawUdX = DXdX;
    DRawUdY = DXdY;
    DRawVdX = -DYdX;
    DRawVdY = -DYdY;
    break;
  default: // 5, -Z: U=-X, V=-Y, Major=-Z.
    DRawUdX = -DXdX;
    DRawUdY = -DXdY;
    DRawVdX = -DYdX;
    DRawVdY = -DYdY;
    break;
  }
  // (Roadmap L66(h)) VK-GL-CTS's own reference oracle for this LOD
  // (`vktShaderRenderTextureFunctionTests.cpp`'s `computeLodFromGradCube`)
  // deliberately treats the major-axis component as *locally constant*
  // across the derivative -- it scales the raw direction derivative by a
  // fixed `size / (2 * |majorAxis|)` factor and never differentiates
  // `|majorAxis|` itself, unlike a mathematically exact quotient-rule
  // derivative of `U = 0.5 * (rawU / rawMajor + 1)` (which this function
  // computed before this fix, via a now-removed `RawU * DRawMajordX`/
  // `RawV * DRawMajordY` correction term). That extra precision is
  // invisible to an ordinary color sample (any resulting sub-texel LOD
  // difference blends into a barely-different filtered color, safely
  // within `deqp-vk`'s own image-comparison threshold) but a
  // depth-comparison sample's boolean pass/fail result is far more
  // sensitive to exactly which mip level gets selected near a rounding
  // boundary -- confirmed via a real `dEQP-VK.glsl.texture_functions.
  // texturegrad.samplercubeshadow_{fragment,vertex}` capture showing a
  // sparse (90/16384-pixel, ~0.5%) diagonal-boundary "Image mismatch"
  // that vanished once this function's derivative matched the oracle's
  // own simplified formula instead of the exact one. Dropping the
  // correction term here (this function's only caller,
  // `femeRTComputeCubeClampedLod`, uses it purely for LOD estimation,
  // never for the actual sample's fetch coordinates) matches `deqp-vk`'s
  // own reference bit-for-bit for this LOD purpose.
  FemeRTCubeUVDerivatives D;
  D.DUdX = 0.5f * DRawUdX / RawMajor;
  D.DUdY = 0.5f * DRawUdY / RawMajor;
  D.DVdX = 0.5f * DRawVdX / RawMajor;
  D.DVdY = 0.5f * DRawVdY / RawMajor;
  return D;
}

// (Roadmap L53) Vulkan's own spec-mandated default cube-map filtering
// behaviour ("seamless cube map filtering," 16.3.3) blends a `LINEAR`
// bilinear tap that falls just outside a face's own `[0, size)` bounds
// with its true geometric neighbor -- the adjacent face across that
// shared cube edge -- rather than clamping it back onto the same face's
// own edge texel the way a plain 2D image's `ClampToEdge` address mode
// would. This project has no way to opt out (`VK_EXT_non_seamless_cube_map`,
// the only spec-defined opt-out, is `Not implemented` per
// `VulkanExtensionInventory.md`), so seamless filtering is applied
// unconditionally below, with no new per-sampler descriptor bit needed.
//
// `femeRTRemapCubeEdgeCoords` mirrors VK-GL-CTS's own reference oracle
// (`tcuTexture.cpp`'s `remapCubeEdgeCoords`), re-derived here against
// `femeRTSelectCubeFace`'s own face numbering (Vulkan's `+X,-X,+Y,-Y,
// +Z,-Z` cube-array-layer order, faces 0-5) and `U`/`V` sign convention,
// rather than reused verbatim (`tcuTexture.cpp`'s own internal
// `CubeFace` enum uses a different face order and per-face sign
// convention). Given a face and an integer texel coordinate that may
// fall outside `[0, Size)` in one or both axes (always by exactly one
// texel in each axis here, since a bilinear tap is never more than one
// texel beyond a face's own bounds and `ConstOffset` is never present
// against a `Cube`/`CubeArray` image -- SPIR-V forbids it outright, see
// roadmap L52's own review), this resolves the correct neighboring face
// and remapped in-bounds coordinate. If both axes are out of bounds --
// a tap that falls off the corner of the cube, shared by three faces
// with no single unique neighbor -- `Ambiguous` is set and `Face`/`X`/`Y`
// are left unspecified; the caller resolves that corner tap by averaging
// the other three, mirroring VK-GL-CTS's own recommended (not
// spec-required) behaviour.
//
// The face-to-canonical-3D-coordinate mapping below (`Cx`/`Cy`/`Cz`,
// each spanning `[0, Size)` when in-bounds, one axis always pinned to
// `0` or `Size - 1` per face) is derived directly from
// `femeRTSelectCubeFace`'s own forward formulas above (e.g. face `0`
// (`+X`)'s `U = -Z / Major`, `V = -Y / Major` inverts to `Cz = Size - 1
// - X`, `Cy = Size - 1 - Y`, with `Cx` pinned to `Size - 1`), then
// re-inverted for whichever neighboring face's own canonical formula the
// single out-of-bounds axis identifies.
typedef struct {
  uint32_t Face;
  int32_t X, Y;
  _Bool Ambiguous;
} FemeRTCubeEdgeCoords;

__attribute__((always_inline)) static FemeRTCubeEdgeCoords
femeRTRemapCubeEdgeCoords(uint32_t Face, int32_t X, int32_t Y, int32_t Size) {
  _Bool XIn = X >= 0 && X < Size;
  _Bool YIn = Y >= 0 && Y < Size;
  FemeRTCubeEdgeCoords R;
  if (XIn && YIn) {
    R.Face = Face;
    R.X = X;
    R.Y = Y;
    R.Ambiguous = 0;
    return R;
  }
  if (!XIn && !YIn) {
    R.Face = Face;
    R.X = 0;
    R.Y = 0;
    R.Ambiguous = 1;
    return R;
  }
  R.Ambiguous = 0;
  int32_t Cx = 0, Cy = 0, Cz = 0;
  switch (Face) {
  case 0: // +X.
    Cx = Size - 1;
    Cy = Size - 1 - Y;
    Cz = Size - 1 - X;
    break;
  case 1: // -X.
    Cx = 0;
    Cy = Size - 1 - Y;
    Cz = X;
    break;
  case 2: // +Y.
    Cy = Size - 1;
    Cx = X;
    Cz = Y;
    break;
  case 3: // -Y.
    Cy = 0;
    Cx = X;
    Cz = Size - 1 - Y;
    break;
  case 4: // +Z.
    Cz = Size - 1;
    Cx = X;
    Cy = Size - 1 - Y;
    break;
  default: // -Z (5).
    Cz = 0;
    Cx = Size - 1 - X;
    Cy = Size - 1 - Y;
    break;
  }
  if (Cx == -1) {
    R.Face = 1; // -X.
    R.Y = Size - 1 - Cy;
    R.X = Cz;
  } else if (Cx == Size) {
    R.Face = 0; // +X.
    R.Y = Size - 1 - Cy;
    R.X = Size - 1 - Cz;
  } else if (Cy == -1) {
    R.Face = 3; // -Y.
    R.X = Cx;
    R.Y = Size - 1 - Cz;
  } else if (Cy == Size) {
    R.Face = 2; // +Y.
    R.X = Cx;
    R.Y = Cz;
  } else if (Cz == -1) {
    R.Face = 5; // -Z.
    R.X = Size - 1 - Cx;
    R.Y = Size - 1 - Cy;
  } else { // Cz == Size (the only remaining case for a single
           // out-of-bounds axis).
    R.Face = 4; // +Z.
    R.X = Cx;
    R.Y = Size - 1 - Cy;
  }
  return R;
}

// Fetches one of the (up to) four texels a seamless cube bilinear tap
// blends, remapping across a face edge via `femeRTRemapCubeEdgeCoords`
// above when `(X, Y)` falls outside `BaseFace`'s own bounds. `LayerBase`
// is `0` for a plain `Cube` image, or `CubeIndex * 6` for a `CubeArray`
// element (mirroring `femeCpuImageSampleCubeArrayV4F32`'s own `Layer`
// computation), so the remapped face's own array layer stays within the
// same cube array element. Sets `*Ambiguous` and returns an unspecified
// value for the corner (both-axes-out-of-bounds) case; the caller
// resolves it afterward.
__attribute__((always_inline)) static FemeRTv4f32
femeRTFetchCubeSeamlessTexel(const FemeRTImageDescriptor *Img, uint32_t Level,
                             uint32_t LayerBase, uint32_t BaseFace, int32_t X,
                             int32_t Y, int32_t Size, _Bool *Ambiguous,
                             _Bool ApplySwizzle) {
  FemeRTCubeEdgeCoords C = femeRTRemapCubeEdgeCoords(BaseFace, X, Y, Size);
  if (C.Ambiguous) {
    *Ambiguous = 1;
    FemeRTv4f32 Zero = {0.0f, 0.0f, 0.0f, 0.0f};
    return Zero;
  }
  *Ambiguous = 0;
  static const float NoBorder[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  return femeRTFetchTexel2D(Img, Level, LayerBase + C.Face, C.X, C.Y,
                           /*Sample=*/0, /*UseBorder=*/0, NoBorder,
                           ApplySwizzle);
}

// (Roadmap L125(k)) The integer-channel counterpart of
// `femeRTFetchCubeSeamlessTexel` above, for `femeCpuImageGatherCubeV4I32`
// -- identical face-edge remap via `femeRTRemapCubeEdgeCoords`, but reads
// through `femeRTFetchTexel2DI32` (no `UseBorder`/`BorderColor` operand
// to pass at all, mirroring every other `*I32` texel-fetch caller's own
// no-border-color-storage limitation -- a cube gather footprint never
// clamps to a border in the first place, so this is a non-issue here
// regardless).
__attribute__((always_inline)) static FemeRTv4i32
femeRTFetchCubeSeamlessTexelI32(const FemeRTImageDescriptor *Img,
                                uint32_t Level, uint32_t LayerBase,
                                uint32_t BaseFace, int32_t X, int32_t Y,
                                int32_t Size, _Bool *Ambiguous,
                                _Bool ApplySwizzle) {
  FemeRTCubeEdgeCoords C = femeRTRemapCubeEdgeCoords(BaseFace, X, Y, Size);
  if (C.Ambiguous) {
    *Ambiguous = 1;
    FemeRTv4i32 Zero = {0, 0, 0, 0};
    return Zero;
  }
  *Ambiguous = 0;
  return femeRTFetchTexel2DI32(Img, Level, LayerBase + C.Face, C.X, C.Y,
                               /*Sample=*/0, ApplySwizzle);
}

// The four raw (unblended) integer texel coordinates and fractional
// bilinear weights a seamless cube tap at normalized `(U, V)` needs --
// deliberately *not* reusing `femeRTComputeBilinearSupport` above, since
// that helper's own `X0`/`X1`/`Y0`/`Y1` are already address-mode-resolved
// (clamped/wrapped) by `femeRTApplyAddressMode`, leaving no way to tell
// whether a corner was originally out of `[0, Size)` bounds -- exactly
// the information `femeRTRemapCubeEdgeCoords` above needs.
typedef struct {
  int32_t X0, X1, Y0, Y1;
  float Wx, Wy;
} FemeRTCubeBilinearSupport;

__attribute__((always_inline)) static FemeRTCubeBilinearSupport
femeRTComputeCubeBilinearSupport(const FemeRTImageDescriptor *Img, float U,
                                 float V, uint32_t Level, int32_t *OutSize) {
  uint32_t LevelSize = femeRTMipExtent(Img->Width, Level); // Square faces.
  float TexelU = U * (float)LevelSize - 0.5f;
  float TexelV = V * (float)LevelSize - 0.5f;
  float FloorU = __builtin_floorf(TexelU);
  float FloorV = __builtin_floorf(TexelV);
  FemeRTCubeBilinearSupport S;
  S.Wx = TexelU - FloorU;
  S.Wy = TexelV - FloorV;
  S.X0 = (int32_t)FloorU;
  S.X1 = S.X0 + 1;
  S.Y0 = (int32_t)FloorV;
  S.Y1 = S.Y0 + 1;
  *OutSize = (int32_t)LevelSize;
  return S;
}

// Seamlessly bilinear-filters a cube(-array) image at `(U, V)` against a
// single mip level, the `LINEAR`-filter counterpart of
// `femeRTSamplePoint2D` used for `NEAREST` (which needs no seamless
// handling at all -- see `femeRTSampleFilteredCube`'s own comment).
// Mirrors `femeRTSampleLinear2D`'s own four-tap blend shape, but each tap
// remaps across a face edge via `femeRTFetchCubeSeamlessTexel` instead of
// clamping in place, and the (at most one) doubly-out-of-bounds corner
// tap is resolved by averaging the other three raw texel colors,
// mirroring VK-GL-CTS's own `getCubeLinearSamples`.
__attribute__((always_inline)) static FemeRTv4f32
femeRTSampleCubeLinearAtLevel(const FemeRTImageDescriptor *Img, uint32_t Level,
                             uint32_t LayerBase, uint32_t BaseFace, float U,
                             float V, uint32_t ReductionMode) {
  int32_t Size;
  FemeRTCubeBilinearSupport S =
      femeRTComputeCubeBilinearSupport(Img, U, V, Level, &Size);
  _Bool Amb00 = 0, Amb10 = 0, Amb01 = 0, Amb11 = 0;
  FemeRTv4f32 T00 = femeRTFetchCubeSeamlessTexel(Img, Level, LayerBase,
                                                BaseFace, S.X0, S.Y0, Size,
                                                &Amb00, /*ApplySwizzle=*/1);
  femeRTResidencyTap(Img, femeRTResidencyWeight(S.Wx));
  FemeRTv4f32 T10 = femeRTFetchCubeSeamlessTexel(Img, Level, LayerBase,
                                                BaseFace, S.X1, S.Y0, Size,
                                                &Amb10, /*ApplySwizzle=*/1);
  femeRTResidencyTap(Img, femeRTResidencyWeight(S.Wy));
  FemeRTv4f32 T01 = femeRTFetchCubeSeamlessTexel(Img, Level, LayerBase,
                                                BaseFace, S.X0, S.Y1, Size,
                                                &Amb01, /*ApplySwizzle=*/1);
  femeRTResidencyTap(Img, femeRTResidencyWeight(S.Wx) &&
                              femeRTResidencyWeight(S.Wy));
  FemeRTv4f32 T11 = femeRTFetchCubeSeamlessTexel(Img, Level, LayerBase,
                                                BaseFace, S.X1, S.Y1, Size,
                                                &Amb11, /*ApplySwizzle=*/1);
  femeRTResidencyTap(Img, 1);
  if ((Amb00 || Amb10 || Amb01 || Amb11) && ReductionMode != 1 &&
      ReductionMode != 2) {
    // Distribute the corner weight before blending to preserve HDR
    // cancellation.
    double Wx = S.Wx, Wy = S.Wy;
    double Weights[4] = {(1.0 - Wx) * (1.0 - Wy), Wx * (1.0 - Wy),
                         (1.0 - Wx) * Wy, Wx * Wy};
    uint32_t Corner = Amb00 ? 0 : Amb10 ? 1 : Amb01 ? 2 : 3;
    double SharedWeight = Weights[Corner] / 3.0;
    for (uint32_t I = 0; I < 4; ++I)
      Weights[I] = I == Corner ? 0.0 : Weights[I] + SharedWeight;
    FemeRTv4f32 Taps[4] = {T00, T10, T01, T11}, Result;
    for (uint32_t C = 0; C < 4; ++C) {
      double Value = 0.0;
      for (uint32_t I = 0; I < 4; ++I)
        Value += (double)Taps[I][C] * Weights[I];
      Result[C] = (float)Value;
    }
    return Result;
  }
  // At most one of the four taps can ever be the doubly-out-of-bounds
  // corner (a bilinear footprint spans at most a 2x2 texel square, which
  // can straddle at most one cube corner at a time).
  if (Amb00)
    T00 = (T10 + T01 + T11) * (1.0f / 3.0f);
  else if (Amb10)
    T10 = (T00 + T01 + T11) * (1.0f / 3.0f);
  else if (Amb01)
    T01 = (T00 + T10 + T11) * (1.0f / 3.0f);
  else if (Amb11)
    T11 = (T00 + T10 + T01) * (1.0f / 3.0f);
  // (Roadmap K6g) Same min/max-replaces-blend rule as `femeRTSampleLinear2D`
  // above, applied after the seamless ambiguous-corner resolution above
  // (the one real difference from the plain-2D reduction: the "corner"
  // being reduced here is already a 3-tap average when a cube edge/corner
  // forced one, matching VK-GL-CTS's own `getCubeLinearSamples` doing the
  // same ambiguous-corner resolution before either averaging or
  // reducing).
  if (ReductionMode == /*Min=*/1)
    return femeRTv4f32Min(femeRTv4f32Min(T00, T10), femeRTv4f32Min(T01, T11));
  if (ReductionMode == /*Max=*/2)
    return femeRTv4f32Max(femeRTv4f32Max(T00, T10), femeRTv4f32Max(T01, T11));
  FemeRTv4f32 Top = T00 + (T10 - T00) * S.Wx;
  FemeRTv4f32 Bottom = T01 + (T11 - T01) * S.Wx;
  return Top + (Bottom - Top) * S.Wy;
}

// The cube(-array) counterpart of `femeRTSampleFiltered2D` above,
// dispatching to the seamless `femeRTSampleCubeLinearAtLevel` for a
// `LINEAR` filter, or the ordinary (non-seamless) `femeRTSamplePoint2D`
// for `NEAREST` -- a single face's own nearest edge texel is already
// spec-correct with no cross-face blending needed (Vulkan's `NEAREST`
// filter never has a fractional footprint that could straddle a face
// edge), mirroring VK-GL-CTS's own `sampleCubeSeamlessNearest`
// short-circuit. `Samp` must already have `AddressU`/`AddressV` forced to
// `ClampToEdge` by the caller (see `femeCpuImageSampleCubeV4F32`'s own
// comment) for the `NEAREST` path's own `femeRTApplyAddressMode` call;
// the `LINEAR` path never consults `Samp->AddressU`/`AddressV` at all,
// since seamless filtering's own cross-face remapping entirely replaces
// ordinary address-mode clamping at a cube face's edge.
__attribute__((always_inline)) static FemeRTv4f32
femeRTSampleFilteredCube(const FemeRTImageDescriptor *Img,
                         const FemeRTSamplerDescriptor *Samp, float U, float V,
                         uint32_t LayerBase, uint32_t BaseFace,
                         float ClampedLod) {
  _Bool UseLinear = femeRTUseLinearFilter(ClampedLod, Samp);
  FemeRTMipTrilinearPlan MipPlan = femeRTSelectMipLevels(Img, ClampedLod);
  _Bool Trilinear = Samp->MipFilter == 1 && MipPlan.Level0 != MipPlan.Level1;
  uint32_t Level0 = Trilinear ? MipPlan.Level0 : femeRTNearestMipLevel(MipPlan);
  femeRTResidencyLevel(Img, Trilinear ? MipPlan.Frac : 0.0f, /*Upper=*/0);
  FemeRTv4f32 Lo =
      UseLinear
          ? femeRTSampleCubeLinearAtLevel(Img, Level0, LayerBase, BaseFace, U,
                                         V, Samp->ReductionMode)
          : femeRTSamplePoint2D(Img, Samp, U, V, Level0, LayerBase + BaseFace,
                                /*OffsetX=*/0, /*OffsetY=*/0);
  if (!Trilinear)
    return Lo;
  femeRTResidencyLevel(Img, MipPlan.Frac, /*Upper=*/1);
  FemeRTv4f32 Hi =
      UseLinear ? femeRTSampleCubeLinearAtLevel(Img, MipPlan.Level1, LayerBase,
                                              BaseFace, U, V,
                                              Samp->ReductionMode)
               : femeRTSamplePoint2D(Img, Samp, U, V, MipPlan.Level1,
                                     LayerBase + BaseFace, /*OffsetX=*/0,
                                     /*OffsetY=*/0);
  femeRTResidencyLevel(Img, 0.0f, /*Upper=*/0);
  if (Samp->ReductionMode == /*Min=*/1)
    return femeRTv4f32Min(Lo, Hi);
  if (Samp->ReductionMode == /*Max=*/2)
    return femeRTv4f32Max(Lo, Hi);
  return Lo + (Hi - Lo) * MipPlan.Frac;
}

// The depth-comparison counterpart of `femeRTSampleFilteredCube` above --
// mirrors `femeRTSampleCmp2DAtLevel`'s own point/bilinear split, but the
// `LINEAR` branch remaps each of the four taps across a face edge the
// same way `femeRTSampleCubeLinearAtLevel` does, applying `Samp`'s
// `CompareFunc` to each in-bounds tap *before* blending (matching
// VK-GL-CTS's own `sampleCubeSeamlessLinearCompare`, which compares each
// tap first and only then averages the three known per-tap compare
// results for a doubly-out-of-bounds corner -- not equivalent to
// averaging raw depth values and comparing once, since the compare
// function need not be linear).
__attribute__((always_inline)) static float
femeRTSampleCmpCubeAtLevel(const FemeRTImageDescriptor *Img,
                          const FemeRTSamplerDescriptor *Samp, float U,
                          float V, uint32_t LayerBase, uint32_t BaseFace,
                          uint32_t Level, float Dref, _Bool UseLinear) {
  _Bool IsFixedPointDepth = femeRTIsFixedPointDepthFormat(Img->Format);
  if (!UseLinear) { // Point (nearest): no seamless handling needed.
    uint32_t LevelSize = femeRTMipExtent(Img->Width, Level);
    int32_t X = (int32_t)__builtin_floorf(U * (float)LevelSize);
    int32_t Y = (int32_t)__builtin_floorf(V * (float)LevelSize);
    _Bool BorderX = 0, BorderY = 0;
    int32_t AddrX = femeRTApplyAddressMode(X, (int32_t)LevelSize,
                                           Samp->AddressU, &BorderX);
    int32_t AddrY = femeRTApplyAddressMode(Y, (int32_t)LevelSize,
                                           Samp->AddressV, &BorderY);
    FemeRTv4f32 T = femeRTFetchTexel2D(Img, Level, LayerBase + BaseFace,
                                      AddrX, AddrY, /*Sample=*/0,
                                      BorderX || BorderY, Samp->BorderColor,
                                      /*ApplySwizzle=*/0);
    return femeRTApplyCompare(Samp->CompareFunc, Dref, T[0], IsFixedPointDepth);
  }

  int32_t Size;
  FemeRTCubeBilinearSupport S =
      femeRTComputeCubeBilinearSupport(Img, U, V, Level, &Size);
  _Bool Amb00 = 0, Amb10 = 0, Amb01 = 0, Amb11 = 0;
  FemeRTv4f32 T00 = femeRTFetchCubeSeamlessTexel(Img, Level, LayerBase,
                                                BaseFace, S.X0, S.Y0, Size,
                                                &Amb00, /*ApplySwizzle=*/0);
  femeRTResidencyTap(Img, femeRTResidencyWeight(S.Wx));
  FemeRTv4f32 T10 = femeRTFetchCubeSeamlessTexel(Img, Level, LayerBase,
                                                BaseFace, S.X1, S.Y0, Size,
                                                &Amb10, /*ApplySwizzle=*/0);
  femeRTResidencyTap(Img, femeRTResidencyWeight(S.Wy));
  FemeRTv4f32 T01 = femeRTFetchCubeSeamlessTexel(Img, Level, LayerBase,
                                                BaseFace, S.X0, S.Y1, Size,
                                                &Amb01, /*ApplySwizzle=*/0);
  femeRTResidencyTap(Img, femeRTResidencyWeight(S.Wx) &&
                              femeRTResidencyWeight(S.Wy));
  FemeRTv4f32 T11 = femeRTFetchCubeSeamlessTexel(Img, Level, LayerBase,
                                                BaseFace, S.X1, S.Y1, Size,
                                                &Amb11, /*ApplySwizzle=*/0);
  femeRTResidencyTap(Img, 1);
  float C00 = femeRTApplyCompare(Samp->CompareFunc, Dref, T00[0], IsFixedPointDepth);
  float C10 = femeRTApplyCompare(Samp->CompareFunc, Dref, T10[0], IsFixedPointDepth);
  float C01 = femeRTApplyCompare(Samp->CompareFunc, Dref, T01[0], IsFixedPointDepth);
  float C11 = femeRTApplyCompare(Samp->CompareFunc, Dref, T11[0], IsFixedPointDepth);
  if (Amb00)
    C00 = (C10 + C01 + C11) * (1.0f / 3.0f);
  else if (Amb10)
    C10 = (C00 + C01 + C11) * (1.0f / 3.0f);
  else if (Amb01)
    C01 = (C00 + C10 + C11) * (1.0f / 3.0f);
  else if (Amb11)
    C11 = (C00 + C10 + C01) * (1.0f / 3.0f);
  float Top = C00 + (C10 - C00) * S.Wx;
  float Bottom = C01 + (C11 - C01) * S.Wx;
  return Top + (Bottom - Top) * S.Wy;
}

// (Roadmap L56) Shared by both `femeCpuImageSampleCubeV4F32` and
// `femeCpuImageSampleCubeArrayV4F32` below: an explicit-LOD sample's
// `ClampedLod` is the same simple bias-and-clamp `femeRTComputeClampedLod`
// already computes for every other shape; an implicit-LOD sample instead
// needs a real, non-always-zero LOD derived from this sample's own
// screen-space footprint -- computed by turning the caller's own raw
// direction-vector derivatives into face-local `(U, V)` derivatives
// (`femeRTComputeCubeUVDerivatives`) and feeding those into the same
// `femeRTPlanImplicitLod` a `Plain2D` implicit sample already uses
// unmodified. Before this fix, every implicit-LOD cube(-array) sample
// used the `UseExplicitLod=0` branch of `femeRTComputeClampedLod` alone,
// which always resolves to `Lod=0` (mip level 0) regardless of any real
// minification -- the actual root cause of
// `dEQP-VK.texture.filtering.cube.combinations.linear_mipmap_linear.*`'s
// 0/25 failure (confirmed via a real `deqp-vk` capture showing this
// sample path never receives the fragment stage's own screen-space
// derivatives at all, unlike `Plain2D`'s roadmap H7i path).
__attribute__((always_inline)) static float
femeRTComputeCubeClampedLod(const FemeRTImageDescriptor *Img,
                           const FemeRTSamplerDescriptor *Samp,
                           FemeRTCubeFace CF, float Lod, _Bool UseExplicitLod,
                           float DDirXdX, float DDirXdY, float DDirYdX,
                           float DDirYdY, float DDirZdX, float DDirZdY,
                           float MinLodClamp, float Bias) {
  if (UseExplicitLod)
    return femeRTComputeClampedLod(Lod, /*UseExplicitLod=*/1, Samp,
                                   MinLodClamp, Bias);
  FemeRTCubeUVDerivatives D =
      femeRTComputeCubeUVDerivatives(CF.Face, CF.RawMajor, DDirXdX, DDirXdY,
                                     DDirYdX, DDirYdY, DDirZdX, DDirZdY);
  return femeRTPlanImplicitLod(Img, Samp, D.DUdX, D.DUdY, D.DVdX, D.DVdY,
                              MinLodClamp, Bias)
      .ClampedLod;
}

// `feme.cpu.image.querylod.cube.v2f32` (roadmap H124u): `Cube`'s own
// counterpart of `femeCpuImageQueryLod2DV2F32` above -- HLSL's
// `TextureCube::CalculateLevelOfDetail`/`CalculateLevelOfDetailUnclamped`
// (`OpImageQueryLod` against a `Cube`-shaped handle). Unlike `QueryLod2D`,
// there is no face-local `(U, V)` derivative pair to consult directly:
// the caller only has the direction vector `(DirX, DirY, DirZ)` and its
// own raw screen-space derivatives, so this first selects the cube face
// the direction vector lands on (`femeRTSelectCubeFace`, the same helper
// `femeCpuImageSampleCubeV4F32` uses), then remaps those raw derivatives
// into that face's own `(U, V)` derivative pair
// (`femeRTComputeCubeUVDerivatives`, mirroring
// `femeRTComputeCubeClampedLod`'s own implicit-LOD branch above) before
// handing them to the same `femeRTComputeUnclampedQueryLod`/
// `femeRTComputeClampedQueryLevel` pair `QueryLod2D` already uses
// unmodified -- a cube face's own UV derivatives measure minification
// exactly the same way a plain 2D image's do once face selection has
// picked out which single face's texel grid is actually being sampled.
// The `<2 x float>` result's own lane convention (lane 0 clamped level,
// lane 1 raw unclamped LOD) is identical to `QueryLod2D`'s.
FemeRTv2f32 femeCpuImageQueryLodCubeV2F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float DDirXdX, float DDirXdY, float DDirYdX, float DDirYdY,
    float DDirZdX, float DDirZdY,
    _Bool Mask) asm("feme.cpu.image.querylod.cube.v2f32");

__attribute__((always_inline)) FemeRTv2f32 femeCpuImageQueryLodCubeV2F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float DDirXdX, float DDirXdY, float DDirYdX, float DDirYdY,
    float DDirZdX, float DDirZdY, _Bool Mask) {
  FemeRTv2f32 Zero = {0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u) ||
      Img.ArrayLayers < 6) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);

  FemeRTCubeFace CF = femeRTSelectCubeFace(DirX, DirY, DirZ);
  FemeRTCubeUVDerivatives D =
      femeRTComputeCubeUVDerivatives(CF.Face, CF.RawMajor, DDirXdX, DDirXdY,
                                     DDirYdX, DDirYdY, DDirZdX, DDirZdY);
  float UnclampedLod =
      femeRTComputeUnclampedQueryLod(&Img, D.DUdX, D.DUdY, D.DVdX, D.DVdY);
  // Same `-infinity` no-op `InstructionMinLod`/zero `InstructionBias`
  // convention `femeCpuImageQueryLod2DV2F32` uses -- see its own doc.
  float ClampedLod =
      femeRTComputeClampedLod(UnclampedLod,
                              /*UseExplicitLod=*/1, &Samp,
                              /*InstructionMinLod=*/-__builtin_inff(),
                              /*InstructionBias=*/0.0f);
  float ClampedLevel = femeRTComputeClampedQueryLevel(&Img, &Samp, ClampedLod);
  return (FemeRTv2f32){ClampedLevel, UnclampedLod};
}

// `feme.cpu.image.sample.cube.v4f32` (roadmap H7b-a): samples a
// `TextureCube` sampled image at direction vector `(DirX, DirY, DirZ)`,
// converted to a face index (addressed as `femeRTSamplePoint2D`/
// `femeRTSampleLinear2D`'s own `Layer` parameter) and 2D UV by
// `femeRTSelectCubeFace` above. A cube face's own edges never wrap or
// mirror across a face boundary the way a plain 2D image's row/column
// wraps -- there is no "next" face along a U/V axis -- but (roadmap L53)
// a `LINEAR`-filtered tap that falls just outside a face's own bounds
// does *not* simply clamp back onto that face's own edge texel either:
// `femeRTSampleFilteredCube` blends it with its true geometric neighbor
// across the shared cube edge instead, matching Vulkan's own
// spec-mandated default seamless cube-map filtering behaviour (see that
// function's own comment, and `femeRTRemapCubeEdgeCoords` above it).
// `DDirXdX`/`DDirXdY`/`DDirYdX`/`DDirYdY`/`DDirZdX`/`DDirZdY` (roadmap
// L56) are the caller's own screen-space partial derivatives of the
// direction vector's three components, consulted only for an
// implicit-LOD sample (`femeRTComputeCubeClampedLod` above); a caller
// with none to give (a non-fragment stage, or an explicit-LOD sample)
// passes zero constants. `Bias` (roadmap L58) is the same per-instruction
// `Bias` image operand `femeCpuImageSample2DV4F32` documents.
FemeRTv4f32 femeCpuImageSampleCubeV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float DDirXdX, float DDirXdY, float DDirYdX, float DDirYdY,
    float DDirZdX, float DDirZdY, float Lod, _Bool UseExplicitLod, float Bias,
    float MinLodClamp, _Bool Mask) asm("feme.cpu.image.sample.cube.v4f32");

__attribute__((always_inline)) static FemeRTv4f32
femeCpuImageSampleCubeV4F32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float DirX, float DirY, float DirZ, float DDirXdX, float DDirXdY,
    float DDirYdX, float DDirYdY, float DDirZdX, float DDirZdY, float Lod,
    _Bool UseExplicitLod, float Bias, float MinLodClamp, _Bool Mask) {
  FemeRTv4f32 Zero = {0.0f, 0.0f, 0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u) || Img.ArrayLayers < 6) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  Samp.AddressU = 2; // ClampToEdge -- see comment above.
  Samp.AddressV = 2;
  FemeRTCubeFace CF = femeRTSelectCubeFace(DirX, DirY, DirZ);
  float ClampedLod = femeRTComputeCubeClampedLod(
      &Img, &Samp, CF, Lod, UseExplicitLod, DDirXdX, DDirXdY, DDirYdX,
      DDirYdY, DDirZdX, DDirZdY, MinLodClamp, Bias);
  return femeRTSampleFilteredCube(&Img, &Samp, CF.U, CF.V, /*LayerBase=*/0,
                                CF.Face, ClampedLod);
}

__attribute__((always_inline)) FemeRTv4f32 femeCpuImageSampleCubeV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float DDirXdX, float DDirXdY, float DDirYdX, float DDirYdY,
    float DDirZdX, float DDirZdY, float Lod, _Bool UseExplicitLod, float Bias,
    float MinLodClamp, _Bool Mask) {
  return femeCpuImageSampleCubeV4F32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, DirX, DirY, DirZ, DDirXdX, DDirXdY, DDirYdX, DDirYdY,
      DDirZdX, DDirZdY, Lod, UseExplicitLod, Bias, MinLodClamp, Mask);
}

uint32_t femeCpuImageSampleCubeV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float DDirXdX, float DDirXdY, float DDirYdX, float DDirYdY,
    float DDirZdX, float DDirZdY, float Lod, _Bool UseExplicitLod, float Bias,
    float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.sample.cube.v4f32.status");

__attribute__((always_inline)) uint32_t femeCpuImageSampleCubeV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float DDirXdX, float DDirXdY, float DDirYdX, float DDirYdY,
    float DDirZdX, float DDirZdY, float Lod, _Bool UseExplicitLod, float Bias,
    float MinLodClamp, _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageSampleCubeV4F32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, DirX, DirY, DirZ, DDirXdX, DDirXdY, DDirYdX,
      DDirYdY, DDirZdX, DDirZdY, Lod, UseExplicitLod, Bias, MinLodClamp, Mask);
  return Ctx.Status;
}

// (Roadmap L125(b), widened by L264) The `Cube` counterpart of
// `femeCpuImageSample2DV4I32` above, for `feme.cpu.image.sample.cube.v4i32`
// -- mirrors `femeCpuImageSampleCubeV4F32`'s own face-selection/
// address-forcing/`ClampedLod` computation exactly (hence its placement
// here, after `femeRTSelectCubeFace`/`femeRTComputeCubeClampedLod`'s own
// definitions, both `static` and required by C to precede any caller),
// but simplified to a `NEAREST`-only fetch at the resulting level
// (Vulkan mandates `NEAREST` filtering/mipmapping for any `VkSampler`
// bound to an integer-format image regardless of the sampler's own
// filter/anisotropy settings). Reuses `femeRTFetchTexel2DI32` directly
// (with `CF.Face` as `Layer`) rather than `femeRTSampleFilteredCube`,
// since a `NEAREST` cube fetch needs no seamless cross-face blending at
// all (a single nearest texel is already spec-correct, mirroring
// `femeRTSampleFilteredCube`'s own `NEAREST` short-circuit to the
// non-seamless `femeRTSamplePoint2D` path) -- so, as with
// `Array2D`/`Plain3D` before it, no new low-level texel-fetch helper is
// needed here either.
FemeRTv4i32 femeCpuImageSampleCubeV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float DDirXdX, float DDirXdY, float DDirYdX, float DDirYdY,
    float DDirZdX, float DDirZdY, float Lod, _Bool UseExplicitLod, float Bias,
    float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.sample.cube.v4i32");

__attribute__((always_inline)) static FemeRTv4i32
femeCpuImageSampleCubeV4I32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float DirX, float DirY, float DirZ, float DDirXdX, float DDirXdY,
    float DDirYdX, float DDirYdY, float DDirZdX, float DDirZdY, float Lod,
    _Bool UseExplicitLod, float Bias, float MinLodClamp, _Bool Mask) {
  FemeRTv4i32 Zero = {0, 0, 0, 0};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u) || Img.ArrayLayers < 6) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  Samp.AddressU = 2; // ClampToEdge -- see femeCpuImageSampleCubeV4F32.
  Samp.AddressV = 2;
  FemeRTCubeFace CF = femeRTSelectCubeFace(DirX, DirY, DirZ);
  float ClampedLod = femeRTComputeCubeClampedLod(
      &Img, &Samp, CF, Lod, UseExplicitLod, DDirXdX, DDirXdY, DDirYdX,
      DDirYdY, DDirZdX, DDirZdY, MinLodClamp, Bias);
  FemeRTMipTrilinearPlan MipPlan = femeRTSelectMipLevels(&Img, ClampedLod);
  uint32_t Level = femeRTNearestMipLevel(MipPlan);
  uint32_t LevelWidth = femeRTMipExtent(Img.Width, Level);
  uint32_t LevelHeight = femeRTMipExtent(Img.Height, Level);
  int32_t X = (int32_t)__builtin_floorf(CF.U * (float)LevelWidth);
  int32_t Y = (int32_t)__builtin_floorf(CF.V * (float)LevelHeight);
  _Bool BorderX = 0, BorderY = 0;
  // `Samp.AddressU`/`AddressV` are forced to `ClampToEdge` (mode 2) just
  // above, which `femeRTApplyAddressMode` never treats as
  // out-of-bounds -- only `ClampToBorder` (mode 3) ever sets
  // `BorderX`/`BorderY`, so both stay `0` here unconditionally; no
  // integer border-color fallback is needed the way `Plain2D`'s/
  // `Array2D`'s/`Plain1D`'s/`Array1D`'s/`Plain3D`'s own sampler-controlled
  // address mode requires.
  int32_t AddrX = femeRTApplyAddressMode(X, (int32_t)LevelWidth,
                                         Samp.AddressU, &BorderX);
  int32_t AddrY = femeRTApplyAddressMode(Y, (int32_t)LevelHeight,
                                         Samp.AddressV, &BorderY);
  return femeRTFetchTexel2DI32(&Img, Level, /*Layer=*/CF.Face, AddrX, AddrY,
                               /*Sample=*/0, /*ApplySwizzle=*/1);
}

__attribute__((always_inline)) FemeRTv4i32 femeCpuImageSampleCubeV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float DDirXdX, float DDirXdY, float DDirYdX, float DDirYdY,
    float DDirZdX, float DDirZdY, float Lod, _Bool UseExplicitLod, float Bias,
    float MinLodClamp, _Bool Mask) {
  return femeCpuImageSampleCubeV4I32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, DirX, DirY, DirZ, DDirXdX, DDirXdY, DDirYdX, DDirYdY,
      DDirZdX, DDirZdY, Lod, UseExplicitLod, Bias, MinLodClamp, Mask);
}

uint32_t femeCpuImageSampleCubeV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float DDirXdX, float DDirXdY, float DDirYdX, float DDirYdY,
    float DDirZdX, float DDirZdY, float Lod, _Bool UseExplicitLod, float Bias,
    float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.sample.cube.v4i32.status");

__attribute__((always_inline)) uint32_t femeCpuImageSampleCubeV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float DDirXdX, float DDirXdY, float DDirYdX, float DDirYdY,
    float DDirZdX, float DDirZdY, float Lod, _Bool UseExplicitLod, float Bias,
    float MinLodClamp, _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageSampleCubeV4I32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, DirX, DirY, DirZ, DDirXdX, DDirXdY, DDirYdX,
      DDirYdY, DDirZdX, DDirZdY, Lod, UseExplicitLod, Bias, MinLodClamp, Mask);
  return Ctx.Status;
}

// `feme.cpu.image.gathercmp.cube.v4f32` (roadmap H124r): `TextureCube`
// depth-comparison gather -- SPIR-V's `OpImageDrefGather`, HLSL's
// `TextureCube::GatherCmp()`. Structurally identical to
// `femeCpuImageGatherCmp2DV4F32` (same fixed result ordering, same
// mip-level-0-only restriction), except the direction vector
// `(DirX, DirY, DirZ)` is first resolved to a face and face-local
// `(U, V)` coordinate by `femeRTSelectCubeFace` (the same helper
// `femeCpuImageSampleCubeV4F32` above uses). Roadmap L125(j): a gather
// footprint that straddles a cube face edge must remap into the
// adjacent face exactly like a seamless blended sample does -- Vulkan
// (unlike desktop GL) makes cube-map seamless filtering mandatory, and
// `dEQP-VK.glsl.texture_gather.graphics.basic.cube.*` genuinely
// exercises footprints that straddle a face edge (confirmed via a
// `filter_mode` sanity case, identity-swizzle, that failed before this
// fix and passes after). Fixed by switching from
// `femeRTComputeBilinearSupport`/`femeRTFetchTexel2D` (this row's own
// prior "clamped in place" approximation, documented above as
// unmotivated by any known CTS case -- now known to be wrong) to
// `femeRTComputeCubeBilinearSupport`/`femeRTFetchCubeSeamlessTexel`,
// the exact same seamless cross-face remap
// `femeRTSampleCubeLinearAtLevel` already uses for a blended sample,
// including its doubly-out-of-bounds corner-averaging rule -- mirroring
// VK-GL-CTS's own `TextureCubeView::gather`, which reuses its sampling
// path's own `getCubeLinearSamples` verbatim rather than a separate
// gather-specific footprint. A cube face has no sampler-controlled
// address mode to force to `ClampToEdge` any more, since
// `femeRTFetchCubeSeamlessTexel` never consults one at all (a cube
// gather footprint remaps across faces unconditionally, the same way a
// sample does).
FemeRTv4f32 femeCpuImageGatherCmpCubeV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float Dref,
    _Bool Mask) asm("feme.cpu.image.gathercmp.cube.v4f32");

// The shared body of the `TextureCube`/`TextureCubeArray` depth-comparison
// gathers: \p LayerBase is the first of the six faces of the selected cube.
__attribute__((always_inline)) static FemeRTv4f32
femeRTGatherCmpCubeAt(const FemeRTImageDescriptor *Img,
                      const FemeRTSamplerDescriptor *Samp, uint32_t LayerBase,
                      float DirX, float DirY, float DirZ, float Dref) {
  FemeRTCubeFace CF = femeRTSelectCubeFace(DirX, DirY, DirZ);
  _Bool IsFixedPointDepth = femeRTIsFixedPointDepthFormat(Img->Format);
  int32_t Size;
  FemeRTCubeBilinearSupport S =
      femeRTComputeCubeBilinearSupport(Img, CF.U, CF.V, /*Level=*/0, &Size);
  _Bool Amb00 = 0, Amb10 = 0, Amb01 = 0, Amb11 = 0;
  FemeRTv4f32 T00 = femeRTFetchCubeSeamlessTexel(
      Img, /*Level=*/0, LayerBase, CF.Face, S.X0, S.Y0, Size, &Amb00,
      /*ApplySwizzle=*/0);
  femeRTResidencyTap(Img, femeRTResidencyWeight(S.Wx));
  FemeRTv4f32 T10 = femeRTFetchCubeSeamlessTexel(
      Img, /*Level=*/0, LayerBase, CF.Face, S.X1, S.Y0, Size, &Amb10,
      /*ApplySwizzle=*/0);
  femeRTResidencyTap(Img, femeRTResidencyWeight(S.Wy));
  FemeRTv4f32 T01 = femeRTFetchCubeSeamlessTexel(
      Img, /*Level=*/0, LayerBase, CF.Face, S.X0, S.Y1, Size, &Amb01,
      /*ApplySwizzle=*/0);
  femeRTResidencyTap(Img, femeRTResidencyWeight(S.Wx) &&
                              femeRTResidencyWeight(S.Wy));
  FemeRTv4f32 T11 = femeRTFetchCubeSeamlessTexel(
      Img, /*Level=*/0, LayerBase, CF.Face, S.X1, S.Y1, Size, &Amb11,
      /*ApplySwizzle=*/0);
  femeRTResidencyTap(Img, 1);
  // At most one of the four taps can ever be the doubly-out-of-bounds
  // corner -- see femeRTSampleCubeLinearAtLevel's own identical comment.
  if (Amb00)
    T00 = (T10 + T01 + T11) * (1.0f / 3.0f);
  else if (Amb10)
    T10 = (T00 + T01 + T11) * (1.0f / 3.0f);
  else if (Amb01)
    T01 = (T00 + T10 + T11) * (1.0f / 3.0f);
  else if (Amb11)
    T11 = (T00 + T10 + T01) * (1.0f / 3.0f);
  FemeRTv4f32 Result;
  Result[0] =
      femeRTApplyCompare(Samp->CompareFunc, Dref, T01[0], IsFixedPointDepth);
  Result[1] =
      femeRTApplyCompare(Samp->CompareFunc, Dref, T11[0], IsFixedPointDepth);
  Result[2] =
      femeRTApplyCompare(Samp->CompareFunc, Dref, T10[0], IsFixedPointDepth);
  Result[3] =
      femeRTApplyCompare(Samp->CompareFunc, Dref, T00[0], IsFixedPointDepth);
  return Result;
}

// The shared body of the `TextureCube`/`TextureCubeArray` depth-comparison
// gathers: \p LayerBase is the first of the six faces of the selected cube.
__attribute__((always_inline)) static FemeRTv4f32
femeCpuImageGatherCmpCubeV4F32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float DirX, float DirY, float DirZ, float Dref, _Bool Mask) {
  FemeRTv4f32 Zero = {0.0f, 0.0f, 0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u) ||
      Img.ArrayLayers < 6) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  return femeRTGatherCmpCubeAt(&Img, &Samp, /*LayerBase=*/0, DirX, DirY, DirZ,
                               Dref);
}

__attribute__((always_inline)) FemeRTv4f32 femeCpuImageGatherCmpCubeV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float Dref, _Bool Mask) {
  return femeCpuImageGatherCmpCubeV4F32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, DirX, DirY, DirZ, Dref, Mask);
}

uint32_t femeCpuImageGatherCmpCubeV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float Dref,
    _Bool Mask) asm("feme.cpu.image.gathercmp.cube.v4f32.status");

__attribute__((always_inline)) uint32_t femeCpuImageGatherCmpCubeV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float Dref, _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageGatherCmpCubeV4F32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, DirX, DirY, DirZ, Dref, Mask);
  return Ctx.Status;
}

// `feme.cpu.image.gathercmp.cubearray.v4f32`: the `TextureCubeArray`
// counterpart of `femeCpuImageGatherCmpCubeV4F32` above. `ArrayLayer`
// selects a cube element (rounded to nearest and clamped, as
// `femeCpuImageSampleCubeArrayV4F32` does) whose six faces the footprint
// then remaps across seamlessly.
FemeRTv4f32 femeCpuImageGatherCmpCubeArrayV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float ArrayLayer, float Dref,
    _Bool Mask) asm("feme.cpu.image.gathercmp.cubearray.v4f32");

__attribute__((always_inline)) static FemeRTv4f32
femeCpuImageGatherCmpCubeArrayV4F32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float DirX, float DirY, float DirZ, float ArrayLayer, float Dref,
    _Bool Mask) {
  FemeRTv4f32 Zero = {0.0f, 0.0f, 0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u) ||
      Img.ArrayLayers < 6) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  uint32_t CubeIndex = femeRTRoundClampLayer(Img.ArrayLayers / 6, ArrayLayer);
  return femeRTGatherCmpCubeAt(&Img, &Samp, /*LayerBase=*/CubeIndex * 6, DirX,
                               DirY, DirZ, Dref);
}

__attribute__((always_inline)) FemeRTv4f32 femeCpuImageGatherCmpCubeArrayV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float ArrayLayer, float Dref, _Bool Mask) {
  return femeCpuImageGatherCmpCubeArrayV4F32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, DirX, DirY, DirZ, ArrayLayer, Dref, Mask);
}

uint32_t femeCpuImageGatherCmpCubeArrayV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float ArrayLayer, float Dref,
    _Bool Mask) asm("feme.cpu.image.gathercmp.cubearray.v4f32.status");

__attribute__((always_inline)) uint32_t
femeCpuImageGatherCmpCubeArrayV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float ArrayLayer, float Dref, _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageGatherCmpCubeArrayV4F32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, DirX, DirY, DirZ, ArrayLayer, Dref, Mask);
  return Ctx.Status;
}

// `feme.cpu.image.gather.cube.v4f32` (roadmap H124r): `TextureCube`
// non-depth-comparison gather -- SPIR-V's `OpImageGather`, HLSL's
// `TextureCube::Gather{,Red,Green,Blue,Alpha}()`. Structurally identical
// to `femeCpuImageGatherCmpCubeV4F32` above (same face-selection/
// seamless cross-face footprint/result ordering/mip-level-0-only
// restriction, including roadmap L125(j)'s own seamless-remap fix), but
// each result component is one of the four sampled texel's own
// `Component` channel (0=R, 1=G, 2=B, 3=A), never a depth comparison --
// mirroring `femeCpuImageGather2DV4F32`'s own relationship to
// `femeCpuImageGatherCmp2DV4F32`. `SamplerIndex`'s own descriptor is
// loaded (SPIR-V's `OpImageGather` always carries a sampled-image
// operand) but otherwise unused, since `femeRTFetchCubeSeamlessTexel`
// consults neither an address mode (a cube gather footprint always
// remaps across faces, never clamps/wraps/borders) nor a border color
// (a cube has none).
FemeRTv4f32 femeCpuImageGatherCubeV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, int32_t Component,
    _Bool Mask) asm("feme.cpu.image.gather.cube.v4f32");

// The shared body of the `TextureCube`/`TextureCubeArray` floating-point
// gathers:
// \p LayerBase is the first of the six faces of the selected cube.
__attribute__((always_inline)) static FemeRTv4f32
femeRTGatherCubeV4F32At(const FemeRTImageDescriptor *Img, uint32_t LayerBase,
                        float DirX, float DirY, float DirZ, int32_t Component) {
  FemeRTCubeFace CF = femeRTSelectCubeFace(DirX, DirY, DirZ);
  uint32_t Chan = (uint32_t)Component > 3u ? 3u : (uint32_t)Component;
  int32_t Size;
  FemeRTCubeBilinearSupport S =
      femeRTComputeCubeBilinearSupport(Img, CF.U, CF.V, /*Level=*/0, &Size);
  _Bool Amb00 = 0, Amb10 = 0, Amb01 = 0, Amb11 = 0;
  // Roadmap L125(g)/L125(j): each gathered neighbor is swizzled before
  // `Chan` selects from it, and its footprint is remapped seamlessly
  // across a cube face edge instead of being clamped in place.
  FemeRTv4f32 T00 = femeRTFetchCubeSeamlessTexel(
      Img, /*Level=*/0, LayerBase, CF.Face, S.X0, S.Y0, Size, &Amb00,
      /*ApplySwizzle=*/1);
  femeRTResidencyTap(Img, femeRTResidencyWeight(S.Wx));
  FemeRTv4f32 T10 = femeRTFetchCubeSeamlessTexel(
      Img, /*Level=*/0, LayerBase, CF.Face, S.X1, S.Y0, Size, &Amb10,
      /*ApplySwizzle=*/1);
  femeRTResidencyTap(Img, femeRTResidencyWeight(S.Wy));
  FemeRTv4f32 T01 = femeRTFetchCubeSeamlessTexel(
      Img, /*Level=*/0, LayerBase, CF.Face, S.X0, S.Y1, Size, &Amb01,
      /*ApplySwizzle=*/1);
  femeRTResidencyTap(Img, femeRTResidencyWeight(S.Wx) &&
                              femeRTResidencyWeight(S.Wy));
  FemeRTv4f32 T11 = femeRTFetchCubeSeamlessTexel(
      Img, /*Level=*/0, LayerBase, CF.Face, S.X1, S.Y1, Size, &Amb11,
      /*ApplySwizzle=*/1);
  femeRTResidencyTap(Img, 1);
  // At most one of the four taps can ever be the doubly-out-of-bounds
  // corner -- see femeRTSampleCubeLinearAtLevel's own identical comment.
  if (Amb00)
    T00 = (T10 + T01 + T11) * (1.0f / 3.0f);
  else if (Amb10)
    T10 = (T00 + T01 + T11) * (1.0f / 3.0f);
  else if (Amb01)
    T01 = (T00 + T10 + T11) * (1.0f / 3.0f);
  else if (Amb11)
    T11 = (T00 + T10 + T01) * (1.0f / 3.0f);
  FemeRTv4f32 Result;
  Result[0] = T01[Chan];
  Result[1] = T11[Chan];
  Result[2] = T10[Chan];
  Result[3] = T00[Chan];
  return Result;
}

// The shared body of the `TextureCube`/`TextureCubeArray` floating-point
// gathers:
// \p LayerBase is the first of the six faces of the selected cube.
__attribute__((always_inline)) static FemeRTv4f32
femeCpuImageGatherCubeV4F32Impl(FemeRTResidencyCtx *femeRTResidency,
                                const FemeRTImageDescriptor *ImageHeap,
                                uint32_t ImageHeapCount,
                                const FemeRTSamplerDescriptor *SamplerHeap,
                                uint32_t SamplerHeapCount, uint32_t ImageIndex,
                                uint32_t SamplerIndex, float DirX, float DirY,
                                float DirZ, int32_t Component, _Bool Mask) {
  FemeRTv4f32 Zero = {0.0f, 0.0f, 0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u) ||
      Img.ArrayLayers < 6) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  (void)Samp; // See doc comment above.
  return femeRTGatherCubeV4F32At(&Img, /*LayerBase=*/0, DirX, DirY, DirZ,
                                 Component);
}

__attribute__((always_inline)) FemeRTv4f32 femeCpuImageGatherCubeV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, int32_t Component, _Bool Mask) {
  return femeCpuImageGatherCubeV4F32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, DirX, DirY, DirZ, Component, Mask);
}

uint32_t femeCpuImageGatherCubeV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, int32_t Component,
    _Bool Mask) asm("feme.cpu.image.gather.cube.v4f32.status");

__attribute__((always_inline)) uint32_t femeCpuImageGatherCubeV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, int32_t Component, _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageGatherCubeV4F32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, DirX, DirY, DirZ, Component, Mask);
  return Ctx.Status;
}

// `feme.cpu.image.gather.cubearray.v4f32`: the `TextureCubeArray` counterpart
// of `femeCpuImageGatherCubeV4F32` above. `ArrayLayer` selects a cube element
// (rounded to nearest and clamped) whose six faces the footprint then remaps
// across seamlessly.
FemeRTv4f32 femeCpuImageGatherCubeArrayV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float ArrayLayer, int32_t Component,
    _Bool Mask) asm("feme.cpu.image.gather.cubearray.v4f32");

__attribute__((always_inline)) static FemeRTv4f32
femeCpuImageGatherCubeArrayV4F32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float DirX, float DirY, float DirZ, float ArrayLayer, int32_t Component,
    _Bool Mask) {
  FemeRTv4f32 Zero = {0.0f, 0.0f, 0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u) ||
      Img.ArrayLayers < 6) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  (void)Samp;
  uint32_t CubeIndex = femeRTRoundClampLayer(Img.ArrayLayers / 6, ArrayLayer);
  return femeRTGatherCubeV4F32At(&Img, /*LayerBase=*/CubeIndex * 6, DirX, DirY,
                                 DirZ, Component);
}

__attribute__((always_inline)) FemeRTv4f32 femeCpuImageGatherCubeArrayV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float ArrayLayer, int32_t Component, _Bool Mask) {
  return femeCpuImageGatherCubeArrayV4F32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, DirX, DirY, DirZ, ArrayLayer, Component, Mask);
}

uint32_t femeCpuImageGatherCubeArrayV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float ArrayLayer, int32_t Component,
    _Bool Mask) asm("feme.cpu.image.gather.cubearray.v4f32.status");

__attribute__((always_inline)) uint32_t femeCpuImageGatherCubeArrayV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float ArrayLayer, int32_t Component, _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageGatherCubeArrayV4F32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, DirX, DirY, DirZ, ArrayLayer, Component, Mask);
  return Ctx.Status;
}

// `feme.cpu.image.gather.cube.v4i32` (roadmap L125(k)): the
// integer-channel counterpart of `femeCpuImageGatherCubeV4F32` above --
// identical seamless-cross-face footprint/result-ordering structure (see
// that function's own doc comment), but each tap reads through
// `femeRTFetchCubeSeamlessTexelI32` and returns `<4 x i32>`. The
// doubly-out-of-bounds corner tap is still resolved by averaging the
// other three raw texel values, using integer division here instead of
// a `1.0f / 3.0f` float multiply.
FemeRTv4i32 femeCpuImageGatherCubeV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, int32_t Component,
    _Bool Mask) asm("feme.cpu.image.gather.cube.v4i32");

// The shared body of the `TextureCube`/`TextureCubeArray` integer gathers:
// \p LayerBase is the first of the six faces of the selected cube.
__attribute__((always_inline)) static FemeRTv4i32
femeRTGatherCubeV4I32At(const FemeRTImageDescriptor *Img, uint32_t LayerBase,
                        float DirX, float DirY, float DirZ, int32_t Component) {
  FemeRTCubeFace CF = femeRTSelectCubeFace(DirX, DirY, DirZ);
  uint32_t Chan = (uint32_t)Component > 3u ? 3u : (uint32_t)Component;
  int32_t Size;
  FemeRTCubeBilinearSupport S =
      femeRTComputeCubeBilinearSupport(Img, CF.U, CF.V, /*Level=*/0, &Size);
  _Bool Amb00 = 0, Amb10 = 0, Amb01 = 0, Amb11 = 0;
  FemeRTv4i32 T00 = femeRTFetchCubeSeamlessTexelI32(
      Img, /*Level=*/0, LayerBase, CF.Face, S.X0, S.Y0, Size, &Amb00,
      /*ApplySwizzle=*/1);
  femeRTResidencyTap(Img, femeRTResidencyWeight(S.Wx));
  FemeRTv4i32 T10 = femeRTFetchCubeSeamlessTexelI32(
      Img, /*Level=*/0, LayerBase, CF.Face, S.X1, S.Y0, Size, &Amb10,
      /*ApplySwizzle=*/1);
  femeRTResidencyTap(Img, femeRTResidencyWeight(S.Wy));
  FemeRTv4i32 T01 = femeRTFetchCubeSeamlessTexelI32(
      Img, /*Level=*/0, LayerBase, CF.Face, S.X0, S.Y1, Size, &Amb01,
      /*ApplySwizzle=*/1);
  femeRTResidencyTap(Img, femeRTResidencyWeight(S.Wx) &&
                              femeRTResidencyWeight(S.Wy));
  FemeRTv4i32 T11 = femeRTFetchCubeSeamlessTexelI32(
      Img, /*Level=*/0, LayerBase, CF.Face, S.X1, S.Y1, Size, &Amb11,
      /*ApplySwizzle=*/1);
  femeRTResidencyTap(Img, 1);
  // At most one of the four taps can ever be the doubly-out-of-bounds
  // corner -- see femeRTSampleCubeLinearAtLevel's own identical comment.
  if (Amb00)
    T00 = (T10 + T01 + T11) / 3;
  else if (Amb10)
    T10 = (T00 + T01 + T11) / 3;
  else if (Amb01)
    T01 = (T00 + T10 + T11) / 3;
  else if (Amb11)
    T11 = (T00 + T10 + T01) / 3;
  FemeRTv4i32 Result;
  Result[0] = T01[Chan];
  Result[1] = T11[Chan];
  Result[2] = T10[Chan];
  Result[3] = T00[Chan];
  return Result;
}

// The shared body of the `TextureCube`/`TextureCubeArray` integer gathers:
// \p LayerBase is the first of the six faces of the selected cube.
__attribute__((always_inline)) static FemeRTv4i32
femeCpuImageGatherCubeV4I32Impl(FemeRTResidencyCtx *femeRTResidency,
                                const FemeRTImageDescriptor *ImageHeap,
                                uint32_t ImageHeapCount,
                                const FemeRTSamplerDescriptor *SamplerHeap,
                                uint32_t SamplerHeapCount, uint32_t ImageIndex,
                                uint32_t SamplerIndex, float DirX, float DirY,
                                float DirZ, int32_t Component, _Bool Mask) {
  FemeRTv4i32 Zero = {0, 0, 0, 0};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u) ||
      Img.ArrayLayers < 6) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  (void)Samp; // See femeCpuImageGatherCubeV4F32's own doc comment.
  return femeRTGatherCubeV4I32At(&Img, /*LayerBase=*/0, DirX, DirY, DirZ,
                                 Component);
}

__attribute__((always_inline)) FemeRTv4i32 femeCpuImageGatherCubeV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, int32_t Component, _Bool Mask) {
  return femeCpuImageGatherCubeV4I32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, DirX, DirY, DirZ, Component, Mask);
}

uint32_t femeCpuImageGatherCubeV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, int32_t Component,
    _Bool Mask) asm("feme.cpu.image.gather.cube.v4i32.status");

__attribute__((always_inline)) uint32_t femeCpuImageGatherCubeV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, int32_t Component, _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageGatherCubeV4I32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, DirX, DirY, DirZ, Component, Mask);
  return Ctx.Status;
}

// `feme.cpu.image.gather.cubearray.v4i32`: the `TextureCubeArray` counterpart
// of `femeCpuImageGatherCubeV4I32` above. `ArrayLayer` selects a cube element
// (rounded to nearest and clamped) whose six faces the footprint then remaps
// across seamlessly.
FemeRTv4i32 femeCpuImageGatherCubeArrayV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float ArrayLayer, int32_t Component,
    _Bool Mask) asm("feme.cpu.image.gather.cubearray.v4i32");

__attribute__((always_inline)) static FemeRTv4i32
femeCpuImageGatherCubeArrayV4I32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float DirX, float DirY, float DirZ, float ArrayLayer, int32_t Component,
    _Bool Mask) {
  FemeRTv4i32 Zero = {0, 0, 0, 0};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u) ||
      Img.ArrayLayers < 6) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  (void)Samp;
  uint32_t CubeIndex = femeRTRoundClampLayer(Img.ArrayLayers / 6, ArrayLayer);
  return femeRTGatherCubeV4I32At(&Img, /*LayerBase=*/CubeIndex * 6, DirX, DirY,
                                 DirZ, Component);
}

__attribute__((always_inline)) FemeRTv4i32 femeCpuImageGatherCubeArrayV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float ArrayLayer, int32_t Component, _Bool Mask) {
  return femeCpuImageGatherCubeArrayV4I32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, DirX, DirY, DirZ, ArrayLayer, Component, Mask);
}

uint32_t femeCpuImageGatherCubeArrayV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float ArrayLayer, int32_t Component,
    _Bool Mask) asm("feme.cpu.image.gather.cubearray.v4i32.status");

__attribute__((always_inline)) uint32_t femeCpuImageGatherCubeArrayV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float ArrayLayer, int32_t Component, _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageGatherCubeArrayV4I32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, DirX, DirY, DirZ, ArrayLayer, Component, Mask);
  return Ctx.Status;
}

// `feme.cpu.image.sample.cubearray.v4f32` (roadmap H7b-a): the
// `TextureCubeArray` counterpart of `feme.cpu.image.sample.cube.v4f32`
// above, adding `ArrayLayer` (SPIR-V's own arrayed-cube coordinate
// convention: a float selecting which six-layer cube element of the
// array, rounded to nearest and clamped by `femeRTRoundClampLayer`).
// `Img.ArrayLayers` is the whole array's own total layer count (roadmap
// H7b's own descriptor materialization already reports this, e.g. 12 for
// a two-element cube array); dividing by 6 recovers the number of
// selectable cube elements. `Bias`/`MinLodClamp` (roadmap L60(a)) mirror
// `femeCpuImageSampleCubeV4F32`'s own `Bias`/`MinLodClamp` parameters --
// before this fix, this entry point always passed a hardcoded
// `MinLodClamp=-inf`/`Bias=0.0f` no-op pair to
// `femeRTComputeCubeClampedLod`, silently dropping any real bias/clamp a
// caller supplied.
FemeRTv4f32 femeCpuImageSampleCubeArrayV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float DDirXdX, float DDirXdY, float DDirYdX, float DDirYdY,
    float DDirZdX, float DDirZdY, float ArrayLayer, float Lod,
    _Bool UseExplicitLod, float Bias, float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.sample.cubearray.v4f32");

__attribute__((always_inline)) static FemeRTv4f32
femeCpuImageSampleCubeArrayV4F32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float DirX, float DirY, float DirZ, float DDirXdX, float DDirXdY,
    float DDirYdX, float DDirYdY, float DDirZdX, float DDirZdY,
    float ArrayLayer, float Lod, _Bool UseExplicitLod, float Bias,
    float MinLodClamp, _Bool Mask) {
  FemeRTv4f32 Zero = {0.0f, 0.0f, 0.0f, 0.0f};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u) || Img.ArrayLayers < 6)
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  Samp.AddressU = 2; // ClampToEdge -- see femeCpuImageSampleCubeV4F32.
  Samp.AddressV = 2;
  FemeRTCubeFace CF = femeRTSelectCubeFace(DirX, DirY, DirZ);
  float ClampedLod = femeRTComputeCubeClampedLod(
      &Img, &Samp, CF, Lod, UseExplicitLod, DDirXdX, DDirXdY, DDirYdX,
      DDirYdY, DDirZdX, DDirZdY, MinLodClamp, Bias);
  uint32_t NumCubes = Img.ArrayLayers / 6;
  uint32_t CubeIndex = femeRTRoundClampLayer(NumCubes, ArrayLayer);
  return femeRTSampleFilteredCube(&Img, &Samp, CF.U, CF.V,
                                /*LayerBase=*/CubeIndex * 6, CF.Face,
                                ClampedLod);
}

__attribute__((always_inline)) FemeRTv4f32 femeCpuImageSampleCubeArrayV4F32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float DDirXdX, float DDirXdY, float DDirYdX, float DDirYdY,
    float DDirZdX, float DDirZdY, float ArrayLayer, float Lod,
    _Bool UseExplicitLod, float Bias, float MinLodClamp, _Bool Mask) {
  return femeCpuImageSampleCubeArrayV4F32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, DirX, DirY, DirZ, DDirXdX, DDirXdY, DDirYdX, DDirYdY,
      DDirZdX, DDirZdY, ArrayLayer, Lod, UseExplicitLod, Bias, MinLodClamp,
      Mask);
}

uint32_t femeCpuImageSampleCubeArrayV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float DDirXdX, float DDirXdY, float DDirYdX, float DDirYdY,
    float DDirZdX, float DDirZdY, float ArrayLayer, float Lod,
    _Bool UseExplicitLod, float Bias, float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.sample.cubearray.v4f32.status");

__attribute__((always_inline)) uint32_t femeCpuImageSampleCubeArrayV4F32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float DDirXdX, float DDirXdY, float DDirYdX, float DDirYdY,
    float DDirZdX, float DDirZdY, float ArrayLayer, float Lod,
    _Bool UseExplicitLod, float Bias, float MinLodClamp, _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageSampleCubeArrayV4F32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, DirX, DirY, DirZ, DDirXdX, DDirXdY, DDirYdX,
      DDirYdY, DDirZdX, DDirZdY, ArrayLayer, Lod, UseExplicitLod, Bias,
      MinLodClamp, Mask);
  return Ctx.Status;
}

// (Roadmap L125(b), widened by L264) The `CubeArray` counterpart of
// `femeCpuImageSampleCubeV4I32` above, for
// `feme.cpu.image.sample.cubearray.v4i32` -- mirrors
// `femeCpuImageSampleCubeArrayV4F32`'s own relationship to
// `femeCpuImageSampleCubeV4F32` immediately above: adds a float
// `ArrayLayer` operand, rounded to nearest and clamped to a valid cube
// element via the same `femeRTRoundClampLayer` helper, then folded into
// `femeRTFetchTexel2DI32`'s own `Layer` as `CubeIndex * 6 + CF.Face`
// (mirroring `femeRTSampleFilteredCube`'s own identical `LayerBase +
// BaseFace` addition for its `NEAREST` path). Otherwise identical to
// `femeCpuImageSampleCubeV4I32`: forced `ClampToEdge` addressing (so no
// border-color fallback branch), and a direct `femeRTFetchTexel2DI32`
// point-sample (no seamless cross-face blending needed for `NEAREST`).
FemeRTv4i32 femeCpuImageSampleCubeArrayV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float DDirXdX, float DDirXdY, float DDirYdX, float DDirYdY,
    float DDirZdX, float DDirZdY, float ArrayLayer, float Lod,
    _Bool UseExplicitLod, float Bias, float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.sample.cubearray.v4i32");

__attribute__((always_inline)) static FemeRTv4i32
femeCpuImageSampleCubeArrayV4I32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float DirX, float DirY, float DirZ, float DDirXdX, float DDirXdY,
    float DDirYdX, float DDirYdY, float DDirZdX, float DDirZdY,
    float ArrayLayer, float Lod, _Bool UseExplicitLod, float Bias,
    float MinLodClamp, _Bool Mask) {
  FemeRTv4i32 Zero = {0, 0, 0, 0};
  if (!Mask)
    return Zero;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u) || Img.ArrayLayers < 6) // FEME_IMAGE_SAMPLED.
    return Zero;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  Samp.AddressU = 2; // ClampToEdge -- see femeCpuImageSampleCubeV4F32.
  Samp.AddressV = 2;
  FemeRTCubeFace CF = femeRTSelectCubeFace(DirX, DirY, DirZ);
  float ClampedLod = femeRTComputeCubeClampedLod(
      &Img, &Samp, CF, Lod, UseExplicitLod, DDirXdX, DDirXdY, DDirYdX,
      DDirYdY, DDirZdX, DDirZdY, MinLodClamp, Bias);
  uint32_t NumCubes = Img.ArrayLayers / 6;
  uint32_t CubeIndex = femeRTRoundClampLayer(NumCubes, ArrayLayer);
  FemeRTMipTrilinearPlan MipPlan = femeRTSelectMipLevels(&Img, ClampedLod);
  uint32_t Level = femeRTNearestMipLevel(MipPlan);
  uint32_t LevelWidth = femeRTMipExtent(Img.Width, Level);
  uint32_t LevelHeight = femeRTMipExtent(Img.Height, Level);
  int32_t X = (int32_t)__builtin_floorf(CF.U * (float)LevelWidth);
  int32_t Y = (int32_t)__builtin_floorf(CF.V * (float)LevelHeight);
  _Bool BorderX = 0, BorderY = 0;
  // `Samp.AddressU`/`AddressV` are forced to `ClampToEdge` (mode 2) just
  // above, which `femeRTApplyAddressMode` never treats as
  // out-of-bounds -- see `femeCpuImageSampleCubeV4I32`'s own identical
  // comment.
  int32_t AddrX = femeRTApplyAddressMode(X, (int32_t)LevelWidth,
                                         Samp.AddressU, &BorderX);
  int32_t AddrY = femeRTApplyAddressMode(Y, (int32_t)LevelHeight,
                                         Samp.AddressV, &BorderY);
  return femeRTFetchTexel2DI32(&Img, Level, /*Layer=*/CubeIndex * 6 + CF.Face,
                               AddrX, AddrY, /*Sample=*/0,
                               /*ApplySwizzle=*/1);
}

__attribute__((always_inline)) FemeRTv4i32 femeCpuImageSampleCubeArrayV4I32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float DDirXdX, float DDirXdY, float DDirYdX, float DDirYdY,
    float DDirZdX, float DDirZdY, float ArrayLayer, float Lod,
    _Bool UseExplicitLod, float Bias, float MinLodClamp, _Bool Mask) {
  return femeCpuImageSampleCubeArrayV4I32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, DirX, DirY, DirZ, DDirXdX, DDirXdY, DDirYdX, DDirYdY,
      DDirZdX, DDirZdY, ArrayLayer, Lod, UseExplicitLod, Bias, MinLodClamp,
      Mask);
}

uint32_t femeCpuImageSampleCubeArrayV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float DDirXdX, float DDirXdY, float DDirYdX, float DDirYdY,
    float DDirZdX, float DDirZdY, float ArrayLayer, float Lod,
    _Bool UseExplicitLod, float Bias, float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.sample.cubearray.v4i32.status");

__attribute__((always_inline)) uint32_t femeCpuImageSampleCubeArrayV4I32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float DDirXdX, float DDirXdY, float DDirYdX, float DDirYdY,
    float DDirZdX, float DDirZdY, float ArrayLayer, float Lod,
    _Bool UseExplicitLod, float Bias, float MinLodClamp, _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageSampleCubeArrayV4I32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, DirX, DirY, DirZ, DDirXdX, DDirXdY, DDirYdX,
      DDirYdY, DDirZdX, DDirZdY, ArrayLayer, Lod, UseExplicitLod, Bias,
      MinLodClamp, Mask);
  return Ctx.Status;
}

// `feme.cpu.image.samplecmp.cube.f32` (roadmap L48): the `TextureCube`
// counterpart of `feme.cpu.image.samplecmp.2d.f32` above, converting the
// direction vector `(DirX, DirY, DirZ)` to a face index and 2D UV via
// `femeRTSelectCubeFace` (below `femeCpuImageSampleCubeV4F32`, reused
// verbatim -- a shadow sampler's own cube-face selection has no
// depth-comparison-specific twist). `femeRTSampleCmpCubeAtLevel` (roadmap
// L53) applies the same seamless cross-face blending to a `LINEAR`
// comparison tap that `femeRTSampleFilteredCube` applies to an ordinary
// color one -- see that function's own comment. `MinLodClamp` (roadmap
// L52(c)) mirrors `femeCpuImageSampleCmp2DF32`'s own new `MinLod` clamp
// operand. `DDirXdX`/`DDirXdY`/`DDirYdX`/`DDirYdY`/`DDirZdX`/`DDirZdY`
// (roadmap L66(h)) mirror `femeCpuImageSampleCubeV4F32`'s own identically-
// named screen-space direction-vector derivative operands, fed through
// the same `femeRTComputeCubeClampedLod` helper that already turns them
// into a real, derivative-driven implicit LOD for an ordinary cube
// sample -- before this fix, an implicit-LOD `Cube` depth-comparison
// sample always called `femeRTComputeClampedLod` directly, which always
// resolves to `Lod=0` (mip level 0) regardless of any real minification,
// the same root cause `femeRTComputeCubeClampedLod`'s own doc describes
// for `femeCpuImageSampleCubeV4F32`'s pre-L56 bug. A caller with no real
// derivatives to give (a non-fragment stage, or an explicit-LOD sample)
// passes six zero constants, which `femeRTComputeCubeClampedLod`
// provably still resolves to `Lod=0` for the same reason a Plain2D
// all-zero `Grad` degenerates to the same always-level-0 result.
float femeCpuImageSampleCmpCubeF32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float DDirXdX, float DDirXdY, float DDirYdX, float DDirYdY,
    float DDirZdX, float DDirZdY, float Lod, _Bool UseExplicitLod, float Dref,
    float Bias, float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.samplecmp.cube.f32");

__attribute__((always_inline)) static float femeCpuImageSampleCmpCubeF32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float DirX, float DirY, float DirZ, float DDirXdX, float DDirXdY,
    float DDirYdX, float DDirYdY, float DDirZdX, float DDirZdY, float Lod,
    _Bool UseExplicitLod, float Dref, float Bias, float MinLodClamp,
    _Bool Mask) {
  if (!Mask)
    return 0.0f;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u) || Img.ArrayLayers < 6)
    return 0.0f;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  Samp.AddressU = 2; // ClampToEdge -- see femeCpuImageSampleCubeV4F32.
  Samp.AddressV = 2;
  FemeRTCubeFace CF = femeRTSelectCubeFace(DirX, DirY, DirZ);
  float ClampedLod = femeRTComputeCubeClampedLod(
      &Img, &Samp, CF, Lod, UseExplicitLod, DDirXdX, DDirXdY, DDirYdX, DDirYdY,
      DDirZdX, DDirZdY, MinLodClamp, Bias);
  _Bool UseLinear = femeRTUseLinearFilter(ClampedLod, &Samp);
  FemeRTMipTrilinearPlan MipPlan = femeRTSelectMipLevels(&Img, ClampedLod);
  _Bool Trilinear = Samp.MipFilter == 1 && MipPlan.Level0 != MipPlan.Level1;
  uint32_t Level0 = Trilinear ? MipPlan.Level0 : femeRTNearestMipLevel(MipPlan);
  femeRTResidencyLevel(&Img, Trilinear ? MipPlan.Frac : 0.0f, /*Upper=*/0);
  float Lo = femeRTSampleCmpCubeAtLevel(&Img, &Samp, CF.U, CF.V,
                                       /*LayerBase=*/0, CF.Face, Level0, Dref,
                                       UseLinear);
  if (!Trilinear)
    return Lo;
  femeRTResidencyLevel(&Img, MipPlan.Frac, /*Upper=*/1);
  float Hi = femeRTSampleCmpCubeAtLevel(&Img, &Samp, CF.U, CF.V,
                                       /*LayerBase=*/0, CF.Face,
                                       MipPlan.Level1, Dref, UseLinear);
  femeRTResidencyLevel(&Img, 0.0f, /*Upper=*/0);
  return Lo + (Hi - Lo) * MipPlan.Frac;
}

__attribute__((always_inline)) float femeCpuImageSampleCmpCubeF32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float DDirXdX, float DDirXdY, float DDirYdX, float DDirYdY,
    float DDirZdX, float DDirZdY, float Lod, _Bool UseExplicitLod, float Dref,
    float Bias, float MinLodClamp, _Bool Mask) {
  return femeCpuImageSampleCmpCubeF32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, DirX, DirY, DirZ, DDirXdX, DDirXdY, DDirYdX, DDirYdY,
      DDirZdX, DDirZdY, Lod, UseExplicitLod, Dref, Bias, MinLodClamp, Mask);
}

uint32_t femeCpuImageSampleCmpCubeF32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float DDirXdX, float DDirXdY, float DDirYdX, float DDirYdY,
    float DDirZdX, float DDirZdY, float Lod, _Bool UseExplicitLod, float Dref,
    float Bias, float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.samplecmp.cube.f32.status");

__attribute__((always_inline)) uint32_t femeCpuImageSampleCmpCubeF32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float DDirXdX, float DDirXdY, float DDirYdX, float DDirYdY,
    float DDirZdX, float DDirZdY, float Lod, _Bool UseExplicitLod, float Dref,
    float Bias, float MinLodClamp, _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageSampleCmpCubeF32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, DirX, DirY, DirZ, DDirXdX, DDirXdY, DDirYdX,
      DDirYdY, DDirZdX, DDirZdY, Lod, UseExplicitLod, Dref, Bias, MinLodClamp,
      Mask);
  return Ctx.Status;
}

// `feme.cpu.image.samplecmp.cubearray.f32` (roadmap L48): the
// `TextureCubeArray` counterpart of `feme.cpu.image.samplecmp.cube.f32`
// above, adding `ArrayLayer` the same way `femeCpuImageSampleCubeArrayV4F32`
// adds it to `femeCpuImageSampleCubeV4F32`. `MinLodClamp` (roadmap
// L52(c)) mirrors `femeCpuImageSampleCmpCubeF32`'s own new `MinLod` clamp
// operand. `DDirXdX`/`DDirXdY`/`DDirYdX`/`DDirYdY`/`DDirZdX`/`DDirZdY`
// (roadmap L66(i)) mirror `femeCpuImageSampleCmpCubeF32`'s own
// identically-named screen-space direction-vector derivative operands
// (roadmap L66(h)), fed through the same `femeRTComputeCubeClampedLod`
// helper `femeCpuImageSampleCubeArrayV4F32` already uses for an ordinary
// cube-array sample -- before this fix, an implicit-LOD `CubeArray`
// depth-comparison sample always called `femeRTComputeClampedLod`
// directly, the same always-level-0 bug `femeCpuImageSampleCmpCubeF32`'s
// own doc describes for its pre-L66(h) state. A caller with no real
// derivatives to give (a non-fragment stage, or an explicit-LOD sample)
// passes six zero constants, which `femeRTComputeCubeClampedLod` provably
// still resolves to `Lod=0` for the same reason a Cube all-zero `Grad`
// degenerates to the same always-level-0 result.
float femeCpuImageSampleCmpCubeArrayF32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float DDirXdX, float DDirXdY, float DDirYdX, float DDirYdY,
    float DDirZdX, float DDirZdY, float ArrayLayer, float Lod,
    _Bool UseExplicitLod, float Dref, float Bias, float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.samplecmp.cubearray.f32");

__attribute__((always_inline)) static float
femeCpuImageSampleCmpCubeArrayF32Impl(
    FemeRTResidencyCtx *femeRTResidency, const FemeRTImageDescriptor *ImageHeap,
    uint32_t ImageHeapCount, const FemeRTSamplerDescriptor *SamplerHeap,
    uint32_t SamplerHeapCount, uint32_t ImageIndex, uint32_t SamplerIndex,
    float DirX, float DirY, float DirZ, float DDirXdX, float DDirXdY,
    float DDirYdX, float DDirYdY, float DDirZdX, float DDirZdY,
    float ArrayLayer, float Lod, _Bool UseExplicitLod, float Dref, float Bias,
    float MinLodClamp, _Bool Mask) {
  if (!Mask)
    return 0.0f;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  if (!Img.Data || !(Img.Flags & 1u) || Img.ArrayLayers < 6)
    return 0.0f;
  FemeRTSamplerDescriptor Samp =
      femeRTLoadSamplerDescriptor(SamplerHeap, SamplerHeapCount, SamplerIndex);
  Samp.AddressU = 2; // ClampToEdge -- see femeCpuImageSampleCubeV4F32.
  Samp.AddressV = 2;
  FemeRTCubeFace CF = femeRTSelectCubeFace(DirX, DirY, DirZ);
  float ClampedLod = femeRTComputeCubeClampedLod(
      &Img, &Samp, CF, Lod, UseExplicitLod, DDirXdX, DDirXdY, DDirYdX, DDirYdY,
      DDirZdX, DDirZdY, MinLodClamp, Bias);
  _Bool UseLinear = femeRTUseLinearFilter(ClampedLod, &Samp);
  FemeRTMipTrilinearPlan MipPlan = femeRTSelectMipLevels(&Img, ClampedLod);
  _Bool Trilinear = Samp.MipFilter == 1 && MipPlan.Level0 != MipPlan.Level1;
  uint32_t Level0 = Trilinear ? MipPlan.Level0 : femeRTNearestMipLevel(MipPlan);
  uint32_t NumCubes = Img.ArrayLayers / 6;
  uint32_t CubeIndex = femeRTRoundClampLayer(NumCubes, ArrayLayer);
  femeRTResidencyLevel(&Img, Trilinear ? MipPlan.Frac : 0.0f, /*Upper=*/0);
  float Lo = femeRTSampleCmpCubeAtLevel(&Img, &Samp, CF.U, CF.V,
                                       /*LayerBase=*/CubeIndex * 6, CF.Face,
                                       Level0, Dref, UseLinear);
  if (!Trilinear)
    return Lo;
  femeRTResidencyLevel(&Img, MipPlan.Frac, /*Upper=*/1);
  float Hi = femeRTSampleCmpCubeAtLevel(&Img, &Samp, CF.U, CF.V,
                                       /*LayerBase=*/CubeIndex * 6, CF.Face,
                                       MipPlan.Level1, Dref, UseLinear);
  femeRTResidencyLevel(&Img, 0.0f, /*Upper=*/0);
  return Lo + (Hi - Lo) * MipPlan.Frac;
}

__attribute__((always_inline)) float femeCpuImageSampleCmpCubeArrayF32(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float DDirXdX, float DDirXdY, float DDirYdX, float DDirYdY,
    float DDirZdX, float DDirZdY, float ArrayLayer, float Lod,
    _Bool UseExplicitLod, float Dref, float Bias, float MinLodClamp,
    _Bool Mask) {
  return femeCpuImageSampleCmpCubeArrayF32Impl(
      0, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount, ImageIndex,
      SamplerIndex, DirX, DirY, DirZ, DDirXdX, DDirXdY, DDirYdX, DDirYdY,
      DDirZdX, DDirZdY, ArrayLayer, Lod, UseExplicitLod, Dref, Bias,
      MinLodClamp, Mask);
}

uint32_t femeCpuImageSampleCmpCubeArrayF32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float DDirXdX, float DDirXdY, float DDirYdX, float DDirYdY,
    float DDirZdX, float DDirZdY, float ArrayLayer, float Lod,
    _Bool UseExplicitLod, float Dref, float Bias, float MinLodClamp,
    _Bool Mask) asm("feme.cpu.image.samplecmp.cubearray.f32.status");

__attribute__((always_inline)) uint32_t femeCpuImageSampleCmpCubeArrayF32Status(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    const FemeRTSamplerDescriptor *SamplerHeap, uint32_t SamplerHeapCount,
    uint32_t ImageIndex, uint32_t SamplerIndex, float DirX, float DirY,
    float DirZ, float DDirXdX, float DDirXdY, float DDirYdX, float DDirYdY,
    float DDirZdX, float DDirZdY, float ArrayLayer, float Lod,
    _Bool UseExplicitLod, float Dref, float Bias, float MinLodClamp,
    _Bool Mask) {
  FemeRTResidencyCtx Ctx = {0, ~0u, 0, 0};
  (void)femeCpuImageSampleCmpCubeArrayF32Impl(
      &Ctx, ImageHeap, ImageHeapCount, SamplerHeap, SamplerHeapCount,
      ImageIndex, SamplerIndex, DirX, DirY, DirZ, DDirXdX, DDirXdY, DDirYdX,
      DDirYdY, DDirZdX, DDirZdY, ArrayLayer, Lod, UseExplicitLod, Dref, Bias,
      MinLodClamp, Mask);
  return Ctx.Status;
}

// SM 6.6 64-bit typed atomics (`InterlockedAdd` and friends on
// `RWTexture*<uint64_t>`/`RWBuffer<uint64_t>` bound to an 8-byte
// `R32G32_UINT`/`R32G32_SINT` view). Unlike the 32-bit helpers these address
// an 8-byte texel and share one entry point per family, selecting the
// operation (and, for images, the shape) through constant operands that fold
// away once the helper is inlined.
__attribute__((always_inline)) static int64_t
femeRTAtomicApplyI64(int64_t *Addr, uint32_t Op, int64_t Value) {
  switch (Op) {
  case 0:
    return __atomic_fetch_add(Addr, Value, __ATOMIC_SEQ_CST);
  case 1:
    return __atomic_fetch_sub(Addr, Value, __ATOMIC_SEQ_CST);
  case 2:
    return __atomic_fetch_and(Addr, Value, __ATOMIC_SEQ_CST);
  case 3:
    return __atomic_fetch_or(Addr, Value, __ATOMIC_SEQ_CST);
  case 4:
    return __atomic_fetch_xor(Addr, Value, __ATOMIC_SEQ_CST);
  case 5:
    return __atomic_fetch_max(Addr, Value, __ATOMIC_SEQ_CST);
  case 6:
    return __atomic_fetch_min(Addr, Value, __ATOMIC_SEQ_CST);
  case 7:
    return (int64_t)__atomic_fetch_max((uint64_t *)Addr, (uint64_t)Value,
                                       __ATOMIC_SEQ_CST);
  case 8:
    return (int64_t)__atomic_fetch_min((uint64_t *)Addr, (uint64_t)Value,
                                       __ATOMIC_SEQ_CST);
  default:
    return __atomic_exchange_n(Addr, Value, __ATOMIC_SEQ_CST);
  }
}

__attribute__((always_inline)) static int64_t
femeRTAtomicCompareExchangeI64(int64_t *Addr, int64_t Comparator,
                               int64_t Value) {
  int64_t Expected = Comparator;
  __atomic_compare_exchange_n(Addr, &Expected, Value, /*weak=*/0,
                              __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
  return Expected;
}

// Shape: 0 = 1D (x), 1 = 1D array (x, layer), 2 = 2D (x, y), 3 = 2D array
// (x, y, layer), 4 = 3D (x, y, z); always mip 0.
__attribute__((always_inline)) static int64_t *
femeRTAtomicTexelAddressI64(const FemeRTImageDescriptor *Img, uint32_t Shape,
                            int32_t X, int32_t Y, int32_t Z) {
  uint32_t Layer = 0;
  if (Shape == 0) {
    Y = 0;
  } else if (Shape == 1) {
    Layer = (uint32_t)Y;
    Y = 0;
  } else if (Shape == 3) {
    Layer = (uint32_t)Z;
  }
  if (!Img->Data || Img->MipLayoutCount == 0 ||
      (Shape != 4 && Layer >= Img->ArrayLayers))
    return (int64_t *)0;
  if (X < 0 || Y < 0 || (uint32_t)X >= Img->Width || (uint32_t)Y >= Img->Height)
    return (int64_t *)0;
  if (Shape == 4) {
    if (Z < 0 || (uint32_t)Z >= Img->Depth)
      return (int64_t *)0;
    Layer = femeRTImageDepthCoordinate(Img, 0, Z);
    if (Layer == UINT32_MAX)
      return (int64_t *)0;
  }
  uint64_t ElemSize = femeRTImageFormatElementSize(Img->Format);
  if (ElemSize != sizeof(int64_t))
    return (int64_t *)0;
  const FemeRTImageSubresourceLayout *Layout = &Img->MipLayouts[0];
  uint64_t Offset = Layout->Offset + (uint64_t)Layer * Layout->SlicePitch +
                    (uint64_t)Y * Layout->RowPitch + (uint64_t)X * ElemSize;
  if (Offset + ElemSize > Img->SizeInBytes ||
      !femeRTValidateResourceAccess(Img->AccessGuard, Offset, ElemSize, 0))
    return (int64_t *)0;
  return (int64_t *)((unsigned char *)Img->Data + Offset);
}

int64_t
femeCpuImageAtomicRMWI64(const FemeRTImageDescriptor *ImageHeap,
                         uint32_t ImageHeapCount, uint32_t ImageIndex,
                         int32_t X, int32_t Y, int32_t Z, uint32_t Shape,
                         uint32_t Op, int64_t Value,
                         _Bool Mask) asm("feme.cpu.image.atomic.rmw.i64");

__attribute__((always_inline)) int64_t femeCpuImageAtomicRMWI64(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, uint32_t Shape,
    uint32_t Op, int64_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int64_t *Addr = femeRTAtomicTexelAddressI64(&Img, Shape, X, Y, Z);
  if (!Addr)
    return 0;
  return femeRTAtomicApplyI64(Addr, Op, Value);
}

int64_t femeCpuImageAtomicCompareExchangeI64(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, uint32_t Shape,
    int64_t Comparator, int64_t Value,
    _Bool Mask) asm("feme.cpu.image.atomic.compare_exchange.i64");

__attribute__((always_inline)) int64_t femeCpuImageAtomicCompareExchangeI64(
    const FemeRTImageDescriptor *ImageHeap, uint32_t ImageHeapCount,
    uint32_t ImageIndex, int32_t X, int32_t Y, int32_t Z, uint32_t Shape,
    int64_t Comparator, int64_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  FemeRTImageDescriptor Img =
      femeRTLoadImageDescriptor(ImageHeap, ImageHeapCount, ImageIndex);
  int64_t *Addr = femeRTAtomicTexelAddressI64(&Img, Shape, X, Y, Z);
  if (!Addr)
    return 0;
  return femeRTAtomicCompareExchangeI64(Addr, Comparator, Value);
}

__attribute__((always_inline)) static int64_t *
femeRTAtomicResourceAddressI64(const FemeRTDescriptor *Heap, uint32_t HeapCount,
                               uint32_t DescriptorIndex,
                               uint64_t ElementIndex) {
  FemeRTLoaded Desc = femeRTLoadDescriptor(Heap, HeapCount, DescriptorIndex);
  uint64_t ElemSize = femeRTImageFormatElementSize(Desc.Format);
  if (ElemSize != sizeof(int64_t))
    return (int64_t *)0;
  uint64_t ByteOffset = ElementIndex * ElemSize;
  _Bool AccessOK = femeRTCheckTypedAccess(Desc, ElementIndex, ElemSize);
  _Bool IsUAV = (Desc.Flags & 1u) != 0; // FEME_DESCRIPTOR_UAV.
  if (!(AccessOK && IsUAV &&
        femeRTValidateBufferAccess(Desc, ByteOffset, ElemSize, 0)))
    return (int64_t *)0;
  return (int64_t *)((unsigned char *)Desc.Data + ByteOffset);
}

#define FEME_RT_ATOMIC_TYPED_I64(Name, Suffix, Op)                             \
  int64_t femeCpuResourceAtomic##Name##TypedI64(                               \
      const FemeRTDescriptor *Heap, uint32_t HeapCount,                        \
      uint32_t DescriptorIndex, uint64_t ElementIndex, int64_t Value,          \
      _Bool Mask) asm("feme.cpu.resource.atomic." Suffix ".typed.i64");        \
  __attribute__((always_inline)) int64_t                                       \
  femeCpuResourceAtomic##Name##TypedI64(                                       \
      const FemeRTDescriptor *Heap, uint32_t HeapCount,                        \
      uint32_t DescriptorIndex, uint64_t ElementIndex, int64_t Value,          \
      _Bool Mask) {                                                            \
    if (!Mask)                                                                 \
      return 0;                                                                \
    int64_t *Addr = femeRTAtomicResourceAddressI64(                            \
        Heap, HeapCount, DescriptorIndex, ElementIndex);                       \
    if (!Addr)                                                                 \
      return 0;                                                                \
    return femeRTAtomicApplyI64(Addr, Op, Value);                              \
  }

FEME_RT_ATOMIC_TYPED_I64(Add, "add", 0)
FEME_RT_ATOMIC_TYPED_I64(Sub, "sub", 1)
FEME_RT_ATOMIC_TYPED_I64(And, "and", 2)
FEME_RT_ATOMIC_TYPED_I64(Or, "or", 3)
FEME_RT_ATOMIC_TYPED_I64(Xor, "xor", 4)
FEME_RT_ATOMIC_TYPED_I64(SMax, "smax", 5)
FEME_RT_ATOMIC_TYPED_I64(SMin, "smin", 6)
FEME_RT_ATOMIC_TYPED_I64(UMax, "umax", 7)
FEME_RT_ATOMIC_TYPED_I64(UMin, "umin", 8)
FEME_RT_ATOMIC_TYPED_I64(Exchange, "exchange", 9)
#undef FEME_RT_ATOMIC_TYPED_I64

int64_t femeCpuResourceAtomicCompareExchangeTypedI64(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, int64_t Comparator, int64_t Value,
    _Bool Mask) asm("feme.cpu.resource.atomic.compare_exchange.typed.i64");

__attribute__((always_inline)) int64_t
femeCpuResourceAtomicCompareExchangeTypedI64(
    const FemeRTDescriptor *Heap, uint32_t HeapCount, uint32_t DescriptorIndex,
    uint64_t ElementIndex, int64_t Comparator, int64_t Value, _Bool Mask) {
  if (!Mask)
    return 0;
  int64_t *Addr = femeRTAtomicResourceAddressI64(Heap, HeapCount,
                                                 DescriptorIndex, ElementIndex);
  if (!Addr)
    return 0;
  return femeRTAtomicCompareExchangeI64(Addr, Comparator, Value);
}

//===----------------------------------------------------------------------===//
// Linear algebra (SM 6.10 LinAlg; "Linear algebra" in
// feme/docs/FeMeCPUDesign.md)
//===----------------------------------------------------------------------===//
//
// `feme::cpu::LinAlgLoweringPass` gives every LinAlg matrix value its own
// storage: W lanes of S 32-bit slots, lane L's slots at `Base + L * S`. A
// float element (F32, F16 or F8) holds its f32 value, an integer element its
// sign- or zero-extended value. A thread-scope matrix keeps its M x N
// elements row-major in each lane; a wave- or group-scope matrix is spread
// over the wave the way stock WARP spreads it (see `femeRTLACoord`).
//
// The `feme.cpu.rt.linalg.*` entry points each process a whole wave:
// `feme::cpu::SIMDizePass` spills every per-lane operand into a W-element
// array of 32-bit values (a vector operand into one W-element row per
// component) and passes `Mask`, the lanes executing the operation, last
// but one. Thread-scope operations run only the masked lanes. Wave- and
// group-scope operations are collective: they run for every lane whenever
// any lane executes them, except that a store or accumulation writes only
// the executing lanes' elements, as stock WARP's exec-masked stores do.
//
// The scalar conversion, f8 and matrix-multiply helpers are generic over a
// `FemeRTLAMat` description so that other matrix front ends (e.g. SPIR-V
// cooperative matrices) can share them. The entry points are `noinline`:
// every operand that could specialize them is already a runtime value.

#pragma STDC FP_CONTRACT OFF

enum {
  FemeRTLAI16 = 2,
  FemeRTLAU16 = 3,
  FemeRTLAI32 = 4,
  FemeRTLAU32 = 5,
  FemeRTLAF16 = 8,
  FemeRTLAF32 = 9,
  FemeRTLAPackedS8 = 17,
  FemeRTLAPackedU8 = 18,
  FemeRTLAI8 = 19,
  FemeRTLAU8 = 20,
  FemeRTLAF8E4M3 = 21,
  FemeRTLAF8E5M2 = 22,
};

enum { FemeRTLAUseA = 0 };

enum {
  FemeRTLALayoutRow = 0,
  FemeRTLALayoutCol = 1,
  FemeRTLALayoutMulOpt = 2,
  FemeRTLALayoutMulOptT = 3,
  FemeRTLALayoutOuterOpt = 4,
  FemeRTLALayoutOuterOptT = 5,
};

// How a scalar's 32 bits are read: an f32, or a signed or unsigned integer.
enum {
  FemeRTLAKindFloat = 0,
  FemeRTLAKindSigned = 1,
  FemeRTLAKindUnsigned = 2
};

// One matrix type at one wave width. `Desc` packs the component type, use
// and scope into its low 32 bits (8 bits each) and M and N into its high 32
// bits (16 bits each). `Per` is a wave- or group-scope matrix's rows (use A)
// or columns (use B and accumulator) per lane.
typedef struct {
  uint32_t Comp, Use, Scope, M, N, S, Per, W;
} FemeRTLAMat;

__attribute__((always_inline)) static FemeRTLAMat femeRTLADecode(uint64_t Desc,
                                                                 uint32_t W) {
  FemeRTLAMat X;
  X.Comp = (uint32_t)Desc & 0xFFu;
  X.Use = ((uint32_t)Desc >> 8) & 0xFFu;
  X.Scope = ((uint32_t)Desc >> 16) & 0xFFu;
  X.M = (uint32_t)(Desc >> 32) & 0xFFFFu;
  X.N = (uint32_t)(Desc >> 48) & 0xFFFFu;
  X.W = W;
  if (!X.Scope) {
    X.Per = 0;
    X.S = X.M * X.N;
  } else if (X.Use == FemeRTLAUseA) {
    X.Per = (X.M + W - 1) / W;
    X.S = X.Per * X.N;
  } else {
    X.Per = (X.N + W - 1) / W;
    X.S = X.M * X.Per;
  }
  return X;
}

__attribute__((always_inline)) static uint32_t femeRTLAAsBits(float F) {
  uint32_t B;
  __builtin_memcpy(&B, &F, sizeof(B));
  return B;
}

__attribute__((always_inline)) static float femeRTLAAsFloat(uint32_t B) {
  float F;
  __builtin_memcpy(&F, &B, sizeof(F));
  return F;
}

__attribute__((always_inline)) static _Bool femeRTLAIsFloat(uint32_t Comp) {
  return Comp == FemeRTLAF16 || Comp == FemeRTLAF32 || Comp == FemeRTLAF8E4M3 ||
         Comp == FemeRTLAF8E5M2;
}

__attribute__((always_inline)) static _Bool femeRTLAIsF8(uint32_t Comp) {
  return Comp == FemeRTLAF8E4M3 || Comp == FemeRTLAF8E5M2;
}

__attribute__((always_inline)) static _Bool femeRTLAIsSigned(uint32_t Comp) {
  return Comp == FemeRTLAI16 || Comp == FemeRTLAI32 ||
         Comp == FemeRTLAPackedS8 || Comp == FemeRTLAI8;
}

__attribute__((always_inline)) static _Bool femeRTLAIs8Bit(uint32_t Comp) {
  return Comp == FemeRTLAPackedS8 || Comp == FemeRTLAPackedU8 ||
         Comp == FemeRTLAI8 || Comp == FemeRTLAU8;
}

__attribute__((always_inline)) static uint32_t femeRTLAKind(uint32_t Comp) {
  return femeRTLAIsFloat(Comp)    ? FemeRTLAKindFloat
         : femeRTLAIsSigned(Comp) ? FemeRTLAKindSigned
                                  : FemeRTLAKindUnsigned;
}

// log2 of an element's bytes in memory. Stock WARP stores f8 matrices as
// f16 in memory.
__attribute__((always_inline)) static uint32_t
femeRTLABytesLog2(uint32_t Comp) {
  if (femeRTLAIs8Bit(Comp))
    return 0;
  if (Comp == FemeRTLAI16 || Comp == FemeRTLAU16 || Comp == FemeRTLAF16 ||
      femeRTLAIsF8(Comp))
    return 1;
  return 2;
}

// f32 to f16 bits, rounding to nearest even. A NaN keeps its sign and
// folds its f32 fraction into the f16 one the way stock WARP narrows floats.
__attribute__((always_inline)) static uint16_t femeRTLAF32ToF16(float F) {
  uint32_t B = femeRTLAAsBits(F);
  if ((B & 0x7FFFFFFFu) > 0x7F800000u) {
    uint32_t Frac = B & 0x7FFFFFu, Fold = Frac | Frac >> 13 | Frac >> 3;
    return (uint16_t)(((B >> 16) & 0x8000u) | 0x7C00u | (Fold & 0x3FFu));
  }
  return femeRTFloatToHalf(F);
}

__attribute__((always_inline)) static uint32_t femeRTLAQuantizeF16(uint32_t B) {
  return femeRTLAAsBits(
      femeRTHalfToFloat(femeRTLAF32ToF16(femeRTLAAsFloat(B))));
}

// An 8-bit float (E4M3FN or E5M2) in the low byte of `Byte` as f32 bits.
__attribute__((always_inline)) static uint32_t femeRTLAF8ToF32(uint32_t Byte,
                                                               _Bool E5M2) {
  Byte &= 0xFFu;
  if (E5M2)
    // E5M2 is the high byte of an f16 with the same exponent bias.
    return femeRTLAAsBits(femeRTHalfToFloat((uint16_t)(Byte << 8)));
  uint32_t Sign = (Byte & 0x80u) << 24;
  uint32_t Abs = Byte & 0x7Fu;
  if (Abs == 0x7Fu)
    return Sign | 0x7FFFFFFFu; // E4M3FN's only NaN encoding.
  uint32_t Exp = Abs >> 3, Frac = Abs & 7u;
  if (!Exp)
    return Sign | femeRTLAAsBits((float)Frac * (1.0f / 512.0f));
  return Sign | ((Exp + 120u) << 23) | (Frac << 20);
}

// f32 bits to an 8-bit float, rounding to nearest even. E4M3FN has no
// infinity: overflow (including infinity) saturates to +/-448 and NaN
// becomes 0x7F. E5M2 overflow rounds to its largest finite value below the
// midpoint to the next binade and to infinity from there, and NaN keeps a
// payload folded from the f32 fraction.
__attribute__((always_inline)) static uint32_t femeRTLAF32ToF8(uint32_t Bits,
                                                               _Bool E5M2) {
  uint32_t Sign = (Bits >> 24) & 0x80u;
  uint32_t Abs = Bits & 0x7FFFFFFFu;
  uint32_t FracBits = E5M2 ? 2 : 3;
  uint32_t Bias = E5M2 ? 15 : 7;
  if (Abs > 0x7F800000u) {
    if (!E5M2)
      return Sign | 0x7Fu;
    uint32_t Frac = Abs & 0x7FFFFFu, Fold = Frac;
    for (uint32_t Shift = 21; Shift; Shift -= 2)
      Fold |= Frac >> Shift;
    return Sign | 0x7Cu | (Fold & 3u);
  }
  // 448.0f (E4M3FN) and 57344.0f (E5M2): the largest finite values.
  uint32_t MaxBits = E5M2 ? 0x47600000u : 0x43E00000u;
  if (Abs > MaxBits) {
    if (!E5M2)
      return Sign | 0x7Eu;
    // 61440.0f is the midpoint between 57344 and 65536.
    return Sign | (Abs >= 0x47700000u ? 0x7Cu : 0x7Bu);
  }
  // The smallest normal: 2^-6 (E4M3FN) or 2^-14 (E5M2).
  uint32_t MinNormBits = E5M2 ? 0x38800000u : 0x3C800000u;
  if (Abs >= MinNormBits) {
    uint32_t Shift = 23 - FracBits;
    uint32_t N = (Abs >> Shift) - ((127u - Bias) << FracBits);
    uint32_t Rest = Abs & ((1u << Shift) - 1u);
    uint32_t HalfWay = 1u << (Shift - 1);
    if (Rest > HalfWay || (Rest == HalfWay && (N & 1u)))
      ++N;
    return Sign | N;
  }
  // A denormal counts units of the smallest denormal, 2^-9 or 2^-16; the
  // scaled value is exact in f32 and below 2^FracBits.
  float Scaled = femeRTLAAsFloat(Abs) * (E5M2 ? 65536.0f : 512.0f);
  return Sign | (uint32_t)__builtin_rintf(Scaled);
}

// `cvtps2dq`: round to nearest even, with NaN and out-of-range values
// becoming INT32_MIN.
__attribute__((always_inline)) static int32_t femeRTLAF32ToI32(float F) {
  if (!(F >= -2147483648.0f && F < 2147483648.0f))
    return (int32_t)0x80000000u;
  return (int32_t)__builtin_rintf(F);
}

// Converts one scalar of kind `SrcKind` to component type `Dst` as stock
// WARP's LinAlg conversions do. A float result is f32 bits (any f16
// quantization is the caller's); a float source saturates to an integer
// destination's range (NaN becomes 0) and rounds to nearest even; an integer
// source saturates to the destination's range, from a signed or an
// unsigned source.
__attribute__((always_inline)) static uint32_t
femeRTLAConvertScalar(uint32_t Bits, uint32_t SrcKind, uint32_t Dst) {
  if (femeRTLAIsFloat(Dst)) {
    if (SrcKind == FemeRTLAKindFloat)
      return Bits;
    return femeRTLAAsBits(SrcKind == FemeRTLAKindSigned ? (float)(int32_t)Bits
                                                        : (float)Bits);
  }
  if (SrcKind == FemeRTLAKindFloat) {
    float F = femeRTLAAsFloat(Bits);
    if (F != F)
      return 0;
    float Lo, Hi;
    switch (Dst) {
    case FemeRTLAI8:
    case FemeRTLAPackedS8:
      Lo = -128.0f, Hi = 127.0f;
      break;
    case FemeRTLAU8:
    case FemeRTLAPackedU8:
      Lo = 0.0f, Hi = 255.0f;
      break;
    case FemeRTLAI16:
      Lo = -32768.0f, Hi = 32767.0f;
      break;
    case FemeRTLAU16:
      Lo = 0.0f, Hi = 65535.0f;
      break;
    case FemeRTLAI32:
      // (float)INT32_MAX is 2^31, which `cvtps2dq` turns into INT32_MIN.
      Lo = -2147483648.0f, Hi = 2147483648.0f;
      break;
    default:
      return (uint32_t)femeRTLAF32ToI32(F);
    }
    F = F < Lo ? Lo : F > Hi ? Hi : F;
    return (uint32_t)femeRTLAF32ToI32(F);
  }
  if (SrcKind == FemeRTLAKindSigned) {
    int32_t V = (int32_t)Bits, Lo, Hi;
    switch (Dst) {
    case FemeRTLAI8:
    case FemeRTLAPackedS8:
      Lo = -128, Hi = 127;
      break;
    case FemeRTLAU8:
    case FemeRTLAPackedU8:
      Lo = 0, Hi = 255;
      break;
    case FemeRTLAI16:
      Lo = -32768, Hi = 32767;
      break;
    case FemeRTLAU16:
      Lo = 0, Hi = 65535;
      break;
    case FemeRTLAU32:
      Lo = 0, Hi = 2147483647;
      break;
    default:
      return Bits;
    }
    return (uint32_t)(V < Lo ? Lo : V > Hi ? Hi : V);
  }
  uint32_t Hi;
  switch (Dst) {
  case FemeRTLAI8:
  case FemeRTLAPackedS8:
    Hi = 127;
    break;
  case FemeRTLAU8:
  case FemeRTLAPackedU8:
    Hi = 255;
    break;
  case FemeRTLAI16:
    Hi = 32767;
    break;
  case FemeRTLAU16:
    Hi = 65535;
    break;
  case FemeRTLAI32:
    Hi = 2147483647u;
    break;
  default:
    return Bits;
  }
  return Bits > Hi ? Hi : Bits;
}

// A scalar of kind `Kind` as a float, or as a (wrapping) integer.
__attribute__((always_inline)) static float femeRTLAToFloat(uint32_t Bits,
                                                            uint32_t Kind) {
  return Kind == FemeRTLAKindFloat    ? femeRTLAAsFloat(Bits)
         : Kind == FemeRTLAKindSigned ? (float)(int32_t)Bits
                                      : (float)Bits;
}

__attribute__((always_inline)) static uint32_t femeRTLAToInt(uint32_t Bits,
                                                             uint32_t Kind) {
  return Kind == FemeRTLAKindFloat
             ? (uint32_t)femeRTLAF32ToI32(femeRTLAAsFloat(Bits))
             : Bits;
}

// A memory element's raw bits (zero-extended) as a slot value, and back.
__attribute__((always_inline)) static uint32_t
femeRTLAUnpackElement(uint32_t Comp, uint32_t Raw) {
  switch (Comp) {
  case FemeRTLAF16:
  case FemeRTLAF8E4M3:
  case FemeRTLAF8E5M2:
    return femeRTLAAsBits(femeRTHalfToFloat((uint16_t)Raw));
  case FemeRTLAI16:
    return (uint32_t)(int32_t)(int16_t)Raw;
  case FemeRTLAU16:
    return Raw & 0xFFFFu;
  case FemeRTLAI8:
  case FemeRTLAPackedS8:
    return (uint32_t)(int32_t)(int8_t)Raw;
  case FemeRTLAU8:
  case FemeRTLAPackedU8:
    return Raw & 0xFFu;
  default:
    return Raw;
  }
}

__attribute__((always_inline)) static uint32_t
femeRTLAPackElement(uint32_t Comp, uint32_t V) {
  if (Comp == FemeRTLAF16 || femeRTLAIsF8(Comp))
    return femeRTLAF32ToF16(femeRTLAAsFloat(V));
  return V;
}

// The (row, column) slot `I` of lane `Lane` holds. A use-A matrix spreads
// its rows over the lanes (slot I is column I / Per, row Lane + (I % Per) *
// W); a use-B or accumulator matrix spreads its columns (slot I is row I /
// Per, column Lane + (I % Per) * W). Rows or columns past M or N are padding
// slots, which loads and stores still address like stock WARP's.
__attribute__((always_inline)) static void
femeRTLACoord(const FemeRTLAMat *X, uint32_t Lane, uint32_t I, uint32_t *Row,
              uint32_t *Col) {
  if (!X->Scope) {
    *Row = I / X->N;
    *Col = I % X->N;
  } else if (X->Use == FemeRTLAUseA) {
    *Col = I / X->Per;
    *Row = Lane + (I % X->Per) * X->W;
  } else {
    *Row = I / X->Per;
    *Col = Lane + (I % X->Per) * X->W;
  }
}

// The slot (`Lane * S + slot`) holding element (Row, Col), or UINT32_MAX
// when no slot does. `Lane` is only used for a thread-scope matrix.
__attribute__((always_inline)) static uint32_t
femeRTLALocate(const FemeRTLAMat *X, uint32_t Lane, uint32_t Row,
               uint32_t Col) {
  uint32_t OwnerLane, Slot;
  if (!X->Scope) {
    if (Row >= X->M || Col >= X->N)
      return UINT32_MAX;
    OwnerLane = Lane;
    Slot = Row * X->N + Col;
  } else if (X->Use == FemeRTLAUseA) {
    if (Col >= X->N || Row / X->W >= X->Per)
      return UINT32_MAX;
    OwnerLane = Row % X->W;
    Slot = Col * X->Per + Row / X->W;
  } else {
    if (Row >= X->M || Col / X->W >= X->Per)
      return UINT32_MAX;
    OwnerLane = Col % X->W;
    Slot = Row * X->Per + Col / X->W;
  }
  return OwnerLane * X->S + Slot;
}

__attribute__((always_inline)) static _Bool femeRTLAAny(const uint32_t *Mask,
                                                        uint32_t W) {
  for (uint32_t L = 0; L != W; ++L)
    if (Mask[L])
      return 1;
  return 0;
}

// Whether lane `L` runs an operation on matrix `X`: masked lanes for thread
// scope, every lane of an executing wave for wave and group scope.
__attribute__((always_inline)) static _Bool
femeRTLALaneRuns(const FemeRTLAMat *X, const uint32_t *Mask, _Bool Any,
                 uint32_t L) {
  return X->Scope ? Any : Mask[L] != 0;
}

// Reads the (1 << Log2)-byte element at `Offset` of a raw or structured
// buffer, or 0 when out of bounds.
__attribute__((always_inline)) static uint32_t
femeRTLAReadBuffer(FemeRTLoaded D, uint64_t Offset, uint32_t Log2) {
  uint32_t Size = 1u << Log2;
  _Bool Ok = femeRTCheckAccess(D.Kind, /*ResourceKind::Raw=*/3, D.SizeInBytes,
                               D.Flags, Offset, Size) ||
             femeRTCheckAccess(D.Kind, /*ResourceKind::Structured=*/2,
                               D.SizeInBytes, D.Flags, Offset, Size);
  if (!Ok || !femeRTValidateBufferAccess(D, Offset, Size, 0))
    return 0;
  uint32_t V = 0;
  __builtin_memcpy(&V, (const unsigned char *)D.Data + Offset, Size);
  return V;
}

// The address of the writable (1 << Log2)-byte element at `Offset`, or null
// when out of bounds or not a UAV.
__attribute__((always_inline)) static unsigned char *
femeRTLAWritableBuffer(FemeRTLoaded D, uint64_t Offset, uint32_t Log2) {
  uint32_t Size = 1u << Log2;
  _Bool Ok = femeRTCheckAccess(D.Kind, /*ResourceKind::Raw=*/3, D.SizeInBytes,
                               D.Flags, Offset, Size) ||
             femeRTCheckAccess(D.Kind, /*ResourceKind::Structured=*/2,
                               D.SizeInBytes, D.Flags, Offset, Size);
  if (!Ok || !(D.Flags & 1u) || // FEME_DESCRIPTOR_UAV.
      !femeRTValidateBufferAccess(D, Offset, Size, 0))
    return (unsigned char *)0;
  return (unsigned char *)D.Data + Offset;
}

// Atomically adds slot value `V` of component type `Comp` to the element at
// `P`: a float add for float types (an f16 element is read, added in f32
// and rounded back to nearest even), a wrapping add for integers. 8-bit
// elements are not accumulated, as stock WARP requires 16-bit or wider.
__attribute__((always_inline)) static void
femeRTLAAtomicAdd(unsigned char *P, uint32_t Comp, uint32_t V) {
  uint32_t Log2 = femeRTLABytesLog2(Comp);
  if (!P || Log2 == 0)
    return;
  if (Log2 == 2) {
    uint32_t *P32 = (uint32_t *)P;
    if (!femeRTLAIsFloat(Comp)) {
      __atomic_fetch_add(P32, V, __ATOMIC_SEQ_CST);
      return;
    }
    uint32_t Old = __atomic_load_n(P32, __ATOMIC_RELAXED), New;
    do {
      float Sum = femeRTLAAsFloat(Old) + femeRTLAAsFloat(V);
      New = femeRTLAAsBits(Sum);
    } while (!__atomic_compare_exchange_n(P32, &Old, New, 0, __ATOMIC_SEQ_CST,
                                          __ATOMIC_RELAXED));
    return;
  }
  uint16_t *P16 = (uint16_t *)P;
  if (!femeRTLAIsFloat(Comp)) {
    __atomic_fetch_add(P16, (uint16_t)V, __ATOMIC_SEQ_CST);
    return;
  }
  uint16_t Old = __atomic_load_n(P16, __ATOMIC_RELAXED), New;
  do {
    float Sum = femeRTHalfToFloat(Old) + femeRTLAAsFloat(V);
    New = femeRTLAF32ToF16(Sum);
  } while (!__atomic_compare_exchange_n(P16, &Old, New, 0, __ATOMIC_SEQ_CST,
                                        __ATOMIC_RELAXED));
}

static uint32_t femeRTLAAlign4(uint32_t V) { return (V + 3u) & ~3u; }

// The byte offset of element (Row, Col) for a descriptor load or store, all
// in wrapping 32-bit arithmetic like stock WARP's. A thread-scope access
// aligns the offset and stride down to 4 bytes; the optimal layouts are
// row-major (or, transposed, column-major) with rows padded to 4 bytes.
__attribute__((always_inline)) static uint32_t
femeRTLADescOffset(const FemeRTLAMat *X, uint32_t Layout, uint32_t Offset,
                   uint32_t Stride, uint32_t Row, uint32_t Col) {
  uint32_t Bytes = 1u << femeRTLABytesLog2(X->Comp);
  if (!X->Scope) {
    Offset &= ~3u;
    Stride &= ~3u;
    if (Layout == FemeRTLALayoutMulOpt || Layout == FemeRTLALayoutOuterOpt)
      Stride = femeRTLAAlign4(Bytes * X->N);
    else if (Layout == FemeRTLALayoutMulOptT ||
             Layout == FemeRTLALayoutOuterOptT)
      Stride = femeRTLAAlign4(Bytes * X->M);
  }
  _Bool ColMajor = Layout == FemeRTLALayoutCol ||
                   Layout == FemeRTLALayoutMulOptT ||
                   Layout == FemeRTLALayoutOuterOptT;
  return ColMajor ? Offset + Col * Stride + Row * Bytes
                  : Offset + Row * Stride + Col * Bytes;
}

// The element index of (Row, Col) in a groupshared array: `Offset` and
// `Stride` count elements, and the index wraps within the array.
__attribute__((always_inline)) static uint32_t
femeRTLAMemIndex(uint32_t Layout, uint32_t Offset, uint32_t Stride,
                 uint32_t Row, uint32_t Col, uint32_t Count) {
  uint32_t Pos = Layout == FemeRTLALayoutCol ? Offset + Col * Stride + Row
                                             : Offset + Row * Stride + Col;
  return Pos & (Count - 1u);
}

void femeCpuLinAlgFill(uint32_t *Res, uint64_t Desc, uint64_t Kind,
                       const uint32_t *Value, const uint32_t *Mask,
                       uint32_t W) asm("feme.cpu.rt.linalg.fill");

__attribute__((noinline)) void
femeCpuLinAlgFill(uint32_t *Res, uint64_t Desc, uint64_t Kind,
                  const uint32_t *Value, const uint32_t *Mask, uint32_t W) {
  FemeRTLAMat X = femeRTLADecode(Desc, W);
  _Bool Any = femeRTLAAny(Mask, W);
  for (uint32_t L = 0; L != W; ++L) {
    if (!femeRTLALaneRuns(&X, Mask, Any, L))
      continue;
    // A wave fills with lane 0's value, as stock WARP does.
    uint32_t V =
        femeRTLAConvertScalar(Value[X.Scope ? 0 : L], (uint32_t)Kind, X.Comp);
    if (X.Comp == FemeRTLAF16)
      V = femeRTLAQuantizeF16(V);
    for (uint32_t I = 0; I != X.S; ++I)
      Res[L * X.S + I] = V;
  }
}

void femeCpuLinAlgZero(uint32_t *Res, uint64_t Desc, const uint32_t *Mask,
                       uint32_t W) asm("feme.cpu.rt.linalg.zero");

__attribute__((noinline)) void femeCpuLinAlgZero(uint32_t *Res, uint64_t Desc,
                                                 const uint32_t *Mask,
                                                 uint32_t W) {
  FemeRTLAMat X = femeRTLADecode(Desc, W);
  _Bool Any = femeRTLAAny(Mask, W);
  for (uint32_t L = 0; L != W; ++L)
    if (femeRTLALaneRuns(&X, Mask, Any, L))
      for (uint32_t I = 0; I != X.S; ++I)
        Res[L * X.S + I] = 0;
}

void femeCpuLinAlgCopy(uint32_t *Res, const uint32_t *Src, uint64_t Desc,
                       const uint32_t *Mask,
                       uint32_t W) asm("feme.cpu.rt.linalg.copy");

__attribute__((noinline)) void
femeCpuLinAlgCopy(uint32_t *Res, const uint32_t *Src, uint64_t Desc,
                  const uint32_t *Mask, uint32_t W) {
  FemeRTLAMat X = femeRTLADecode(Desc, W);
  _Bool Any = femeRTLAAny(Mask, W);
  for (uint32_t L = 0; L != W; ++L)
    if (femeRTLALaneRuns(&X, Mask, Any, L))
      for (uint32_t I = 0; I != X.S; ++I)
        Res[L * X.S + I] = Src[L * X.S + I];
}

void femeCpuLinAlgSelect(uint32_t *Res, const uint32_t *A, const uint32_t *B,
                         uint64_t Desc, const uint32_t *Cond,
                         const uint32_t *Mask,
                         uint32_t W) asm("feme.cpu.rt.linalg.select");

__attribute__((noinline)) void
femeCpuLinAlgSelect(uint32_t *Res, const uint32_t *A, const uint32_t *B,
                    uint64_t Desc, const uint32_t *Cond, const uint32_t *Mask,
                    uint32_t W) {
  FemeRTLAMat X = femeRTLADecode(Desc, W);
  _Bool Any = femeRTLAAny(Mask, W);
  for (uint32_t L = 0; L != W; ++L) {
    if (!femeRTLALaneRuns(&X, Mask, Any, L))
      continue;
    const uint32_t *Src = Cond[L] ? A : B;
    for (uint32_t I = 0; I != X.S; ++I)
      Res[L * X.S + I] = Src[L * X.S + I];
  }
}

void femeCpuLinAlgGet(uint32_t *Out, const uint32_t *Src, uint64_t Desc,
                      const uint32_t *Index, const uint32_t *Mask,
                      uint32_t W) asm("feme.cpu.rt.linalg.get");

__attribute__((noinline)) void
femeCpuLinAlgGet(uint32_t *Out, const uint32_t *Src, uint64_t Desc,
                 const uint32_t *Index, const uint32_t *Mask, uint32_t W) {
  // Every lane reads, so a wave's lanes may read each other's slots.
  (void)Mask;
  FemeRTLAMat X = femeRTLADecode(Desc, W);
  for (uint32_t L = 0; L != W; ++L)
    Out[L] = Index[L] < X.S ? Src[L * X.S + Index[L]] : 0;
}

void femeCpuLinAlgSet(uint32_t *Res, const uint32_t *Src, uint64_t Desc,
                      const uint32_t *Index, const uint32_t *Value,
                      const uint32_t *Mask,
                      uint32_t W) asm("feme.cpu.rt.linalg.set");

__attribute__((noinline)) void
femeCpuLinAlgSet(uint32_t *Res, const uint32_t *Src, uint64_t Desc,
                 const uint32_t *Index, const uint32_t *Value,
                 const uint32_t *Mask, uint32_t W) {
  FemeRTLAMat X = femeRTLADecode(Desc, W);
  _Bool Any = femeRTLAAny(Mask, W);
  for (uint32_t L = 0; L != W; ++L) {
    if (!femeRTLALaneRuns(&X, Mask, Any, L))
      continue;
    for (uint32_t I = 0; I != X.S; ++I)
      Res[L * X.S + I] = Src[L * X.S + I];
    // The value is stored as given, without f16 quantization.
    if (Index[L] < X.S)
      Res[L * X.S + Index[L]] = Value[L];
  }
}

void femeCpuLinAlgCoord(uint32_t *Out, uint64_t Desc, const uint32_t *Index,
                        const uint32_t *Mask,
                        uint32_t W) asm("feme.cpu.rt.linalg.coord");

__attribute__((noinline)) void femeCpuLinAlgCoord(uint32_t *Out, uint64_t Desc,
                                                  const uint32_t *Index,
                                                  const uint32_t *Mask,
                                                  uint32_t W) {
  (void)Mask;
  FemeRTLAMat X = femeRTLADecode(Desc, W);
  for (uint32_t L = 0; L != W; ++L) {
    uint32_t Row = UINT32_MAX, Col = UINT32_MAX;
    if (Index[L] < X.S)
      femeRTLACoord(&X, L, Index[L], &Row, &Col);
    Out[L] = Row;
    Out[W + L] = Col;
  }
}

void femeCpuLinAlgLoadDesc(uint32_t *Res, uint64_t Desc,
                           const FemeRTDescriptor *Heap, uint64_t HeapCount,
                           uint64_t Layout, const uint32_t *Index,
                           const uint32_t *Offset, const uint32_t *Stride,
                           const uint32_t *Mask,
                           uint32_t W) asm("feme.cpu.rt.linalg.load_desc");

__attribute__((noinline)) void
femeCpuLinAlgLoadDesc(uint32_t *Res, uint64_t Desc,
                      const FemeRTDescriptor *Heap, uint64_t HeapCount,
                      uint64_t Layout, const uint32_t *Index,
                      const uint32_t *Offset, const uint32_t *Stride,
                      const uint32_t *Mask, uint32_t W) {
  FemeRTLAMat X = femeRTLADecode(Desc, W);
  _Bool Any = femeRTLAAny(Mask, W);
  uint32_t Log2 = femeRTLABytesLog2(X.Comp);
  for (uint32_t L = 0; L != W; ++L) {
    if (!femeRTLALaneRuns(&X, Mask, Any, L))
      continue;
    // A wave reads through lane 0's descriptor, as stock WARP does.
    FemeRTLoaded D =
        femeRTLoadDescriptor(Heap, (uint32_t)HeapCount, Index[X.Scope ? 0 : L]);
    for (uint32_t I = 0; I != X.S; ++I) {
      uint32_t Row, Col;
      femeRTLACoord(&X, L, I, &Row, &Col);
      uint32_t Byte = femeRTLADescOffset(&X, (uint32_t)Layout, Offset[L],
                                         Stride[L], Row, Col);
      uint64_t At = (uint64_t)(Byte >> Log2) << Log2;
      Res[L * X.S + I] =
          femeRTLAUnpackElement(X.Comp, femeRTLAReadBuffer(D, At, Log2));
    }
  }
}

void femeCpuLinAlgStoreDesc(const uint32_t *Src, uint64_t Desc,
                            const FemeRTDescriptor *Heap, uint64_t HeapCount,
                            uint64_t Layout, const uint32_t *Index,
                            const uint32_t *Offset, const uint32_t *Stride,
                            const uint32_t *Mask,
                            uint32_t W) asm("feme.cpu.rt.linalg.store_desc");

__attribute__((noinline)) void
femeCpuLinAlgStoreDesc(const uint32_t *Src, uint64_t Desc,
                       const FemeRTDescriptor *Heap, uint64_t HeapCount,
                       uint64_t Layout, const uint32_t *Index,
                       const uint32_t *Offset, const uint32_t *Stride,
                       const uint32_t *Mask, uint32_t W) {
  FemeRTLAMat X = femeRTLADecode(Desc, W);
  uint32_t Log2 = femeRTLABytesLog2(X.Comp);
  for (uint32_t L = 0; L != W; ++L) {
    if (!Mask[L])
      continue;
    FemeRTLoaded D =
        femeRTLoadDescriptor(Heap, (uint32_t)HeapCount, Index[X.Scope ? 0 : L]);
    for (uint32_t I = 0; I != X.S; ++I) {
      uint32_t Row, Col;
      femeRTLACoord(&X, L, I, &Row, &Col);
      uint32_t Byte = femeRTLADescOffset(&X, (uint32_t)Layout, Offset[L],
                                         Stride[L], Row, Col);
      unsigned char *P =
          femeRTLAWritableBuffer(D, (uint64_t)(Byte >> Log2) << Log2, Log2);
      if (!P)
        continue;
      uint32_t V = femeRTLAPackElement(X.Comp, Src[L * X.S + I]);
      __builtin_memcpy(P, &V, 1u << Log2);
    }
  }
}

void femeCpuLinAlgAccumDesc(const uint32_t *Src, uint64_t Desc,
                            const FemeRTDescriptor *Heap, uint64_t HeapCount,
                            uint64_t Layout, const uint32_t *Index,
                            const uint32_t *Offset, const uint32_t *Stride,
                            const uint32_t *Mask,
                            uint32_t W) asm("feme.cpu.rt.linalg.accum_desc");

__attribute__((noinline)) void
femeCpuLinAlgAccumDesc(const uint32_t *Src, uint64_t Desc,
                       const FemeRTDescriptor *Heap, uint64_t HeapCount,
                       uint64_t Layout, const uint32_t *Index,
                       const uint32_t *Offset, const uint32_t *Stride,
                       const uint32_t *Mask, uint32_t W) {
  FemeRTLAMat X = femeRTLADecode(Desc, W);
  uint32_t Log2 = femeRTLABytesLog2(X.Comp);
  uint32_t Bytes = 1u << Log2;
  for (uint32_t L = 0; L != W; ++L) {
    if (!Mask[L])
      continue;
    FemeRTLoaded D =
        femeRTLoadDescriptor(Heap, (uint32_t)HeapCount, Index[X.Scope ? 0 : L]);
    for (uint32_t I = 0; I != X.S; ++I) {
      uint32_t Row, Col;
      femeRTLACoord(&X, L, I, &Row, &Col);
      uint32_t Pos;
      if (X.Scope) {
        Pos = femeRTLADescOffset(&X, (uint32_t)Layout, Offset[L], Stride[L],
                                 Row, Col) >>
              Log2;
      } else {
        // A thread-scope accumulation counts in elements from the offset;
        // the outer-product-optimal layout pads its rows to 4 bytes.
        uint32_t RowStride = Stride[L];
        _Bool ColMajor = Layout == FemeRTLALayoutCol ||
                         Layout == FemeRTLALayoutMulOptT ||
                         Layout == FemeRTLALayoutOuterOptT;
        if (Layout == FemeRTLALayoutMulOpt || Layout == FemeRTLALayoutOuterOpt)
          RowStride = femeRTLAAlign4(Bytes * X.N);
        else if (ColMajor && Layout != FemeRTLALayoutCol)
          RowStride = femeRTLAAlign4(Bytes * X.M);
        RowStride >>= Log2;
        Pos = (Offset[L] >> Log2) +
              (ColMajor ? Col * RowStride + Row : Row * RowStride + Col);
      }
      femeRTLAAtomicAdd(femeRTLAWritableBuffer(D, (uint64_t)Pos << Log2, Log2),
                        X.Comp, Src[L * X.S + I]);
    }
  }
}

void femeCpuLinAlgLoadMem(uint32_t *Res, uint64_t Desc, uint64_t Base,
                          uint64_t Bytes, uint64_t Layout,
                          const uint32_t *Offset, const uint32_t *Stride,
                          const uint32_t *Mask,
                          uint32_t W) asm("feme.cpu.rt.linalg.load_mem");

__attribute__((noinline)) void
femeCpuLinAlgLoadMem(uint32_t *Res, uint64_t Desc, uint64_t Base,
                     uint64_t Bytes, uint64_t Layout, const uint32_t *Offset,
                     const uint32_t *Stride, const uint32_t *Mask, uint32_t W) {
  FemeRTLAMat X = femeRTLADecode(Desc, W);
  _Bool Any = femeRTLAAny(Mask, W);
  uint32_t Log2 = femeRTLABytesLog2(X.Comp);
  uint32_t Count = (uint32_t)(Bytes >> Log2);
  const unsigned char *P = (const unsigned char *)(uintptr_t)Base;
  for (uint32_t L = 0; L != W; ++L) {
    if (!Count || !femeRTLALaneRuns(&X, Mask, Any, L))
      continue;
    for (uint32_t I = 0; I != X.S; ++I) {
      uint32_t Row, Col, V = 0;
      femeRTLACoord(&X, L, I, &Row, &Col);
      uint32_t Pos = femeRTLAMemIndex((uint32_t)Layout, Offset[L], Stride[L],
                                      Row, Col, Count);
      __builtin_memcpy(&V, P + ((uint64_t)Pos << Log2), 1u << Log2);
      Res[L * X.S + I] = femeRTLAUnpackElement(X.Comp, V);
    }
  }
}

void femeCpuLinAlgStoreMem(const uint32_t *Src, uint64_t Desc, uint64_t Base,
                           uint64_t Bytes, uint64_t Layout,
                           const uint32_t *Offset, const uint32_t *Stride,
                           const uint32_t *Mask,
                           uint32_t W) asm("feme.cpu.rt.linalg.store_mem");

__attribute__((noinline)) void
femeCpuLinAlgStoreMem(const uint32_t *Src, uint64_t Desc, uint64_t Base,
                      uint64_t Bytes, uint64_t Layout, const uint32_t *Offset,
                      const uint32_t *Stride, const uint32_t *Mask,
                      uint32_t W) {
  FemeRTLAMat X = femeRTLADecode(Desc, W);
  uint32_t Log2 = femeRTLABytesLog2(X.Comp);
  uint32_t Count = (uint32_t)(Bytes >> Log2);
  unsigned char *P = (unsigned char *)(uintptr_t)Base;
  for (uint32_t L = 0; L != W; ++L) {
    if (!Count || !Mask[L])
      continue;
    for (uint32_t I = 0; I != X.S; ++I) {
      uint32_t Row, Col;
      femeRTLACoord(&X, L, I, &Row, &Col);
      uint32_t Pos = femeRTLAMemIndex((uint32_t)Layout, Offset[L], Stride[L],
                                      Row, Col, Count);
      uint32_t V = femeRTLAPackElement(X.Comp, Src[L * X.S + I]);
      __builtin_memcpy(P + ((uint64_t)Pos << Log2), &V, 1u << Log2);
    }
  }
}

void femeCpuLinAlgAccumMem(const uint32_t *Src, uint64_t Desc, uint64_t Base,
                           uint64_t Bytes, uint64_t Layout,
                           const uint32_t *Offset, const uint32_t *Stride,
                           const uint32_t *Mask,
                           uint32_t W) asm("feme.cpu.rt.linalg.accum_mem");

__attribute__((noinline)) void
femeCpuLinAlgAccumMem(const uint32_t *Src, uint64_t Desc, uint64_t Base,
                      uint64_t Bytes, uint64_t Layout, const uint32_t *Offset,
                      const uint32_t *Stride, const uint32_t *Mask,
                      uint32_t W) {
  FemeRTLAMat X = femeRTLADecode(Desc, W);
  uint32_t Log2 = femeRTLABytesLog2(X.Comp);
  uint32_t Count = (uint32_t)(Bytes >> Log2);
  unsigned char *P = (unsigned char *)(uintptr_t)Base;
  for (uint32_t L = 0; L != W; ++L) {
    if (!Count || !Mask[L])
      continue;
    for (uint32_t I = 0; I != X.S; ++I) {
      uint32_t Row, Col;
      femeRTLACoord(&X, L, I, &Row, &Col);
      uint32_t Pos = femeRTLAMemIndex((uint32_t)Layout, Offset[L], Stride[L],
                                      Row, Col, Count);
      femeRTLAAtomicAdd(P + ((uint64_t)Pos << Log2), X.Comp, Src[L * X.S + I]);
    }
  }
}

// Res = C + A * B (C null: Res = A * B), element by element with each sum
// accumulated over k in order and unfused, as stock WARP's wave-scope
// multiply does. A float result sums in f32 without f16 quantization; an
// integer result wraps.
__attribute__((noinline)) static void
femeRTLAMatMul(uint32_t *Res, const FemeRTLAMat *R, const uint32_t *A,
               const FemeRTLAMat *AM, const uint32_t *B, const FemeRTLAMat *BM,
               const uint32_t *C, const uint32_t *Mask, _Bool Any) {
  _Bool IsFloat = femeRTLAIsFloat(R->Comp);
  uint32_t AKind = femeRTLAKind(AM->Comp), BKind = femeRTLAKind(BM->Comp);
  uint32_t K = AM->N;
  for (uint32_t L = 0; L != R->W; ++L) {
    if (!femeRTLALaneRuns(R, Mask, Any, L))
      continue;
    for (uint32_t I = 0; I != R->S; ++I) {
      uint32_t Row, Col;
      femeRTLACoord(R, L, I, &Row, &Col);
      uint32_t Acc = C ? C[L * R->S + I] : 0;
      if (Row < R->M) {
        float FAcc = femeRTLAAsFloat(Acc);
        for (uint32_t Kk = 0; Kk != K; ++Kk) {
          uint32_t AI = femeRTLALocate(AM, L, Row, Kk);
          uint32_t BI = femeRTLALocate(BM, L, Kk, Col);
          uint32_t AV = AI == UINT32_MAX ? 0 : A[AI];
          uint32_t BV = BI == UINT32_MAX ? 0 : B[BI];
          if (IsFloat) {
            float P = femeRTLAToFloat(AV, AKind) * femeRTLAToFloat(BV, BKind);
            FAcc = FAcc + P;
          } else {
            Acc += femeRTLAToInt(AV, AKind) * femeRTLAToInt(BV, BKind);
          }
        }
        if (IsFloat)
          Acc = femeRTLAAsBits(FAcc);
      }
      Res[L * R->S + I] = Acc;
    }
  }
}

void femeCpuLinAlgMatMul(uint32_t *Res, uint64_t RDesc, const uint32_t *A,
                         uint64_t ADesc, const uint32_t *B, uint64_t BDesc,
                         const uint32_t *C, const uint32_t *Mask,
                         uint32_t W) asm("feme.cpu.rt.linalg.mma");

__attribute__((noinline)) void
femeCpuLinAlgMatMul(uint32_t *Res, uint64_t RDesc, const uint32_t *A,
                    uint64_t ADesc, const uint32_t *B, uint64_t BDesc,
                    const uint32_t *C, const uint32_t *Mask, uint32_t W) {
  FemeRTLAMat R = femeRTLADecode(RDesc, W);
  FemeRTLAMat AM = femeRTLADecode(ADesc, W);
  FemeRTLAMat BM = femeRTLADecode(BDesc, W);
  femeRTLAMatMul(Res, &R, A, &AM, B, &BM, C, Mask, femeRTLAAny(Mask, W));
}

// Res = LHS + RHS element by element. LHS has the result's type; RHS has
// the same shape and component type but may have another use. Stock WARP
// adds storage slot by slot, which is the same thing when the two uses share
// a wave layout; across layouts (use A against use B or accumulator) the
// slots hold different elements, so each RHS element is found by its
// coordinate instead.
void femeCpuLinAlgAccumulate(uint32_t *Res, uint64_t Desc, const uint32_t *LHS,
                             const uint32_t *RHS, uint64_t RDesc,
                             const uint32_t *Mask,
                             uint32_t W) asm("feme.cpu.rt.linalg.accumulate");

__attribute__((noinline)) void
femeCpuLinAlgAccumulate(uint32_t *Res, uint64_t Desc, const uint32_t *LHS,
                        const uint32_t *RHS, uint64_t RDesc,
                        const uint32_t *Mask, uint32_t W) {
  FemeRTLAMat X = femeRTLADecode(Desc, W);
  FemeRTLAMat RM = femeRTLADecode(RDesc, W);
  _Bool Any = femeRTLAAny(Mask, W);
  _Bool IsFloat = femeRTLAIsFloat(X.Comp);
  _Bool SlotWise = (X.Use == FemeRTLAUseA) == (RM.Use == FemeRTLAUseA);
  for (uint32_t L = 0; L != W; ++L) {
    if (!femeRTLALaneRuns(&X, Mask, Any, L))
      continue;
    for (uint32_t I = 0; I != X.S; ++I) {
      uint32_t From;
      if (SlotWise) {
        From = I < RM.S ? L * RM.S + I : UINT32_MAX;
      } else {
        uint32_t Row, Col;
        femeRTLACoord(&X, L, I, &Row, &Col);
        From = femeRTLALocate(&RM, L, Row, Col);
      }
      uint32_t A = LHS[L * X.S + I], B = From == UINT32_MAX ? 0 : RHS[From];
      Res[L * X.S + I] =
          IsFloat ? femeRTLAAsBits(femeRTLAAsFloat(A) + femeRTLAAsFloat(B))
                  : A + B;
    }
  }
}

// Copies `Src` into `Res`, converting the component type, and transposing
// when `Transpose` is set. Between a use-A matrix and another use, the
// elements also move between the two wave layouts.
void femeCpuLinAlgCopyConvert(
    uint32_t *Res, uint64_t RDesc, const uint32_t *Src, uint64_t SDesc,
    uint64_t Transpose, const uint32_t *Mask,
    uint32_t W) asm("feme.cpu.rt.linalg.copy_convert");

__attribute__((noinline)) void
femeCpuLinAlgCopyConvert(uint32_t *Res, uint64_t RDesc, const uint32_t *Src,
                         uint64_t SDesc, uint64_t Transpose,
                         const uint32_t *Mask, uint32_t W) {
  FemeRTLAMat R = femeRTLADecode(RDesc, W);
  FemeRTLAMat SM = femeRTLADecode(SDesc, W);
  _Bool Any = femeRTLAAny(Mask, W);
  uint32_t SrcKind = femeRTLAKind(SM.Comp);
  // Float to float rounds only f32 to f16; anything else reaching an f16
  // matrix through an integer is rounded too.
  _Bool Quantize = R.Comp == FemeRTLAF16 &&
                   (SrcKind != FemeRTLAKindFloat || SM.Comp == FemeRTLAF32);
  _Bool LayoutSwap = (SM.Use == FemeRTLAUseA) != (R.Use == FemeRTLAUseA);
  _Bool SlotWise = R.Scope && SM.Scope && !((Transpose != 0) ^ LayoutSwap);
  for (uint32_t L = 0; L != W; ++L) {
    if (!femeRTLALaneRuns(&R, Mask, Any, L))
      continue;
    for (uint32_t I = 0; I != R.S; ++I) {
      uint32_t From;
      if (SlotWise) {
        From = I < SM.S ? L * SM.S + I : UINT32_MAX;
      } else {
        uint32_t Row, Col;
        femeRTLACoord(&R, L, I, &Row, &Col);
        From = Transpose ? femeRTLALocate(&SM, L, Col, Row)
                         : femeRTLALocate(&SM, L, Row, Col);
      }
      uint32_t V = From == UINT32_MAX ? 0 : Src[From];
      V = femeRTLAConvertScalar(V, SrcKind, R.Comp);
      if (Quantize)
        V = femeRTLAQuantizeF16(V);
      Res[L * R.S + I] = V;
    }
  }
}

// Unpacks element `E` of a per-lane vector of `Count` 32-bit values (row
// stride `W`) under interpretation `Interp`: an f8 or 8-bit integer
// interpretation packs four elements per value, low byte first. `NativeKind`
// is how an unpacked value reads. Returns the value and sets `*Kind`.
__attribute__((always_inline)) static uint32_t
femeRTLAVectorElement(const uint32_t *V, uint32_t Count, uint32_t W, uint32_t L,
                      uint32_t Interp, uint32_t NativeKind, uint32_t E,
                      uint32_t *Kind) {
  if (femeRTLAIsF8(Interp) || femeRTLAIs8Bit(Interp)) {
    if (E / 4 >= Count) {
      *Kind = femeRTLAKind(Interp);
      return 0;
    }
    uint32_t Byte = (V[(E / 4) * W + L] >> (8 * (E % 4))) & 0xFFu;
    *Kind = femeRTLAKind(Interp);
    if (femeRTLAIsF8(Interp))
      return femeRTLAF8ToF32(Byte, Interp == FemeRTLAF8E5M2);
    return femeRTLAIsSigned(Interp) ? (uint32_t)(int32_t)(int8_t)Byte : Byte;
  }
  *Kind = NativeKind;
  return E < Count ? V[E * W + L] : 0;
}

// Out = Mat * In (+ Bias) for a thread-scope matrix: each sum starts at 0
// and accumulates over k in order, unfused, before the bias is added.
__attribute__((noinline)) static void
femeRTLAMatVec(uint32_t *Out, const uint32_t *Mat, uint64_t MDesc,
               uint64_t Flags, uint64_t Counts, const uint32_t *In,
               const uint32_t *Bias, const uint32_t *Mask, uint32_t W) {
  FemeRTLAMat X = femeRTLADecode(MDesc, W);
  uint32_t Interp = (uint32_t)Flags & 0xFFu;
  uint32_t InKind = ((uint32_t)Flags >> 8) & 0xFFu;
  uint32_t BiasKind = ((uint32_t)Flags >> 16) & 0xFFu;
  uint32_t NumIn = (uint32_t)Counts, NumOut = (uint32_t)(Counts >> 32);
  _Bool IsFloat = femeRTLAIsFloat(X.Comp);
  uint32_t MatKind = femeRTLAKind(X.Comp);
  for (uint32_t L = 0; L != W; ++L) {
    if (!Mask[L])
      continue;
    for (uint32_t Mm = 0; Mm != NumOut; ++Mm) {
      uint32_t Acc = 0;
      if (Mm < X.M) {
        float FAcc = 0.0f;
        for (uint32_t Kk = 0; Kk != X.N; ++Kk) {
          uint32_t Kind;
          uint32_t V =
              femeRTLAVectorElement(In, NumIn, W, L, Interp, InKind, Kk, &Kind);
          uint32_t AV = Mat[L * X.S + Mm * X.N + Kk];
          if (IsFloat) {
            float P = femeRTLAToFloat(AV, MatKind) * femeRTLAToFloat(V, Kind);
            FAcc = FAcc + P;
          } else {
            Acc += femeRTLAToInt(AV, MatKind) * femeRTLAToInt(V, Kind);
          }
        }
        if (IsFloat) {
          if (Bias)
            FAcc = FAcc + femeRTLAToFloat(Bias[Mm * W + L], BiasKind);
          Acc = femeRTLAAsBits(FAcc);
        } else if (Bias) {
          Acc += femeRTLAToInt(Bias[Mm * W + L], BiasKind);
        }
      }
      Out[Mm * W + L] = Acc;
    }
  }
}

void femeCpuLinAlgMatVec(uint32_t *Out, const uint32_t *Mat, uint64_t MDesc,
                         uint64_t Flags, uint64_t Counts, const uint32_t *In,
                         const uint32_t *Mask,
                         uint32_t W) asm("feme.cpu.rt.linalg.matvec");

__attribute__((noinline)) void
femeCpuLinAlgMatVec(uint32_t *Out, const uint32_t *Mat, uint64_t MDesc,
                    uint64_t Flags, uint64_t Counts, const uint32_t *In,
                    const uint32_t *Mask, uint32_t W) {
  femeRTLAMatVec(Out, Mat, MDesc, Flags, Counts, In, (const uint32_t *)0, Mask,
                 W);
}

void femeCpuLinAlgMatVecAdd(uint32_t *Out, const uint32_t *Mat, uint64_t MDesc,
                            uint64_t Flags, uint64_t Counts, const uint32_t *In,
                            const uint32_t *Bias, const uint32_t *Mask,
                            uint32_t W) asm("feme.cpu.rt.linalg.matvec_add");

__attribute__((noinline)) void
femeCpuLinAlgMatVecAdd(uint32_t *Out, const uint32_t *Mat, uint64_t MDesc,
                       uint64_t Flags, uint64_t Counts, const uint32_t *In,
                       const uint32_t *Bias, const uint32_t *Mask, uint32_t W) {
  femeRTLAMatVec(Out, Mat, MDesc, Flags, Counts, In, Bias, Mask, W);
}

// Res[i][j] = A[i] * B[j], with `Kind` how the vectors' values read.
void femeCpuLinAlgOuter(uint32_t *Res, uint64_t Desc, uint64_t Kind,
                        const uint32_t *A, const uint32_t *B,
                        const uint32_t *Mask,
                        uint32_t W) asm("feme.cpu.rt.linalg.outer");

__attribute__((noinline)) void
femeCpuLinAlgOuter(uint32_t *Res, uint64_t Desc, uint64_t Kind,
                   const uint32_t *A, const uint32_t *B, const uint32_t *Mask,
                   uint32_t W) {
  FemeRTLAMat X = femeRTLADecode(Desc, W);
  _Bool Any = femeRTLAAny(Mask, W);
  _Bool IsFloat = femeRTLAIsFloat(X.Comp);
  for (uint32_t L = 0; L != W; ++L) {
    if (!femeRTLALaneRuns(&X, Mask, Any, L))
      continue;
    for (uint32_t I = 0; I != X.S; ++I) {
      uint32_t Row, Col;
      femeRTLACoord(&X, L, I, &Row, &Col);
      uint32_t AV = Row < X.M ? A[Row * W + L] : 0;
      uint32_t BV = Col < X.N ? B[Col * W + L] : 0;
      Res[L * X.S + I] =
          IsFloat ? femeRTLAAsBits(femeRTLAToFloat(AV, (uint32_t)Kind) *
                                   femeRTLAToFloat(BV, (uint32_t)Kind))
                  : femeRTLAToInt(AV, (uint32_t)Kind) *
                        femeRTLAToInt(BV, (uint32_t)Kind);
    }
  }
}

// Converts a per-lane vector between interpretations. `Flags` holds the
// input interpretation, the output interpretation, how an unpacked input
// value reads (`FemeRTLAKind*`) and whether the output is an f16 bit
// pattern rather than an f32 value, a byte each; `Counts` the input and
// output vector lengths. f8 and 8-bit integer interpretations pack four
// elements per value. Output elements past the converted ones are 0.
void femeCpuLinAlgConvert(uint32_t *Out, uint64_t Flags, uint64_t Counts,
                          const uint32_t *In, const uint32_t *Mask,
                          uint32_t W) asm("feme.cpu.rt.linalg.convert");

__attribute__((noinline)) void
femeCpuLinAlgConvert(uint32_t *Out, uint64_t Flags, uint64_t Counts,
                     const uint32_t *In, const uint32_t *Mask, uint32_t W) {
  uint32_t InInterp = (uint32_t)Flags & 0xFFu;
  uint32_t OutInterp = ((uint32_t)Flags >> 8) & 0xFFu;
  uint32_t InKind = ((uint32_t)Flags >> 16) & 0xFFu;
  _Bool OutHalfBits = ((uint32_t)Flags >> 24) & 1u;
  uint32_t NumIn = (uint32_t)Counts, NumOut = (uint32_t)(Counts >> 32);
  _Bool InPacked = femeRTLAIsF8(InInterp) || femeRTLAIs8Bit(InInterp);
  _Bool OutPacked = femeRTLAIsF8(OutInterp) || femeRTLAIs8Bit(OutInterp);
  uint32_t InElems = InPacked ? NumIn * 4 : NumIn;
  uint32_t OutElems = OutPacked ? NumOut * 4 : NumOut;
  uint32_t Logical = InElems < OutElems ? InElems : OutElems;
  for (uint32_t L = 0; L != W; ++L) {
    if (!Mask[L])
      continue;
    for (uint32_t I = 0; I != NumOut; ++I)
      Out[I * W + L] = 0;
    for (uint32_t E = 0; E != Logical; ++E) {
      uint32_t Kind;
      uint32_t V =
          femeRTLAVectorElement(In, NumIn, W, L, InInterp, InKind, E, &Kind);
      V = femeRTLAConvertScalar(V, Kind, OutInterp);
      if (femeRTLAIsF8(OutInterp)) {
        V = femeRTLAF32ToF8(V, OutInterp == FemeRTLAF8E5M2);
      } else if (OutInterp == FemeRTLAF16) {
        V = OutHalfBits ? femeRTLAF32ToF16(femeRTLAAsFloat(V))
                        : femeRTLAQuantizeF16(V);
      }
      if (OutPacked)
        Out[(E / 4) * W + L] |= (V & 0xFFu) << (8 * (E % 4));
      else
        Out[E * W + L] = V;
    }
  }
}

// Atomically adds a per-lane vector to consecutive elements of a buffer,
// starting at the element containing byte `Offset`. `Flags` holds whether
// the elements are floats and log2 of their bytes.
void femeCpuLinAlgVecAccum(const FemeRTDescriptor *Heap, uint64_t HeapCount,
                           uint64_t Flags, uint64_t Count,
                           const uint32_t *Index, const uint32_t *Offset,
                           const uint32_t *Value, const uint32_t *Mask,
                           uint32_t W) asm("feme.cpu.rt.linalg.vec_accum");

__attribute__((noinline)) void
femeCpuLinAlgVecAccum(const FemeRTDescriptor *Heap, uint64_t HeapCount,
                      uint64_t Flags, uint64_t Count, const uint32_t *Index,
                      const uint32_t *Offset, const uint32_t *Value,
                      const uint32_t *Mask, uint32_t W) {
  _Bool IsFloat = Flags & 1u;
  uint32_t Log2 = ((uint32_t)Flags >> 8) & 0xFFu;
  // Pick the component type whose element size and arithmetic match.
  uint32_t Comp = Log2 == 1 ? (IsFloat ? FemeRTLAF16 : FemeRTLAU16)
                            : (IsFloat ? FemeRTLAF32 : FemeRTLAU32);
  if (Log2 != 1 && Log2 != 2)
    return;
  for (uint32_t L = 0; L != W; ++L) {
    if (!Mask[L])
      continue;
    FemeRTLoaded D = femeRTLoadDescriptor(Heap, (uint32_t)HeapCount, Index[L]);
    uint32_t Pos = Offset[L] >> Log2;
    for (uint32_t I = 0; I != (uint32_t)Count; ++I)
      femeRTLAAtomicAdd(
          femeRTLAWritableBuffer(D, (uint64_t)(Pos + I) << Log2, Log2), Comp,
          Value[I * W + L]);
  }
}
