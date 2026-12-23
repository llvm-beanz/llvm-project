//===- Executor.cpp - FeMe software graphics executor --------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Implements the "Draw flow" Executor.h describes. Roadmap R32 ("Basic
// triangle pipeline") scoped this to one triangle-list/triangle-strip draw
// and one viewport/scissor; roadmap H3 lifts the singleton viewport/scissor
// part to array state selected per primitive. The scope decisions this file
// still makes -- each
// deliberately deferred to a later roadmap step rather than silently
// approximated -- are:
//
//  - No post-transform vertex cache: every (instance, vertex-or-index) pair
//    re-runs the vertex stage, matching "the first implementation may
//    perform all vertex work before tile work" in "Draw flow".
//  - Depth/stencil testing/writes (roadmap R33; combined-format support
//    added by roadmap C1) support `D16_UNORM`/`D32_FLOAT` depth,
//    `S8_UINT` stencil, and `D24_UNORM_S8_UINT` combined depth+stencil
//    attachments -- the last shares one word of storage between
//    `PreparedDraw.h`'s `DepthStencilAttachment::Depth` and `::Stencil`
//    views, so each is a read-modify-write of only its own bits -- with
//    early or late scheduling chosen from the fragment stage's own
//    `SV_Depth`/`SV_StencilRef`/discard reflection. Full blend-factor/op
//    combinations, write masks (per `BlendState`), logic ops
//    (`R8G8B8A8_*` only), multiple render targets (one `BlendState`/
//    `SV_TargetN` per color attachment,
//    `GraphicsPipeline::getColorBlends()`), and 1/2/4-sample multisampling
//    (coverage tested at fixed per-sample offsets, "Fixed per-pixel sample
//    offsets" below; shading, depth, and stencil interpolation stay
//    per-pixel, not per-sample -- a documented precision scope decision,
//    not a correctness gap in the coverage/resolve behavior a completion
//    test observes) are implemented. Depth/stencil resolve and 8+ sample
//    counts are mechanical, on-demand additions to this same shape.
//  - Vertex/fragment stage elements are 32-bit scalars only, per component
//    (`BitWidth == 32`); a matrix/array-typed varying or `Output` element
//    (`RowCount > 1`, roadmap C8) is supported for the vertex-output ->
//    fragment-input path (linked, interpolated, and stored/read one row at
//    a time -- see `LinkedVarying::RowCount` and `StageStorage::readRaw`/
//    `writeRaw`'s `Row` parameter). A matrix *vertex attribute* (bound from
//    a vertex buffer, not a varying) and 16-/64-bit varyings remain a
//    mechanical, on-demand addition once a test needs them.
//  - A non-`Position` varying whose `SignatureComponentType` is not `Float`
//    is passed through unmodified from the first vertex of the (possibly
//    clipped) triangle actually rasterized, rather than tracking each
//    original mesh vertex's provoking-vertex identity through clipping --
//    the provoking-vertex convention "Normalized pipeline" in
//    feme/docs/FeMeGraphicsDesign.md notes is not modelled yet.
//  - Vertex attribute and color-output formats are the subset "Texture
//    layout and formats" in feme/docs/FeMeGraphicsDesign.md already
//    implements: the 32-bit-per-component family, the 8-bit-per-component
//    `R8_*`/`R8G8_*`/`R8G8B8A8_*` families, the 16-bit-per-component
//    `R16_*`/`R16G16_*`/`R16G16B16A16_*` families (roadmap H8b), and the
//    packed `R10G10B10A2_UNORM` (roadmap H8h), `R10G10B10A2_UINT` and
//    `R11G11B10_FLOAT` formats -- other
//    formats (a block-compressed format) are a mechanical, on-demand
//    addition to `decodeAttribute`.
//
//===----------------------------------------------------------------------===//

#include "feme/Graphics/Executor.h"

#include "feme/Core/Signature.h"
#include "feme/Graphics/AmplificationDispatch.h"
#include "feme/Graphics/Geometry.h"
#include "feme/Graphics/GeometryInputs.h"
#include "feme/Graphics/GeometryStream.h"
#include "feme/Graphics/GeometryStreamCollection.h"
#include "feme/Graphics/ImageFixture.h"
#include "feme/Graphics/LayeredRendering.h"
#include "feme/Graphics/LineRasterization.h"
#include "feme/Graphics/Mesh.h"
#include "feme/Graphics/MeshOutput.h"
#include "feme/Graphics/Meshlet.h"
#include "feme/Graphics/Pipeline.h"
#include "feme/Graphics/PreparedDraw.h"
#include "feme/Graphics/StageLink.h"
#include "feme/Graphics/StageStorage.h"
#include "feme/Graphics/TaskPayload.h"
#include "feme/Graphics/TriangleRasterization.h"
#include "feme/Target/CPU/ExecutableStage.h"
#include "feme/Target/CPU/ResourceHeap.h"
#include "feme/Target/CPU/RuntimeABI.h"

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/ThreadPool.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <thread>
#include <vector>

using namespace llvm;

namespace feme::graphics {

namespace {

int32_t readSignedStageValue(const StageStorage &Storage,
                             const SignatureElement &Elt, uint32_t Invocation) {
  uint32_t Bits =
      Storage.readRaw(Elt.ElementID, Elt.FirstComponent, Invocation);
  int32_t Value;
  memcpy(&Value, &Bits, sizeof(Value));
  return Value;
}

AttachmentView sliceAttachmentLayer(const AttachmentView &View,
                                    uint32_t Layer) {
  if (View.Data.empty() || View.ArrayLayers <= 1)
    return View;
  uint64_t LayerSizeBytes = View.Data.size() / View.ArrayLayers;
  uint64_t LayerOffset = getAttachmentLayerByteOffset(Layer, LayerSizeBytes);
  AttachmentView Sliced = View;
  Sliced.Data = View.Data.slice(LayerOffset, LayerSizeBytes);
  Sliced.ArrayLayers = 1;
  return Sliced;
}

uint32_t getDrawLayerCount(const PreparedDraw &Draw) {
  for (const AttachmentView &Attachment : Draw.Attachments)
    if (!Attachment.Data.empty())
      return Attachment.ArrayLayers;
  if (!Draw.DepthStencil.Depth.Data.empty())
    return Draw.DepthStencil.Depth.ArrayLayers;
  if (!Draw.DepthStencil.Stencil.Data.empty())
    return Draw.DepthStencil.Stencil.ArrayLayers;
  return 1;
}

//===----------------------------------------------------------------------===//
// Vertex attribute fetch
//===----------------------------------------------------------------------===//

/// Converts one IEEE-754 binary16 ("half float") bit pattern -- the
/// in-memory representation of a `*_SFLOAT` 16-bit vertex attribute
/// component -- to a `float`. Uses `llvm::APFloat` rather than the CPU
/// runtime's own bitcode-side `femeRTHalfToFloat` (FeMeRuntimeCPU.c): this
/// file runs on the host, not compiled shader IR, so it reuses LLVM's own
/// software conversion instead of duplicating one.
float halfBitsToFloat(uint16_t Bits) {
  APFloat Half(APFloat::IEEEhalf(), APInt(16, Bits));
  bool LosesInfo;
  Half.convert(APFloat::IEEEsingle(), APFloat::rmNearestTiesToEven,
               &LosesInfo);
  return Half.convertToFloat();
}

/// Decodes up to 4 components of \p Format from \p Src into \p Out as
/// 32-bit words matching \p WantType's storage convention (an IEEE-754 bit
/// pattern for `Float`, a sign/zero-extended 32-bit integer otherwise). See
/// the file comment above for the supported format subset.
///
/// (Roadmap L278) \p StartComponent is which of \p Format's own real
/// channels the *first* decoded value corresponds to -- 0 for the common
/// case of a shader input covering a whole vertex attribute from its first
/// channel, but nonzero for a `component`-decorated shader input that only
/// covers a sub-range of a wider bound attribute (the same "SPIR-V's
/// `Component` decoration lets several otherwise-unrelated interface
/// variables share one binding" shape the fragment-output side already
/// needed `findElementsCoveringLocation` for, mirrored here on the
/// vertex-input side -- see `dEQP-VK.glsl.440.linkage.varying.component.
/// vert_in.*`). \p WantComponents decoded values are written to
/// `Out[StartComponent .. StartComponent + WantComponents)`, read from the
/// correspondingly-shifted channels of \p Src (not from \p Src's own
/// first channel) for every per-component format; the one packed format
/// (`R10G10B10A2_UNORM`) unpacks all 4 channels from the same single word
/// regardless, then simply selects the requested sub-range by index.
///
/// (Roadmap L125s) \p WantType's own `UInt` vs `SInt` distinction cannot be
/// trusted for an integer format's own validation check below: per
/// `CanonicalizeStage.cpp`'s `getComponentType` (see its own comment, and
/// L125(u)'s prior fix for the identical limitation on the fragment-output
/// side), a SPIR-V-sourced signature's scalar integer element is *always*
/// reported as `SInt`, regardless of whether the real shader source
/// declared it `int` or `uint` -- LLVM IR's own integer types are signless,
/// so that distinction is lost by the time this pass ever sees the value.
/// A `*_UINT`/`*_SINT`-format attribute bound to a genuinely `uint`-typed
/// shader input therefore always reported `WantType == SInt`, never the
/// `UInt` these checks used to require -- a false-positive rejection of a
/// perfectly valid binding (reduced from
/// `dEQP-VK.pipeline.monolithic.vertex_input.multiple_attributes.
/// binding_one_to_many.attributes.int.ivec2.uint`'s own `uint`-typed
/// `attr2`). Every integer-format branch below therefore accepts *either*
/// `SInt` or `UInt` (the decode itself is bit-identical either way, a
/// plain `memcpy`/zero-extend with no sign-dependent step), while still
/// rejecting `Float`/`Bool` -- the one distinction this signature can
/// still reliably make.
bool isIntegerComponentType(SignatureComponentType Type) {
  return Type == SignatureComponentType::SInt ||
        Type == SignatureComponentType::UInt;
}

/// Decodes an unsigned float with a 5-bit exponent (bias 15) above
/// \p MantissaBits mantissa bits, as `R11G11B10_FLOAT` packs its channels.
float unsignedSmallFloatToFloat(uint32_t Value, uint32_t MantissaBits) {
  uint32_t Mantissa = Value & ((1u << MantissaBits) - 1);
  uint32_t Exponent = (Value >> MantissaBits) & 31;
  if (Exponent == 31)
    return Mantissa ? std::numeric_limits<float>::quiet_NaN()
                    : std::numeric_limits<float>::infinity();
  if (!Exponent)
    return std::ldexp(static_cast<float>(Mantissa),
                      -14 - static_cast<int>(MantissaBits));
  return std::ldexp(static_cast<float>(Mantissa + (1u << MantissaBits)),
                    static_cast<int>(Exponent) - 15 -
                        static_cast<int>(MantissaBits));
}

Error decodeAttribute(cpu::ResourceFormat Format, const uint8_t *Src,
                      uint32_t StartComponent, uint32_t WantComponents,
                      SignatureComponentType WantType,
                      std::array<uint32_t, 4> &Out) {
  auto putFloat = [&](uint32_t I, float F) {
    memcpy(&Out[StartComponent + I], &F, sizeof(float));
  };

  switch (Format) {
  case cpu::ResourceFormat::R32_FLOAT:
  case cpu::ResourceFormat::R32G32_FLOAT:
  case cpu::ResourceFormat::R32G32B32_FLOAT:
  case cpu::ResourceFormat::R32G32B32A32_FLOAT: {
    if (WantType != SignatureComponentType::Float)
      return createStringError(inconvertibleErrorCode(),
                               "vertex attribute format is floating-point "
                               "but the shader input is not");
    for (uint32_t I = 0; I != WantComponents; ++I)
      memcpy(&Out[StartComponent + I], Src + (StartComponent + I) * 4, 4);
    return Error::success();
  }
  case cpu::ResourceFormat::R32_UINT:
  case cpu::ResourceFormat::R32G32_UINT:
  case cpu::ResourceFormat::R32G32B32_UINT:
  case cpu::ResourceFormat::R32G32B32A32_UINT: {
    if (!isIntegerComponentType(WantType))
      return createStringError(inconvertibleErrorCode(),
                               "vertex attribute format is UInt but the "
                               "shader input is not an integer type");
    for (uint32_t I = 0; I != WantComponents; ++I)
      memcpy(&Out[StartComponent + I], Src + (StartComponent + I) * 4, 4);
    return Error::success();
  }
  case cpu::ResourceFormat::R32_SINT:
  case cpu::ResourceFormat::R32G32_SINT:
  case cpu::ResourceFormat::R32G32B32_SINT:
  case cpu::ResourceFormat::R32G32B32A32_SINT: {
    if (!isIntegerComponentType(WantType))
      return createStringError(inconvertibleErrorCode(),
                               "vertex attribute format is SInt but the "
                               "shader input is not an integer type");
    for (uint32_t I = 0; I != WantComponents; ++I)
      memcpy(&Out[StartComponent + I], Src + (StartComponent + I) * 4, 4);
    return Error::success();
  }
  case cpu::ResourceFormat::R8_UNORM:
  case cpu::ResourceFormat::R8G8_UNORM:
  case cpu::ResourceFormat::R8G8B8A8_UNORM:
  case cpu::ResourceFormat::R8G8B8A8_UNORM_SRGB: {
    if (WantType != SignatureComponentType::Float)
      return createStringError(inconvertibleErrorCode(),
                               "*_UNORM vertex attribute requires a "
                               "floating-point shader input");
    for (uint32_t I = 0; I != WantComponents; ++I)
      putFloat(I, Src[StartComponent + I] / 255.0f);
    return Error::success();
  }
  // (Roadmap H8t) `B8G8R8A8_UNORM`: the same 1-byte-per-component UNORM
  // conversion as `R8G8B8A8_UNORM` above, but the memory order is B, G,
  // R, A (mirroring `ImageFixture.cpp`'s own `packClearColor`/
  // `unpackColor` swizzle for this format) while the decoded, logical
  // component order handed to the shader is still R, G, B, A.
  case cpu::ResourceFormat::B8G8R8A8_UNORM: {
    if (WantType != SignatureComponentType::Float)
      return createStringError(inconvertibleErrorCode(),
                               "*_UNORM vertex attribute requires a "
                               "floating-point shader input");
    static const uint32_t Swizzle[4] = {2, 1, 0, 3};
    for (uint32_t I = 0; I != WantComponents; ++I)
      putFloat(I, Src[Swizzle[StartComponent + I]] / 255.0f);
    return Error::success();
  }
  case cpu::ResourceFormat::R8_SNORM:
  case cpu::ResourceFormat::R8G8_SNORM:
  case cpu::ResourceFormat::R8G8B8A8_SNORM: {
    if (WantType != SignatureComponentType::Float)
      return createStringError(inconvertibleErrorCode(),
                               "*_SNORM vertex attribute requires a "
                               "floating-point shader input");
    // Scaling by the reciprocal rather than dividing matches stock WARP bit
    // for bit; it can differ from the quotient in the last place. The 16-bit
    // case below does the same.
    for (uint32_t I = 0; I != WantComponents; ++I)
      putFloat(I, std::clamp(static_cast<int8_t>(Src[StartComponent + I]) *
                                 (1.0f / 127.0f),
                             -1.0f, 1.0f));
    return Error::success();
  }
  case cpu::ResourceFormat::R8_UINT:
  case cpu::ResourceFormat::R8G8_UINT:
  case cpu::ResourceFormat::R8G8B8A8_UINT: {
    if (!isIntegerComponentType(WantType))
      return createStringError(inconvertibleErrorCode(),
                               "*_UINT vertex attribute requires an integer "
                               "shader input");
    for (uint32_t I = 0; I != WantComponents; ++I)
      Out[StartComponent + I] = Src[StartComponent + I];
    return Error::success();
  }
  case cpu::ResourceFormat::R8_SINT:
  case cpu::ResourceFormat::R8G8_SINT:
  case cpu::ResourceFormat::R8G8B8A8_SINT: {
    if (!isIntegerComponentType(WantType))
      return createStringError(inconvertibleErrorCode(),
                               "*_SINT vertex attribute requires an integer "
                               "shader input");
    for (uint32_t I = 0; I != WantComponents; ++I)
      Out[StartComponent + I] = static_cast<uint32_t>(
          static_cast<int32_t>(static_cast<int8_t>(Src[StartComponent + I])));
    return Error::success();
  }
  // (Roadmap H8b) The 16-bit-per-component families: `R16_*`, `R16G16_*`,
  // and `R16G16B16A16_*` decode identically to their `R8*`/`R32*`
  // counterparts above, just 2 bytes per component instead of 1 or 4.
  case cpu::ResourceFormat::R16_UNORM:
  case cpu::ResourceFormat::R16G16_UNORM:
  case cpu::ResourceFormat::R16G16B16A16_UNORM: {
    if (WantType != SignatureComponentType::Float)
      return createStringError(inconvertibleErrorCode(),
                               "*_UNORM vertex attribute requires a "
                               "floating-point shader input");
    for (uint32_t I = 0; I != WantComponents; ++I) {
      uint16_t V;
      memcpy(&V, Src + (StartComponent + I) * 2, 2);
      putFloat(I, V / 65535.0f);
    }
    return Error::success();
  }
  case cpu::ResourceFormat::R16_SNORM:
  case cpu::ResourceFormat::R16G16_SNORM:
  case cpu::ResourceFormat::R16G16B16A16_SNORM: {
    if (WantType != SignatureComponentType::Float)
      return createStringError(inconvertibleErrorCode(),
                               "*_SNORM vertex attribute requires a "
                               "floating-point shader input");
    for (uint32_t I = 0; I != WantComponents; ++I) {
      int16_t V;
      memcpy(&V, Src + (StartComponent + I) * 2, 2);
      putFloat(I, std::clamp(V * (1.0f / 32767.0f), -1.0f, 1.0f));
    }
    return Error::success();
  }
  case cpu::ResourceFormat::R16_UINT:
  case cpu::ResourceFormat::R16G16_UINT:
  case cpu::ResourceFormat::R16G16B16A16_UINT: {
    if (!isIntegerComponentType(WantType))
      return createStringError(inconvertibleErrorCode(),
                               "*_UINT vertex attribute requires an integer "
                               "shader input");
    for (uint32_t I = 0; I != WantComponents; ++I) {
      uint16_t V;
      memcpy(&V, Src + (StartComponent + I) * 2, 2);
      Out[StartComponent + I] = V;
    }
    return Error::success();
  }
  case cpu::ResourceFormat::R16_SINT:
  case cpu::ResourceFormat::R16G16_SINT:
  case cpu::ResourceFormat::R16G16B16A16_SINT: {
    if (!isIntegerComponentType(WantType))
      return createStringError(inconvertibleErrorCode(),
                               "*_SINT vertex attribute requires an integer "
                               "shader input");
    for (uint32_t I = 0; I != WantComponents; ++I) {
      int16_t V;
      memcpy(&V, Src + (StartComponent + I) * 2, 2);
      Out[StartComponent + I] = static_cast<uint32_t>(static_cast<int32_t>(V));
    }
    return Error::success();
  }
  case cpu::ResourceFormat::R16_FLOAT:
  case cpu::ResourceFormat::R16G16_FLOAT:
  case cpu::ResourceFormat::R16G16B16A16_FLOAT: {
    if (WantType != SignatureComponentType::Float)
      return createStringError(inconvertibleErrorCode(),
                               "*_SFLOAT vertex attribute requires a "
                               "floating-point shader input");
    for (uint32_t I = 0; I != WantComponents; ++I) {
      uint16_t Bits;
      memcpy(&Bits, Src + (StartComponent + I) * 2, 2);
      putFloat(I, halfBitsToFloat(Bits));
    }
    return Error::success();
  }
  // (Roadmap H8h) `R10G10B10A2_UNORM` (`VK_FORMAT_A2B10G10R10_UNORM_
  // PACK32`): unlike every case above, this is one packed 32-bit word --
  // from the MSB down, 2 bits of A, 10 bits each of B/G/R -- not "N bytes
  // per component", so all `WantComponents` are unpacked from the same
  // single 4-byte read. Mirrors `FeMeRuntimeCPU.c`'s
  // `femeRTUnpackR10G10B10A2Unorm` bit layout, reimplemented here (rather
  // than called directly) since this is host C++ code, not compiled
  // shader IR, matching `halfBitsToFloat`'s own precedent above.
  case cpu::ResourceFormat::R10G10B10A2_UNORM: {
    if (WantType != SignatureComponentType::Float)
      return createStringError(inconvertibleErrorCode(),
                               "*_UNORM vertex attribute requires a "
                               "floating-point shader input");
    uint32_t Raw;
    memcpy(&Raw, Src, 4);
    float Components[4] = {
        (Raw & 0x3FFu) / 1023.0f,
        ((Raw >> 10) & 0x3FFu) / 1023.0f,
        ((Raw >> 20) & 0x3FFu) / 1023.0f,
        ((Raw >> 30) & 0x3u) / 3.0f,
    };
    for (uint32_t I = 0; I != WantComponents; ++I)
      putFloat(I, Components[StartComponent + I]);
    return Error::success();
  }
  // `R10G10B10A2_UINT` and `R11G11B10_FLOAT` are single packed 32-bit words
  // like `R10G10B10A2_UNORM` above, red in the low bits.
  case cpu::ResourceFormat::R10G10B10A2_UINT: {
    if (!isIntegerComponentType(WantType))
      return createStringError(inconvertibleErrorCode(),
                               "*_UINT vertex attribute requires an integer "
                               "shader input");
    uint32_t Raw;
    memcpy(&Raw, Src, 4);
    uint32_t Components[4] = {Raw & 0x3FFu, (Raw >> 10) & 0x3FFu,
                              (Raw >> 20) & 0x3FFu, Raw >> 30};
    for (uint32_t I = 0; I != WantComponents; ++I)
      Out[StartComponent + I] = Components[StartComponent + I];
    return Error::success();
  }
  case cpu::ResourceFormat::R11G11B10_FLOAT: {
    if (WantType != SignatureComponentType::Float)
      return createStringError(inconvertibleErrorCode(),
                               "*_UFLOAT vertex attribute requires a "
                               "floating-point shader input");
    uint32_t Raw;
    memcpy(&Raw, Src, 4);
    float Components[3] = {unsignedSmallFloatToFloat(Raw & 0x7FFu, 6),
                           unsignedSmallFloatToFloat((Raw >> 11) & 0x7FFu, 6),
                           unsignedSmallFloatToFloat(Raw >> 22, 5)};
    for (uint32_t I = 0; I != WantComponents; ++I)
      putFloat(I, Components[StartComponent + I]);
    return Error::success();
  }
  default:
    return createStringError(inconvertibleErrorCode(),
                             "vertex attribute format is not yet supported "
                             "(mechanical, added on demand)");
  }
}

/// Describes how `decodeAttribute` reads \p Format's components from
/// memory: \p FetchByteSize bytes produce \p ComponentsPerFetch components
/// at once, available in full or not at all (never partially per
/// component). Every format `decodeAttribute` implemented before roadmap
/// H8h read one component per fetch (`ComponentsPerFetch == 1`,
/// `FetchByteSize` equal to that one component's own byte size, matching
/// this function's original, simpler "per-component byte size" framing) --
/// `R10G10B10A2_UNORM` (roadmap H8h) is the first format where a single
/// fetch instead produces every component together, since it is one packed
/// 32-bit word rather than one memory span per component.
///
/// \p ChannelCount (roadmap L79) is the format's own real, fixed channel
/// count -- e.g. 2 for `R32G32_FLOAT` -- distinct from `ComponentsPerFetch`
/// (an atomic fetch *granularity*, not a component-count limit: it stays 4
/// for `R10G10B10A2_UNORM`, which has both `ChannelCount ==
/// ComponentsPerFetch == 4`, but is 1 for every other format here even
/// though, say, `R32G32B32A32_FLOAT`'s own `ChannelCount` is 4). A shader
/// input declaring more components than this must have the rest defaulted
/// rather than decoded from adjacent memory -- see the vertex-attribute
/// fetch loop below, which is the only reader of this field.
struct AttributeFetchLayout {
  uint32_t FetchByteSize;
  uint32_t ComponentsPerFetch;
  uint32_t ChannelCount;
};

/// Distinct from ImageFixture.cpp's texel-encoding table: this one
/// describes what `decodeAttribute` reads, not how a fixture stores a full
/// texel.
Expected<AttributeFetchLayout>
attributeFetchLayout(cpu::ResourceFormat Format) {
  auto PerComponent = [](uint32_t ByteSize, uint32_t Channels) {
    return AttributeFetchLayout{ByteSize, 1, Channels};
  };
  switch (Format) {
  case cpu::ResourceFormat::R32_FLOAT:
  case cpu::ResourceFormat::R32_UINT:
  case cpu::ResourceFormat::R32_SINT:
    return PerComponent(4, 1);
  case cpu::ResourceFormat::R32G32_FLOAT:
  case cpu::ResourceFormat::R32G32_UINT:
  case cpu::ResourceFormat::R32G32_SINT:
    return PerComponent(4, 2);
  case cpu::ResourceFormat::R32G32B32_FLOAT:
  case cpu::ResourceFormat::R32G32B32_UINT:
  case cpu::ResourceFormat::R32G32B32_SINT:
    return PerComponent(4, 3);
  case cpu::ResourceFormat::R32G32B32A32_FLOAT:
  case cpu::ResourceFormat::R32G32B32A32_UINT:
  case cpu::ResourceFormat::R32G32B32A32_SINT:
    return PerComponent(4, 4);
  case cpu::ResourceFormat::R8_UNORM:
  case cpu::ResourceFormat::R8_SNORM:
  case cpu::ResourceFormat::R8_UINT:
  case cpu::ResourceFormat::R8_SINT:
    return PerComponent(1, 1);
  case cpu::ResourceFormat::R8G8_UNORM:
  case cpu::ResourceFormat::R8G8_SNORM:
  case cpu::ResourceFormat::R8G8_UINT:
  case cpu::ResourceFormat::R8G8_SINT:
    return PerComponent(1, 2);
  case cpu::ResourceFormat::R8G8B8A8_UNORM:
  case cpu::ResourceFormat::R8G8B8A8_UNORM_SRGB:
  case cpu::ResourceFormat::R8G8B8A8_SNORM:
  case cpu::ResourceFormat::R8G8B8A8_UINT:
  case cpu::ResourceFormat::R8G8B8A8_SINT:
  // (Roadmap H8t) `B8G8R8A8_UNORM`: same 1-byte-per-component layout as
  // `R8G8B8A8_UNORM` above, just reordered in memory.
  case cpu::ResourceFormat::B8G8R8A8_UNORM:
    return PerComponent(1, 4);
  // (Roadmap H8b) The 16-bit-per-component families.
  case cpu::ResourceFormat::R16_UNORM:
  case cpu::ResourceFormat::R16_SNORM:
  case cpu::ResourceFormat::R16_UINT:
  case cpu::ResourceFormat::R16_SINT:
  case cpu::ResourceFormat::R16_FLOAT:
    return PerComponent(2, 1);
  case cpu::ResourceFormat::R16G16_UNORM:
  case cpu::ResourceFormat::R16G16_SNORM:
  case cpu::ResourceFormat::R16G16_UINT:
  case cpu::ResourceFormat::R16G16_SINT:
  case cpu::ResourceFormat::R16G16_FLOAT:
    return PerComponent(2, 2);
  case cpu::ResourceFormat::R16G16B16A16_UNORM:
  case cpu::ResourceFormat::R16G16B16A16_SNORM:
  case cpu::ResourceFormat::R16G16B16A16_UINT:
  case cpu::ResourceFormat::R16G16B16A16_SINT:
  case cpu::ResourceFormat::R16G16B16A16_FLOAT:
    return PerComponent(2, 4);
  // (Roadmap H8h) `R10G10B10A2_UNORM`: one 4-byte fetch produces all 4
  // components at once (available in full or not at all), unlike every
  // `PerComponent` case above.
  case cpu::ResourceFormat::R10G10B10A2_UNORM:
  case cpu::ResourceFormat::R10G10B10A2_UINT:
    return AttributeFetchLayout{4, 4, 4};
  case cpu::ResourceFormat::R11G11B10_FLOAT:
    return AttributeFetchLayout{4, 3, 3};
  default:
    return createStringError(inconvertibleErrorCode(),
                             "vertex attribute format is not yet supported "
                             "(mechanical, added on demand)");
  }
}

//===----------------------------------------------------------------------===//
// Rasterizer-side data model
//===----------------------------------------------------------------------===//

/// One matched vertex-output/fragment-input varying, linked by location
/// (`SignatureElement::Location`, "Normalized pipeline"'s Vulkan-style
/// linkage) since no `StageInterfaceMap` exists yet.
struct LinkedVarying {
  uint32_t VSElementID;
  uint32_t FSElementID;
  uint32_t ComponentCount;
  uint32_t RowCount;
  SignatureComponentType ComponentType;
  SignatureInterpolationMode Interpolation;
  /// (Roadmap L94(h)) The producer/consumer elements' own `FirstComponent`
  /// (SPIR-V's `Component` decoration): `StageStorage::readRaw`/`writeRaw`
  /// address a component by its absolute index within the whole
  /// `Location` (0-3), not relative to the element's own sub-range, so a
  /// local varying index `C` in `[0, ComponentCount)` below must be
  /// offset by the matching side's own `FirstComponent` before reading/
  /// writing -- otherwise a `Component`-packed varying (one that does not
  /// start at component 0) silently reads/writes the wrong lanes of its
  /// stage's storage.
  uint32_t SourceFirstComponent = 0;
  uint32_t DestFirstComponent = 0;
};

/// `LinkedVarying::VSElementID` of the synthetic `SV_Barycentrics` varying,
/// which no pre-rasterization stage writes.
constexpr uint32_t SyntheticBarycentricsElementID = ~0u;

/// One post-vertex-shader vertex: clip-space position plus every linked
/// varying's raw 32-bit words (IEEE-754 bits for a `Float` component,
/// otherwise the integer value), flattened in `LinkedVarying` order. Used
/// through clipping (where `Float` components are lerped and others are
/// carried from the first operand, see the file comment above) and
/// rasterization (where they become the fragment stage's per-lane inputs).
struct RasterVertex {
  std::array<float, 4> Clip;
  SmallVector<uint32_t, 8> Varyings;
  /// (roadmap H7e) The last pre-rasterization stage's own
  /// `SignatureSystemValue::PointSize` output, read by a point-topology
  /// primitive's own quad expansion; meaningless for a triangle/line
  /// primitive's vertices. Defaults to Vulkan's own documented fallback
  /// for an unwritten `gl_PointSize` (1.0).
  float PointSize = 1.0f;
  /// (roadmap H7h) `gl_ClipDistance`: up to `maxClipDistances` (8) planes'
  /// worth of arbitrary application-supplied clip-plane distances, one
  /// real half-space clip per declared plane (`clipTriangle`'s own
  /// per-plane loop); only the first `SignatureElement::RowCount`
  /// (`VSClipDistance`, roadmap H7h) entries are ever declared/populated,
  /// the rest staying at the harmless default `0.0`.
  std::array<float, 8> ClipDistances{};
  /// (roadmap H7h) `gl_CullDistance`: up to `maxCullDistances` (8) planes,
  /// each testing whether every vertex of a primitive has a *negative*
  /// value for the same plane index (`isCulledByCullDistance`) -- a whole
  /// primitive is discarded before it ever reaches clipping if so.
  std::array<float, 8> CullDistances{};
};

RasterVertex lerpVertex(const RasterVertex &A, const RasterVertex &B, float T,
                        ArrayRef<LinkedVarying> Varyings) {
  RasterVertex Out;
  Out.PointSize = A.PointSize;
  for (unsigned I = 0; I != 4; ++I)
    Out.Clip[I] = A.Clip[I] + (B.Clip[I] - A.Clip[I]) * T;
  // (roadmap H7h) An ordinary, linearly-interpolated `Float` value, like
  // any other varying -- needed so a later clip-distance plane's own
  // evaluation (`clipTriangle`'s per-plane loop) sees a consistent value
  // at a vertex clipping against an *earlier* plane introduced.
  for (unsigned I = 0; I != A.ClipDistances.size(); ++I)
    Out.ClipDistances[I] =
        A.ClipDistances[I] + (B.ClipDistances[I] - A.ClipDistances[I]) * T;
  Out.CullDistances = A.CullDistances;
  Out.Varyings.resize(A.Varyings.size());
  // A `Flat` varying keeps \p A's value: line callers pass the provoking
  // vertex as \p A, and `clipTriangle` restores the provoking value itself.
  unsigned Idx = 0;
  for (const LinkedVarying &V : Varyings) {
    for (unsigned Row = 0; Row != V.RowCount; ++Row) {
      for (unsigned C = 0; C != V.ComponentCount; ++C, ++Idx) {
        if (V.ComponentType == SignatureComponentType::Float &&
            V.Interpolation != SignatureInterpolationMode::Flat) {
          float Av, Bv;
          memcpy(&Av, &A.Varyings[Idx], 4);
          memcpy(&Bv, &B.Varyings[Idx], 4);
          float R = Av + (Bv - Av) * T;
          memcpy(&Out.Varyings[Idx], &R, 4);
        } else {
          Out.Varyings[Idx] = A.Varyings[Idx];
        }
      }
    }
  }
  return Out;
}

/// One homogeneous clip-space half-space, `Distance(V) >= 0` meaning
/// "inside". Sutherland-Hodgman clips a polygon against each of these in
/// turn (see the file comment above's guard-band-plane note). (Roadmap
/// H7h) Takes the whole `RasterVertex`, not just its clip-space position,
/// so a `gl_ClipDistance`-plane's own distance function (the shader's own
/// per-vertex output, not derived from `Clip` at all) can share this same
/// Sutherland-Hodgman machinery as the fixed frustum planes.
constexpr float ClipEpsilon = 1e-5f;

using PlaneDistanceFn = std::function<float(const RasterVertex &)>;

std::vector<RasterVertex>
clipAgainstPlane(std::vector<RasterVertex> In, const PlaneDistanceFn &Distance,
                 ArrayRef<LinkedVarying> Varyings) {
  if (In.empty())
    return In;
  std::vector<RasterVertex> Out;
  for (size_t I = 0; I != In.size(); ++I) {
    const RasterVertex &Cur = In[I];
    const RasterVertex &Prev = In[(I + In.size() - 1) % In.size()];
    float DCur = Distance(Cur);
    float DPrev = Distance(Prev);
    bool CurIn = DCur >= 0.0f;
    bool PrevIn = DPrev >= 0.0f;
    if (CurIn != PrevIn) {
      float T = DPrev / (DPrev - DCur);
      Out.push_back(lerpVertex(Prev, Cur, T, Varyings));
    }
    if (CurIn)
      Out.push_back(Cur);
  }
  return Out;
}

/// (roadmap H7k) The far ("Z <= W") clip-space half-space -- factored out
/// to file scope (rather than an inline lambda local to `clipTriangle`'s
/// own `FrustumPlanes`) so a `Point`/`Line`-class primitive, which never
/// calls `clipTriangle` at all, can share exactly the same near/far test
/// `pointPassesDepthClip`/`clipLineDepthRange` below need.
float farPlaneDistance(const RasterVertex &V) { return V.Clip[3] - V.Clip[2]; }
/// (roadmap H7k) The near ("Z >= 0") clip-space half-space; see
/// `farPlaneDistance`'s own comment.
float nearPlaneDistance(const RasterVertex &V) { return V.Clip[2]; }

std::vector<RasterVertex> clipTriangle(std::array<RasterVertex, 3> Tri,
                                       ArrayRef<LinkedVarying> Varyings,
                                       bool DepthClampEnable,
                                       unsigned ClipDistanceCount = 0) {
  std::vector<RasterVertex> Poly(Tri.begin(), Tri.end());
  static const PlaneDistanceFn FrustumPlanes[] = {
      [](const RasterVertex &V) { return V.Clip[3] - ClipEpsilon; },
      [](const RasterVertex &V) { return V.Clip[3] - V.Clip[0]; },
      [](const RasterVertex &V) { return V.Clip[3] + V.Clip[0]; },
      [](const RasterVertex &V) { return V.Clip[3] - V.Clip[1]; },
      [](const RasterVertex &V) { return V.Clip[3] + V.Clip[1]; },
      farPlaneDistance,
      nearPlaneDistance,
  };
  // (roadmap H7d) `depthClampEnable`: per the Vulkan spec, a primitive is
  // *not* clipped against the near/far planes when depth clamp is
  // enabled -- its fragments' depths are clamped to the viewport's
  // `[minDepth, maxDepth]` range instead (`projectVertex`'s own
  // `DepthClampEnable` parameter). The near-eye guard (`Planes[0]`) and
  // the four XY side planes (`Planes[1..4]`) always still run regardless:
  // only the last two entries above are the actual near/far Z-clip
  // planes.
  size_t PlaneCount =
      DepthClampEnable ? std::size(FrustumPlanes) - 2 : std::size(FrustumPlanes);
  for (size_t I = 0; I != PlaneCount; ++I) {
    Poly = clipAgainstPlane(std::move(Poly), FrustumPlanes[I], Varyings);
    if (Poly.size() < 3)
      return {};
  }
  // (roadmap H7h) `gl_ClipDistance`: each declared plane is an ordinary
  // arbitrary half-space clip against the shader's own per-vertex output
  // value directly (rather than a value derived from clip-space
  // position), applied after the fixed frustum planes above -- Vulkan
  // does not specify a relative order between the two clip families, and
  // this project's own guard-band note already documents that clip order
  // is otherwise unconstrained.
  for (unsigned I = 0; I != ClipDistanceCount; ++I) {
    Poly = clipAgainstPlane(
        std::move(Poly),
        [I](const RasterVertex &V) { return V.ClipDistances[I]; }, Varyings);
    if (Poly.size() < 3)
      return {};
  }
  // A `Flat` varying takes the original primitive's provoking vertex's
  // value, but the polygon's first vertex may be a clip-introduced one whose
  // lerped value (and the fan triangulation reading `Poly[0]`) would
  // otherwise leak into the flat input.
  size_t Idx = 0;
  for (const LinkedVarying &V : Varyings) {
    size_t Count = size_t(V.RowCount) * V.ComponentCount;
    if (V.Interpolation == SignatureInterpolationMode::Flat)
      for (RasterVertex &Out : Poly)
        std::copy_n(Tri[0].Varyings.begin() + Idx, Count,
                    Out.Varyings.begin() + Idx);
    Idx += Count;
  }
  return Poly;
}

/// (roadmap H7k) Whether a `Point`-class primitive's single vertex passes
/// the near/far Z test, honoring the same `DepthClampEnable` convention
/// `clipTriangle` already uses (skip the near/far test entirely -- the
/// per-fragment depth clamp handles it instead). Unlike a triangle
/// (partially clippable via Sutherland-Hodgman) or a line (partially
/// clippable to its valid sub-segment, see `clipLineDepthRange` below), a
/// point is an all-or-nothing primitive: Vulkan has no notion of "half a
/// point", so this is a simple accept/reject test, not a clip. Before
/// this, no `Point`/`Line`-class primitive was tested against the near/far
/// planes at all (only the degenerate-`W` guard `ClipEpsilon` already
/// tests in the caller) -- confirmed via a real `deqp-vk` reproduction of
/// `dEQP-VK.clipping.clip_volume.depth_clamp.point_list` that every one of
/// its 5 points still rendered regardless of `depthClampEnable`,
/// including the 2 whose Z lies behind the near plane (a rasterizer bug
/// distinct from -- and, on real reproduction, the actual root cause
/// blocking this CTS case instead of -- this row's own originally
/// hypothesized coverage-tie-break gap at an exact pixel-grid-aligned
/// quad center, which a direct probe found already renders exactly one
/// consistent covered pixel per corner as the top-left rule intends).
bool pointPassesDepthClip(const RasterVertex &V, bool DepthClampEnable) {
  if (DepthClampEnable)
    return true;
  return nearPlaneDistance(V) >= 0.0f && farPlaneDistance(V) >= 0.0f;
}

/// (roadmap H7k) Clips a `Line`-class primitive's 2-vertex segment against
/// the near/far Z planes, honoring the same `DepthClampEnable` convention
/// as `clipTriangle`/`pointPassesDepthClip` above. Unlike a point, a line
/// segment *can* be partially valid (one endpoint behind the near plane,
/// the other in front): this returns the clipped sub-segment (possibly
/// the original segment unchanged, or with one endpoint replaced by the
/// plane intersection via the same `lerpVertex` interpolation
/// `clipAgainstPlane` uses for a triangle edge) rather than an
/// all-or-nothing decision, or `std::nullopt` if the whole segment lies
/// outside both planes.
std::optional<std::array<RasterVertex, 2>>
clipLineDepthRange(RasterVertex A, RasterVertex B,
                   ArrayRef<LinkedVarying> Varyings, bool DepthClampEnable) {
  if (DepthClampEnable)
    return std::array<RasterVertex, 2>{A, B};
  for (const PlaneDistanceFn &Distance :
       {PlaneDistanceFn(nearPlaneDistance), PlaneDistanceFn(farPlaneDistance)}) {
    float DA = Distance(A), DB = Distance(B);
    bool AIn = DA >= 0.0f, BIn = DB >= 0.0f;
    if (!AIn && !BIn)
      return std::nullopt;
    if (AIn != BIn) {
      float T = DA / (DA - DB);
      RasterVertex Mid = lerpVertex(A, B, T, Varyings);
      if (AIn)
        B = Mid;
      else
        A = Mid;
    }
  }
  return std::array<RasterVertex, 2>{A, B};
}

/// (roadmap H7h) `gl_CullDistance`: per the Vulkan spec, a point, line or
/// polygon primitive is discarded outright, before it ever reaches
/// clipping, if any one declared cull-plane index has a *negative* value
/// at every one of the primitive's own vertices (each vertex may cull on a
/// different plane, but a primitive only culls when the *same* plane
/// index is negative for all of them).
bool isCulledByCullDistance(ArrayRef<RasterVertex> Vertices,
                           unsigned CullDistanceCount) {
  for (unsigned I = 0; I != CullDistanceCount; ++I) {
    if (llvm::all_of(Vertices, [I](const RasterVertex &V) {
          return V.CullDistances[I] < 0.0f;
        }))
      return true;
  }
  return false;
}

/// Direct3D conservative rasterization (tier 3) of one triangle, modelled
/// on stock WARP's observable coverage. Coordinates are 16.8 fixed-point
/// pixels in the stage's vertex order; the result lists each row's covered
/// pixels [Left, Right) from row Top.
struct ConservativeCoverage {
  int32_t Top = 0;
  std::vector<std::array<int32_t, 2>> Rows;
};

/// The rectangle a conservative triangle may cover: the viewport and
/// scissor intersection, in pixels.
struct ConservativeClip {
  int32_t Left, Top, Right, Bottom;
};

/// One clipped, culled, viewport-transformed triangle ready for rasterization.
struct ScreenTriangle {
  std::array<std::array<float, 2>, 3> Pos; // pixel-space x/y
  std::array<float, 3> InvW;               // 1/clip-space w, for SV_Position.w
  std::array<float, 3> Depth;              // viewport-mapped depth
  /// (roadmap H7d) `depthClampEnable`'s single choke point: the owning
  /// pipeline's viewport `[minDepth, maxDepth]` range (already sorted
  /// low/high), applied to each fragment's *interpolated* depth -- see
  /// `projectVertex`'s comment for why this can't happen any earlier,
  /// per-vertex. Left at the default `[0, 1]` (harmless either way) when
  /// depth clamp is disabled, since it's simply never consulted then.
  float DepthClampLo = 0.0f;
  float DepthClampHi = 1.0f;
  /// (roadmap L331) `depthBiasEnable`'s constant/slope offset for this
  /// triangle, applied *once* to the already bary-interpolated
  /// per-fragment depth (not baked into `Depth[0..2]` before
  /// interpolation) -- see the bias-application block's own comment in
  /// the triangle-setup loop above for why: three independently-rounded
  /// per-vertex additions followed by a bary-interpolated sum can
  /// silently swallow a small bias that a single post-interpolation
  /// addition reliably preserves. `0.0f` (a no-op addition) when depth
  /// bias is disabled.
  float DepthBiasOffset = 0.0f;
  std::array<const uint32_t *, 3> Varyings; // pointer into owning storage
  /// (W4 slice 2) The original (pre-clip, assembly-order) primitive's raw
  /// vertex varyings, read by `GetAttributeAtVertex`. Null for a point or
  /// line expansion, where `Varyings` is used instead.
  std::array<const uint32_t *, 3> OrigVaryings{};
  bool FrontFacing;
  uint32_t PrimitiveID;
  uint32_t TargetLayer = 0;
  // The `gl_Layer`/`SV_RenderTargetArrayIndex` value a fragment shader reads.
  uint32_t ShaderLayer = 0;
  // (Roadmap H3a) The resolved `gl_ViewportIndex` value, carried through to
  // `FemeFragmentInvocation::ViewportIndex` for a fragment shader reading it
  // back as an input -- see `PrimitiveState::ViewportIndex`'s own comment.
  uint32_t ViewportIndex = 0;
  int32_t ScissorMinX = 0;
  int32_t ScissorMinY = 0;
  int32_t ScissorMaxX = 0;
  int32_t ScissorMaxY = 0;
  /// (roadmap F5) Whether this synthetic triangle is one half of a line
  /// primitive's quad expansion: gates whether `EdgeDistance`/`ArcLength`
  /// below are consulted at all (a point or real triangle primitive
  /// leaves them at 0, meaningless).
  bool IsLine = false;
  /// (roadmap F5) Each corner's signed perpendicular distance in pixels
  /// from the line's centerline (positive on one side, negative on the
  /// other): interpolated per-pixel to drive `RectangularSmooth`'s
  /// antialiasing coverage (see `LineRasterizationMode`'s comment).
  std::array<float, 3> EdgeDistance{0.0f, 0.0f, 0.0f};
  /// (roadmap F5) Each corner's distance in pixels along the line's
  /// length from the start of its containing line-list segment or
  /// line-strip (a strip's distance keeps accumulating across its
  /// segments, matching Vulkan's "continuously stippled" connected-strip
  /// behavior): interpolated per-sample to drive the stipple pattern
  /// test.
  std::array<float, 3> ArcLength{0.0f, 0.0f, 0.0f};
  /// (Roadmap L280) Each corner's `gl_PointCoord` `(s, t)` value, `(0, 0)`
  /// at the point sprite's top-left corner through `(1, 1)` at its
  /// bottom-right -- meaningful only for a point primitive's own quad
  /// expansion (`emitPointQuad`); left at the default `(0, 0)` for a
  /// line/real-triangle synthetic triangle, meaningless there.
  std::array<float, 3> PointCoordS{0.0f, 0.0f, 0.0f};
  std::array<float, 3> PointCoordT{0.0f, 0.0f, 0.0f};
  /// (W4 slice 3) Direct3D conservative rasterization: `Cover` replaces
  /// the sample tests, covering every sample of its pixels, and
  /// `CoverBounds` the bounding box. A degenerate triangle shades with its
  /// first vertex's attributes (`ConstantAttributes`). `InnerPlanes` holds
  /// `SV_InnerCoverage`'s test when `HasInner`.
  bool Conservative = false;
  bool ConstantAttributes = false;
  bool HasInner = false;
  ConservativeCoverage Cover;
  ConservativeClip CoverBounds{0, 0, 0, 0};
  std::array<float, 6> InnerPlanes{};
  bool covers(int32_t PX, int32_t PY) const {
    if (PY < Cover.Top || PY >= Cover.Top + int32_t(Cover.Rows.size()))
      return false;
    const auto &Row = Cover.Rows[PY - Cover.Top];
    return PX >= Row[0] && PX < Row[1];
  }
};

} // namespace

//===----------------------------------------------------------------------===//
// executeDraws
//===----------------------------------------------------------------------===//

namespace {

constexpr int32_t TileSize = 16;

/// Barycentric edge function for the directed edge A->B evaluated at P, in
/// pixel-space (y increasing downward). For a positively-wound triangle (by
/// this same function), a point is inside when all three of its edges'
/// values are non-negative (see the top-left rule application below).
float edgeFn(std::array<float, 2> A, std::array<float, 2> B,
             std::array<float, 2> P) {
  return (P[0] - A[0]) * (B[1] - A[1]) - (P[1] - A[1]) * (B[0] - A[0]);
}

/// Whether the directed edge A->B is a "top" or "left" edge of a
/// positively-wound (by `edgeFn`) triangle in pixel space (y increasing
/// downward) -- the tie-break rule ("Rasterization correctness": "top-left
/// fill") that gives an edge shared by two triangles exactly one owner,
/// and (roadmap H4j) gives a lone triangle's own outer boundary (no
/// sharing triangle at all, e.g. a tessellated domain's own edge against
/// the clear color) a single, well-defined inside/outside answer at any
/// sample that lands exactly on it. A "positively-wound" triangle here
/// (`edgeFn(Pos0, Pos1, Pos2) > 0`, guaranteed for every triangle that
/// reaches the coverage test below, see the `SArea < 0.0f` reorder in the
/// triangle-assembly loop above) walks its boundary such that a "top"
/// edge is exactly horizontal and points *leftward* (`Dx < 0`, since the
/// interior lies below it) and a "left" edge points *downward* (`Dy > 0`,
/// since the interior lies to its right); their complements ("bottom":
/// horizontal and rightward, "right": upward) are correctly excluded.
bool isTopLeftEdge(std::array<float, 2> A, std::array<float, 2> B) {
  float Dy = B[1] - A[1];
  float Dx = B[0] - A[0];
  return (Dy == 0.0f && Dx < 0.0f) || Dy > 0.0f;
}

int64_t conservativeDeterminant(const std::array<int32_t, 3> &X,
                                const std::array<int32_t, 3> &Y) {
  return int64_t(X[1] - X[0]) * (Y[2] - Y[0]) -
         int64_t(X[2] - X[0]) * (Y[1] - Y[0]);
}

/// The first pixel of row `SampleY` (16.8, at the row's pixel centers) whose
/// center is at or right of the edge from (TopX, TopY) down to (BottomX,
/// BottomY), stepped with a 22.42 fixed-point slope like stock's edge
/// iterator.
int32_t conservativeEdgeX(int32_t TopX, int32_t TopY, int32_t BottomX,
                          int32_t BottomY, int32_t SampleY) {
  uint32_t DeltaY = uint32_t(BottomY - TopY);
  uint64_t Tangent;
  if (TopX <= BottomX)
    Tangent = (uint64_t(uint32_t(BottomX - TopX)) << 42) / DeltaY;
  else
    Tangent =
        0 - ((uint64_t(uint32_t(TopX - BottomX)) << 42) + DeltaY) / DeltaY;
  uint64_t Offset = Tangent * uint64_t(int64_t(SampleY - TopY));
  uint64_t One = uint64_t(1) << 50;
  uint64_t X =
      (uint64_t(int64_t(TopX)) << 42) + Offset + (One - 1 - (One >> 1));
  return int32_t(int64_t(X) >> 50);
}

int32_t conservativeRow(int32_t Y) { return (Y + 127) >> 8; }

/// One sample's conservative coverage: each edge moves 129/256 of a pixel
/// outward along its nearest diagonal, the moved corners round to 16.8 and
/// that triangle scan converts at pixel centers inside the bounding box
/// grown by about a pixel (one more downward when multisampled). A
/// degenerate triangle becomes a parallelogram around its segment. The
/// triangle shifts by -Offset for a sample away from the pixel center;
/// the bounding box does not.
ConservativeCoverage
conservativeSampleCoverage(std::array<int32_t, 3> X, std::array<int32_t, 3> Y,
                           const ConservativeClip &Clip, bool Multisample,
                           int32_t OffsetX, int32_t OffsetY) {
  // Start at the leftmost vertex, the topmost of those on a tie, keeping
  // the winding.
  unsigned First = 0;
  for (unsigned I = 1; I != 3; ++I)
    if (X[I] < X[First] || (X[I] == X[First] && Y[I] < Y[First]))
      First = I;
  std::rotate(X.begin(), X.begin() + First, X.end());
  std::rotate(Y.begin(), Y.begin() + First, Y.end());
  int64_t Det = conservativeDeterminant(X, Y);
  bool Positive = Det >= 0, Degenerate = Det == 0;
  int32_t MinX = (std::min({X[0], X[1], X[2]}) - 1) >> 8;
  int32_t MaxX = (std::max({X[0], X[1], X[2]}) + 256) >> 8;
  int32_t MinY = std::min({Y[0], Y[1], Y[2]}) - 1;
  int32_t MaxY = std::max({Y[0], Y[1], Y[2]}) + (Multisample ? 512 : 256);
  for (unsigned I = 0; I != 3; ++I) {
    X[I] -= OffsetX;
    Y[I] -= OffsetY;
  }
  if (!Degenerate) {
    std::array<float, 3> FX, FY;
    for (unsigned I = 0; I != 3; ++I) {
      FX[I] = float(X[I]);
      FY[I] = float(Y[I]);
    }
    float Radius = Positive ? -129.0f : 129.0f;
    // Plane P is the edge into vertex P from the vertex before it. Every
    // product rounds to float separately, as stock's does.
    std::array<std::array<float, 3>, 3> Planes;
    for (unsigned P = 0; P != 3; ++P) {
      unsigned A = P, B = (P + 2) % 3;
      float PX = FY[A] - FY[B];
      float PY = FX[B] - FX[A];
      float Cross = FX[A] * FY[B];
      Cross -= FY[A] * FX[B];
      float Grow = std::fabs(PX) + std::fabs(PY);
      Grow *= Radius;
      Planes[P] = {PX, PY, Cross + Grow};
    }
    for (unsigned I = 0; I != 3; ++I) {
      const auto &P0 = Planes[I], &P1 = Planes[(I + 1) % 3];
      float A = P0[1] * P1[2], B = P1[1] * P0[2];
      float PX = A - B;
      A = P0[2] * P1[0];
      B = P1[2] * P0[0];
      float PY = A - B;
      A = P0[0] * P1[1];
      B = P1[0] * P0[1];
      float PW = A - B;
      X[I] = int32_t(std::nearbyint(PX / PW));
      Y[I] = int32_t(std::nearbyint(PY / PW));
    }
  }
  unsigned TopIndex = 0;
  for (unsigned I = 1; I != 3; ++I)
    if (Y[I] < Y[TopIndex] || (Y[I] == Y[TopIndex] && X[I] < X[TopIndex]))
      TopIndex = I;
  unsigned LeftIndex = (TopIndex + (Positive ? 2 : 1)) % 3;
  unsigned RightIndex = (TopIndex + (Positive ? 1 : 2)) % 3;
  int32_t TopX = X[TopIndex], TopY = Y[TopIndex];
  int32_t LeftX = X[LeftIndex], LeftY = Y[LeftIndex];
  int32_t RightX = X[RightIndex], RightY = Y[RightIndex];
  int32_t LeftTopX = TopX, RightTopX = TopX;
  if (Degenerate) {
    int32_t BottomX, BottomY;
    bool Horizontal = false;
    if (LeftY > RightY) {
      BottomX = LeftX;
      BottomY = LeftY;
    } else if (LeftY < RightY) {
      BottomX = RightX;
      BottomY = RightY;
    } else {
      Horizontal = true;
      if (LeftX > RightX) {
        TopX = std::min(TopX, RightX);
        BottomX = LeftX;
      } else {
        TopX = std::min(TopX, LeftX);
        BottomX = RightX;
      }
      BottomY = LeftY;
    }
    TopY -= 129;
    LeftY = RightY = BottomY + 129;
    if (Horizontal) {
      LeftTopX = LeftX = TopX - 129;
      RightTopX = RightX = BottomX + 129;
    } else {
      int32_t Shift = (BottomX - TopX) * 258 / (LeftY - TopY);
      if (TopX < BottomX) {
        LeftTopX = TopX - 129 - Shift;
        RightTopX = TopX + 129;
        LeftX = BottomX - 129;
        RightX = BottomX + 129 + Shift;
      } else {
        LeftTopX = TopX - 129;
        RightTopX = TopX + 129 - Shift;
        LeftX = BottomX - 129 + Shift;
        RightX = BottomX + 129;
      }
    }
  }
  int32_t MiddleY = std::min(LeftY, RightY);
  int32_t BottomY = std::max(LeftY, RightY);
  ConservativeCoverage Out;
  Out.Top = std::max({conservativeRow(TopY), Clip.Top, MinY >> 8});
  int32_t Bottom = std::min({conservativeRow(BottomY), Clip.Bottom, MaxY >> 8});
  if (Out.Top >= Bottom)
    return Out;
  int32_t Middle =
      Degenerate ? Bottom
                 : std::clamp(conservativeRow(MiddleY), Clip.Top, Clip.Bottom);
  int32_t ClipLeft = std::max(Clip.Left, MinX);
  int32_t ClipRight = std::min(Clip.Right, MaxX);
  // Stock clamps the spans only when a vertex lies outside the clip.
  bool Clamp = false;
  for (int32_t V : {TopX, LeftX, RightX})
    Clamp |= V < ClipLeft * 256 || V > ClipRight * 256;
  for (int32_t Row = Out.Top; Row < Bottom; ++Row) {
    int32_t SampleY = Row * 256 + 128;
    int32_t L, R;
    if (Degenerate) {
      L = conservativeEdgeX(LeftTopX, TopY, LeftX, LeftY, SampleY);
      R = conservativeEdgeX(RightTopX, TopY, RightX, RightY, SampleY);
    } else if (Row < Middle) {
      L = conservativeEdgeX(TopX, TopY, LeftX, LeftY, SampleY);
      R = conservativeEdgeX(TopX, TopY, RightX, RightY, SampleY);
    } else if (LeftY < RightY) {
      L = conservativeEdgeX(LeftX, LeftY, RightX, RightY, SampleY);
      R = conservativeEdgeX(TopX, TopY, RightX, RightY, SampleY);
    } else {
      L = conservativeEdgeX(TopX, TopY, LeftX, LeftY, SampleY);
      R = conservativeEdgeX(RightX, RightY, LeftX, LeftY, SampleY);
    }
    if (Clamp) {
      L = std::clamp(L, ClipLeft, ClipRight);
      R = std::clamp(R, ClipLeft, ClipRight);
    }
    Out.Rows.push_back({L, R});
  }
  return Out;
}

/// Stock WARP bins each primitive into the screen tiles its unexpanded
/// bounding box touches and rasterizes it only inside them, which clips a
/// conservative triangle's grown coverage at those tiles' edges. The grid
/// follows the target size and the host's processor count. Returns the
/// pixel rectangle of the tiles the triangle touches.
ConservativeClip conservativeTileBand(const std::array<int32_t, 3> &X,
                                      const std::array<int32_t, 3> &Y,
                                      int32_t Width, int32_t Height) {
  int32_t Cores = static_cast<int32_t>(std::thread::hardware_concurrency());
  int32_t SizeX = Width, SizeY = Height, CountX = 1, CountY = 1;
  if (Cores > 1) {
    SizeX = std::max(Width, 16);
    SizeY = std::max(Height / std::min(Cores * 8, 63), 8);
    if (SizeY >= Height) {
      if (Height / Cores >= 2)
        SizeY = Height / Cores;
      else if (SizeX > 16)
        SizeX = std::max(Width / Cores, 16);
    }
    SizeX = (SizeX + 7) & ~7;
    SizeY = (SizeY + 7) & ~7;
    for (;;) {
      CountX = (Width + SizeX - 1) / SizeX;
      CountY = (Height + SizeY - 1) / SizeY;
      if (CountX * CountY <= 64)
        break;
      if (Width > Height && SizeX <= Width)
        SizeX *= 2;
      else
        SizeY *= 2;
    }
  }
  auto floorDiv = [](int32_t A, int32_t B) {
    return A >= 0 ? A / B : -((B - 1 - A) / B);
  };
  auto band = [&](int32_t Lo, int32_t Hi, int32_t Size, int32_t Count,
                  int32_t &BandLo, int32_t &BandHi) {
    BandLo = 0;
    BandHi = Size * Count;
    if (Count <= 1)
      return;
    BandLo = std::max(floorDiv(Lo, Size), 0) * Size;
    BandHi = std::clamp(floorDiv(Hi + Size - 1, Size), 0, Count) * Size;
  };
  ConservativeClip Band;
  band(std::min({X[0], X[1], X[2]}) >> 8,
       (std::max({X[0], X[1], X[2]}) + 255) >> 8, SizeX, CountX, Band.Left,
       Band.Right);
  band(std::min({Y[0], Y[1], Y[2]}) >> 8,
       (std::max({Y[0], Y[1], Y[2]}) + 255) >> 8, SizeY, CountY, Band.Top,
       Band.Bottom);
  return Band;
}

/// Stock WARP's inner coverage: each edge, in the stage's vertex order,
/// moves half a pixel along its nearest diagonal, toward the opposite
/// vertex when that vertex has a positive edge distance and away from it
/// otherwise, and a pixel is inner when its center lies strictly inside the
/// moved edges. Stock leaves the test unset, so no pixel is inner, when an
/// edge lies within half a pixel of the opposite vertex on its positive
/// side. On success
/// `Out` holds the plane equations `s = Out[0] x + Out[1] y + Out[2]` and
/// `t = Out[3] x + Out[4] y + Out[5]` over 16.8 pixel centers.
bool conservativeInner(const std::array<int32_t, 3> &X,
                       const std::array<int32_t, 3> &Y,
                       std::array<float, 6> &Out) {
  std::array<float, 3> EX, EY, EW;
  for (unsigned I0 = 0; I0 != 3; ++I0) {
    unsigned I1 = (I0 + 1) % 3, I2 = (I0 + 2) % 3;
    EX[I0] = float(Y[I1]) - float(Y[I2]);
    EY[I0] = float(X[I2]) - float(X[I1]);
    float A = EX[I0] * float(X[I1]), B = EY[I0] * float(Y[I1]);
    EW[I0] = A + B;
    A = EX[I0] * float(X[I0]);
    B = EY[I0] * float(Y[I0]);
    float Dist = A + B;
    Dist -= EW[I0];
    float Shift = std::fabs(EX[I0]) + std::fabs(EY[I0]);
    Shift *= 128.0f;
    if (!((Dist > 0 && Dist > Shift) || (Dist < 0 && Dist < Shift)))
      return false;
    EW[I0] += Shift;
  }
  std::array<float, 3> FX, FY;
  for (unsigned I0 = 0; I0 != 3; ++I0) {
    unsigned I1 = (I0 + 1) % 3, I2 = (I0 + 2) % 3;
    float A = EY[I1] * EW[I2], B = EY[I2] * EW[I1];
    float PX = A - B;
    A = EW[I1] * EX[I2];
    B = EW[I2] * EX[I1];
    float PY = A - B;
    A = EX[I2] * EY[I1];
    B = EX[I1] * EY[I2];
    float PW = A - B;
    FX[I0] = PX / PW;
    FY[I0] = PY / PW;
  }
  float A = FX[1] * FY[2], B = FY[1] * FX[2];
  float Area = A - B;
  A = FX[2] - FX[1];
  A *= FY[0];
  Area += A;
  A = FY[1] - FY[2];
  A *= FX[0];
  Area += A;
  Out[0] = (FY[2] - FY[0]) / Area;
  Out[1] = (FX[0] - FX[2]) / Area;
  A = FY[0] * FX[2];
  B = FX[0] * FY[2];
  Out[2] = (A - B) / Area;
  Out[3] = (FY[0] - FY[1]) / Area;
  Out[4] = (FX[1] - FX[0]) / Area;
  A = FX[0] * FY[1];
  B = FY[0] * FX[1];
  Out[5] = (A - B) / Area;
  return true;
}

bool conservativeInnerCovers(const std::array<float, 6> &E, int32_t PX,
                             int32_t PY) {
  float X = float(PX * 256 + 128), Y = float(PY * 256 + 128);
  float A = E[0] * X, B = E[1] * Y;
  float S = A + B;
  S += E[2];
  A = E[3] * X;
  B = E[4] * Y;
  float T = A + B;
  T += E[5];
  float R = 1.0f - (S + T);
  return S > 0 && T > 0 && R > 0;
}

/// WARP's alpha-to-coverage dither, indexed by [(y >> 1) & 3][(x >> 1) & 3]
/// [(y & 1) * 2 + (x & 1)] over an 8x8 pixel tile.
constexpr float AlphaToCoverageDither[4][4][4] = {
    {{-0.73828125f, 0.01171875f, 0.38671875f, -0.36328125f},
     {-0.55078125f, 0.19921875f, 0.57421875f, -0.17578125f},
     {-0.69140625f, 0.05859375f, 0.43359375f, -0.31640625f},
     {-0.50390625f, 0.24609375f, 0.62109375f, -0.12890625f}},
    {{-0.45703125f, 0.29296875f, 0.66796875f, -0.08203125f},
     {-0.64453125f, 0.10546875f, 0.48046875f, -0.26953125f},
     {-0.41015625f, 0.33984375f, 0.71484375f, -0.03515625f},
     {-0.59765625f, 0.15234375f, 0.52734375f, -0.22265625f}},
    {{-0.66796875f, 0.08203125f, 0.45703125f, -0.29296875f},
     {-0.48046875f, 0.26953125f, 0.64453125f, -0.10546875f},
     {-0.71484375f, 0.03515625f, 0.41015625f, -0.33984375f},
     {-0.52734375f, 0.22265625f, 0.59765625f, -0.15234375f}},
    {{-0.38671875f, 0.36328125f, 0.73828125f, -0.01171875f},
     {-0.57421875f, 0.17578125f, 0.55078125f, -0.19921875f},
     {-0.43359375f, 0.31640625f, 0.69140625f, -0.05859375f},
     {-0.62109375f, 0.12890625f, 0.50390625f, -0.24609375f}}};

/// Fixed per-pixel sample offsets (relative to the pixel's top-left
/// corner) for a given multisample count (roadmap R33, "multisample
/// coverage and resolves"). These match the Vulkan spec's own "Standard
/// Sample Locations" table exactly (roadmap L414a: `standardSampleLocations`)
/// -- "Determinism and Reference Execution" in
/// feme/docs/FeMeGraphicsDesign.md requires fixed sample locations, and the
/// standard table is itself a perfectly valid fixed choice, so there is no
/// tension between determinism and matching it; the prior session's own
/// "not a copy of Vulkan's ... table" design note (and the 8-sample
/// "N-rooks" table it specifically called out) is now obsolete and has been
/// updated accordingly. 1/2/4/8/16 samples are implemented; Vulkan does not
/// expose 16 samples, and Direct3D draws reach it through the WARP bridge.
Expected<ArrayRef<std::array<float, 2>>> samplePositions(uint32_t Count) {
  static constexpr std::array<float, 2> One[] = {{0.5f, 0.5f}};
  static constexpr std::array<float, 2> Two[] = {{0.75f, 0.75f},
                                                 {0.25f, 0.25f}};
  static constexpr std::array<float, 2> Four[] = {
      {0.375f, 0.125f}, {0.875f, 0.375f}, {0.125f, 0.625f}, {0.625f, 0.875f}};
  static constexpr std::array<float, 2> Eight[] = {
      {0.5625f, 0.3125f}, {0.4375f, 0.6875f}, {0.8125f, 0.5625f},
      {0.3125f, 0.1875f}, {0.1875f, 0.8125f}, {0.0625f, 0.4375f},
      {0.6875f, 0.9375f}, {0.9375f, 0.0625f}};
  static constexpr std::array<float, 2> Sixteen[] = {
      {0.5625f, 0.5625f}, {0.4375f, 0.3125f}, {0.3125f, 0.625f},
      {0.75f, 0.4375f},   {0.1875f, 0.375f},  {0.625f, 0.8125f},
      {0.8125f, 0.6875f}, {0.6875f, 0.1875f}, {0.375f, 0.875f},
      {0.5f, 0.0625f},    {0.25f, 0.125f},    {0.125f, 0.75f},
      {0.0f, 0.5f},       {0.9375f, 0.25f},   {0.875f, 0.9375f},
      {0.0625f, 0.0f}};
  switch (Count) {
  case 1:
    return ArrayRef(One);
  case 2:
    return ArrayRef(Two);
  case 4:
    return ArrayRef(Four);
  case 8:
    return ArrayRef(Eight);
  case 16:
    return ArrayRef(Sixteen);
  default:
    return createStringError(inconvertibleErrorCode(),
                             "sample count %u is not yet supported (only 1, "
                             "2, 4, 8 and 16 are implemented)",
                             Count);
  }
}

/// Evaluates \p Op for a candidate depth/stencil value \p New against the
/// attachment's current value \p Old, per the `CompareOp` semantics
/// Vulkan/Direct3D share (`Always`/`Never` ignore both operands).
bool compareOp(CompareOp Op, float New, float Old) {
  switch (Op) {
  case CompareOp::Never:
    return false;
  case CompareOp::Less:
    return New < Old;
  case CompareOp::Equal:
    return New == Old;
  case CompareOp::LessEqual:
    return New <= Old;
  case CompareOp::Greater:
    return New > Old;
  case CompareOp::NotEqual:
    return New != Old;
  case CompareOp::GreaterEqual:
    return New >= Old;
  case CompareOp::Always:
    return true;
  }
  llvm_unreachable("unhandled CompareOp");
}

/// Reads the depth attachment's stored value at pixel (\p PX, \p PY),
/// sample \p Sample of \p SampleCount (0/1 for a single-sample
/// attachment), converting `D16_UNORM` (and the depth half of
/// `D24_UNORM_S8_UINT`) to the same [0, 1] float convention every other
/// depth format already uses. Multisample storage interleaves samples
/// within a pixel: texel `(PX, PY, Sample)` is at flat index
/// `(PY * Width + PX) * SampleCount + Sample`.
Expected<float> readDepth(const AttachmentView &Depth, uint32_t SampleCount,
                          int32_t PX, int32_t PY, uint32_t Sample) {
  size_t Idx = ((size_t)PY * Depth.Width + PX) * SampleCount + Sample;
  switch (Depth.Format) {
  case cpu::ResourceFormat::D32_FLOAT: {
    float V;
    memcpy(&V, Depth.Data.data() + Idx * 4, 4);
    return V;
  }
  case cpu::ResourceFormat::D16_UNORM: {
    uint16_t V;
    memcpy(&V, Depth.Data.data() + Idx * 2, 2);
    return V / 65535.0f;
  }
  case cpu::ResourceFormat::X8_D24_UNORM:
  case cpu::ResourceFormat::D24_UNORM_S8_UINT: {
    double D;
    if (Error E = unpackDepth(
            Depth.Format, ArrayRef<uint8_t>(Depth.Data.data() + Idx * 4, 4), D))
      return std::move(E);
    return static_cast<float>(D);
  }
  case cpu::ResourceFormat::D32_FLOAT_S8X24_UINT: {
    // (Roadmap L32) Unlike `D24_UNORM_S8_UINT`'s single shared 4-byte
    // word, this format's depth and stencil aspects are two entirely
    // separate 4-byte words (see `packDepthClear`'s own comment) -- an
    // 8-byte-per-texel stride, not 4.
    double D;
    if (Error E = unpackDepth(
            Depth.Format, ArrayRef<uint8_t>(Depth.Data.data() + Idx * 8, 8), D))
      return std::move(E);
    return static_cast<float>(D);
  }
  default:
    return createStringError(inconvertibleErrorCode(),
                             "depth attachment format is not yet supported "
                             "(mechanical, added on demand)");
  }
}

/// (roadmap L353) Rounds \p Value to the exact float it would become after
/// a store-then-load round trip through \p Format's native representation
/// -- a no-op for `D32_FLOAT` (no quantization at all), but a real, lossy
/// snap-to-grid for every fixed-point depth format (`D16_UNORM`'s 16-bit
/// grid, `D24_UNORM_S8_UINT`/`D32_FLOAT_S8X24_UINT`'s 24-bit one). The
/// depth *test* (`testDepthStencil` below) must run this on the incoming
/// fragment's own interpolated depth before comparing it against the
/// attachment's already-quantized stored value: comparing an unquantized
/// float against a quantized one means a fragment that re-renders the
/// exact same surface in a later pass (same conceptual depth, freshly
/// interpolated) can spuriously fail a `>=`/`<=` test purely because the
/// *stored* value happened to round away from the *new* value's own
/// direction -- not because the surfaces actually differ in depth. Real
/// fixed-point depth hardware avoids this by testing in the storage
/// format's own quantized domain on both sides, which this mirrors.
/// The depth value \p packDepthClear stores for \p Value. With
/// \p SinglePrecisionUnorm, D24 formats round the single-precision product
/// with 2^24 - 1 half to even, and the result is passed back as an exact
/// quotient that the double-precision packing reproduces.
double depthToPack(cpu::ResourceFormat Format, float Value,
                   bool SinglePrecisionUnorm) {
  if (!SinglePrecisionUnorm ||
      (Format != cpu::ResourceFormat::X8_D24_UNORM &&
       Format != cpu::ResourceFormat::D24_UNORM_S8_UINT))
    return Value;
  return std::nearbyint(std::clamp(Value, 0.0f, 1.0f) * 16777215.0f) /
         16777215.0;
}

Expected<float> quantizeDepthForFormat(cpu::ResourceFormat Format, float Value,
                                       bool SinglePrecisionUnorm) {
  switch (Format) {
  case cpu::ResourceFormat::D32_FLOAT:
    return Value;
  case cpu::ResourceFormat::D16_UNORM: {
    uint16_t V = static_cast<uint16_t>(
        std::nearbyint(std::clamp(Value, 0.0f, 1.0f) * 65535.0f));
    return V / 65535.0f;
  }
  case cpu::ResourceFormat::X8_D24_UNORM:
  case cpu::ResourceFormat::D24_UNORM_S8_UINT:
  case cpu::ResourceFormat::D32_FLOAT_S8X24_UINT: {
    size_t Size =
        Format != cpu::ResourceFormat::D32_FLOAT_S8X24_UINT ? 4 : 8;
    std::array<uint8_t, 8> Scratch{};
    if (Error E = packDepthClear(
            Format, depthToPack(Format, Value, SinglePrecisionUnorm),
            MutableArrayRef<uint8_t>(Scratch.data(), Size)))
      return std::move(E);
    double D;
    if (Error E = unpackDepth(
            Format, ArrayRef<uint8_t>(Scratch.data(), Size), D))
      return std::move(E);
    return static_cast<float>(D);
  }
  default:
    return createStringError(inconvertibleErrorCode(),
                             "depth attachment format is not yet supported "
                             "(mechanical, added on demand)");
  }
}

Error writeDepth(AttachmentView &Depth, uint32_t SampleCount, int32_t PX,
                 int32_t PY, uint32_t Sample, float Value,
                 bool SinglePrecisionUnorm = false) {
  size_t Idx = ((size_t)PY * Depth.Width + PX) * SampleCount + Sample;
  switch (Depth.Format) {
  case cpu::ResourceFormat::D32_FLOAT:
    memcpy(Depth.Data.data() + Idx * 4, &Value, 4);
    return Error::success();
  case cpu::ResourceFormat::D16_UNORM: {
    uint16_t V = static_cast<uint16_t>(
        std::nearbyint(std::clamp(Value, 0.0f, 1.0f) * 65535.0f));
    memcpy(Depth.Data.data() + Idx * 2, &V, 2);
    return Error::success();
  }
  case cpu::ResourceFormat::X8_D24_UNORM:
  case cpu::ResourceFormat::D24_UNORM_S8_UINT:
    // A read-modify-write of only the low 24 bits: the high byte
    // (stencil) may be shared with `writeStencil` on the very same word
    // and must not be clobbered here.
    return packDepthClear(
        Depth.Format, depthToPack(Depth.Format, Value, SinglePrecisionUnorm),
        MutableArrayRef<uint8_t>(Depth.Data.data() + Idx * 4, 4));
  case cpu::ResourceFormat::D32_FLOAT_S8X24_UINT:
    // (Roadmap L32) See `readDepth`'s own comment: an 8-byte-per-texel
    // stride, not 4 -- `packDepthClear` only ever touches this format's
    // own first (depth) word, so this is a plain write, not a
    // read-modify-write, despite passing the full 8-byte texel through.
    return packDepthClear(
        Depth.Format, Value,
        MutableArrayRef<uint8_t>(Depth.Data.data() + Idx * 8, 8));
  default:
    return createStringError(inconvertibleErrorCode(),
                             "depth attachment format is not yet supported "
                             "(mechanical, added on demand)");
  }
}

/// (roadmap H7d) The depth-bias formula's format-dependent "r" constant
/// (the "minimum resolvable difference" the Vulkan spec's own
/// `depthBiasConstantFactor * r` term is scaled by): for a fixed-point
/// (UNORM) depth format with \c N representable bits, `r = 2^-N`
/// (confirmed via a real CTS test's own code comment,
/// `depth_bias_triangle_list_fill.amber`, for `D16_UNORM`'s `r = 2^-16`).
/// `D32_FLOAT` instead uses the floating-point format's own "r", the
/// primitive's own maximum depth value's ULP: `ldexp(1, exponent(MaxZ) -
/// 24)` (24 = 23 explicit mantissa bits + 1 implicit leading bit),
/// special-cased to the smallest subnormal's exponent when \p MaxZ is 0.
float depthBiasR(cpu::ResourceFormat Format, float MaxZ) {
  switch (Format) {
  case cpu::ResourceFormat::D16_UNORM:
    return std::ldexp(1.0f, -16);
  case cpu::ResourceFormat::X8_D24_UNORM:
  case cpu::ResourceFormat::D24_UNORM_S8_UINT:
    return std::ldexp(1.0f, -24);
  case cpu::ResourceFormat::D32_FLOAT:
  default: {
    int Exponent;
    std::frexp(MaxZ, &Exponent);
    if (MaxZ == 0.0f)
      Exponent = -125; // The smallest representable exponent for a float.
    return std::ldexp(1.0f, Exponent - 24);
  }
  }
}

/// Reads the stencil attachment's stored value, the same indexing
/// `readDepth` uses. `S8_UINT` is one raw byte per texel; the stencil half
/// of `D24_UNORM_S8_UINT` is the high byte of the same 4-byte word
/// `readDepth`/`writeDepth` address for that attachment's depth half.
Expected<uint8_t> readStencil(const AttachmentView &Stencil,
                              uint32_t SampleCount, int32_t PX, int32_t PY,
                              uint32_t Sample) {
  size_t Idx = ((size_t)PY * Stencil.Width + PX) * SampleCount + Sample;
  switch (Stencil.Format) {
  case cpu::ResourceFormat::S8_UINT:
    return Stencil.Data[Idx];
  case cpu::ResourceFormat::D24_UNORM_S8_UINT: {
    uint32_t S;
    if (Error E = unpackStencil(
            Stencil.Format, ArrayRef<uint8_t>(Stencil.Data.data() + Idx * 4, 4),
            S))
      return std::move(E);
    return static_cast<uint8_t>(S);
  }
  case cpu::ResourceFormat::D32_FLOAT_S8X24_UINT: {
    // (Roadmap L32) See `readDepth`'s own comment: an 8-byte-per-texel
    // stride, not 4.
    uint32_t S;
    if (Error E = unpackStencil(
            Stencil.Format, ArrayRef<uint8_t>(Stencil.Data.data() + Idx * 8, 8),
            S))
      return std::move(E);
    return static_cast<uint8_t>(S);
  }
  default:
    return createStringError(inconvertibleErrorCode(),
                             "stencil attachment format is not yet "
                             "supported (mechanical, added on demand)");
  }
}

Error writeStencil(AttachmentView &Stencil, uint32_t SampleCount, int32_t PX,
                   int32_t PY, uint32_t Sample, uint8_t Value) {
  size_t Idx = ((size_t)PY * Stencil.Width + PX) * SampleCount + Sample;
  switch (Stencil.Format) {
  case cpu::ResourceFormat::S8_UINT:
    Stencil.Data[Idx] = Value;
    return Error::success();
  case cpu::ResourceFormat::D24_UNORM_S8_UINT:
    // A read-modify-write of only the high byte -- see `writeDepth`'s
    // comment for why the other half must survive.
    return packStencilClear(
        Stencil.Format, Value,
        MutableArrayRef<uint8_t>(Stencil.Data.data() + Idx * 4, 4));
  case cpu::ResourceFormat::D32_FLOAT_S8X24_UINT:
    // (Roadmap L32) See `readDepth`'s own comment: an 8-byte-per-texel
    // stride, not 4.
    return packStencilClear(
        Stencil.Format, Value,
        MutableArrayRef<uint8_t>(Stencil.Data.data() + Idx * 8, 8));
  default:
    return createStringError(inconvertibleErrorCode(),
                             "stencil attachment format is not yet "
                             "supported (mechanical, added on demand)");
  }
}

/// Applies \p Op ("Depth/Stencil" per Vulkan's `VkStencilOp`/Direct3D's
/// `D3D12_STENCIL_OP`) to \p Current, using \p Reference for `Replace`.
uint8_t applyStencilOp(StencilOp Op, uint8_t Current, uint8_t Reference) {
  switch (Op) {
  case StencilOp::Keep:
    return Current;
  case StencilOp::Zero:
    return 0;
  case StencilOp::Replace:
    return Reference;
  case StencilOp::IncrementClamp:
    return Current == 0xFF ? 0xFF : static_cast<uint8_t>(Current + 1);
  case StencilOp::DecrementClamp:
    return Current == 0 ? 0 : static_cast<uint8_t>(Current - 1);
  case StencilOp::Invert:
    return static_cast<uint8_t>(~Current);
  case StencilOp::IncrementWrap:
    return static_cast<uint8_t>(Current + 1);
  case StencilOp::DecrementWrap:
    return static_cast<uint8_t>(Current - 1);
  }
  llvm_unreachable("unhandled StencilOp");
}

/// Runs the combined depth/stencil test at pixel (\p PX, \p PY), sample
/// \p Sample of \p SampleCount, against candidate depth \p NewDepth, in
/// the fixed-function order every API shares: (roadmap H7d) the depth
/// bounds test first (discarding outright on failure), then the stencil
/// test (applying `FailOp` on failure), then -- only if stencil passed --
/// the depth test (applying `DepthFailOp`/`PassOp`). Returns whether the
/// fragment may proceed to color write. \p DepthAttachment/
/// \p StencilAttachment are only dereferenced when the corresponding
/// test/write is enabled (the caller already validated they are bound in
/// that case). Every sample of one pixel shares \p NewDepth (the
/// rasterizer interpolates once per pixel, not per sample -- true
/// per-sample depth divergence is a later precision improvement, see the
/// file comment above), but each sample's stored depth/stencil value, and
/// therefore each sample's test result, is independent.
Expected<bool>
testDepthStencil(const DepthState &Depth, const StencilState &Stencil,
                 AttachmentView &DepthAttachment,
                 AttachmentView &StencilAttachment, uint32_t SampleCount,
                 bool FrontFacing, int32_t PX, int32_t PY, uint32_t Sample,
                 float NewDepth, std::optional<uint8_t> RefOverride = {}) {
  // (roadmap H7d) The depth bounds test runs first, per the Vulkan spec's
  // fixed-function ordering -- before even the stencil test -- and tests
  // the value *already stored* in the depth attachment at this sample
  // (`Za` in the spec's own terms), not the incoming fragment's own
  // `NewDepth`, against `[MinDepthBounds, MaxDepthBounds]`. Failing it
  // discards the fragment outright, with no stencil/depth write of any
  // kind, exactly like every other reject below. `Direct3DBounds` instead
  // keeps the sample through the stencil test; see `DepthState`.
  bool BoundsPass = true;
  if (Depth.BoundsTestEnable) {
    Expected<float> StoredDepth =
        readDepth(DepthAttachment, SampleCount, PX, PY, Sample);
    if (!StoredDepth)
      return StoredDepth.takeError();
    float Min = Depth.MinDepthBounds, Max = Depth.MaxDepthBounds;
    // WARP reads a NaN bound as zero and compares fixed-point depth as
    // integers against bounds converted like stored depth.
    if (Depth.Direct3DBounds) {
      bool Fixed =
          DepthAttachment.Format != cpu::ResourceFormat::D32_FLOAT &&
          DepthAttachment.Format != cpu::ResourceFormat::D32_FLOAT_S8X24_UINT;
      for (float *Bound : {&Min, &Max}) {
        if (std::isnan(*Bound))
          *Bound = 0.0f;
        if (!Fixed)
          continue;
        Expected<float> Quantized = quantizeDepthForFormat(
            DepthAttachment.Format, *Bound, Depth.SinglePrecisionUnorm);
        if (!Quantized)
          return Quantized.takeError();
        *Bound = *Quantized;
      }
    }
    BoundsPass = Depth.Direct3DBounds
                     ? *StoredDepth >= Min && *StoredDepth <= Max
                     : !(*StoredDepth < Min || *StoredDepth > Max);
    if (!BoundsPass && !Depth.Direct3DBounds)
      return false;
  }
  StencilFaceState Face = FrontFacing ? Stencil.Front : Stencil.Back;
  if (RefOverride)
    Face.Reference = *RefOverride;
  bool StencilPass = true;
  uint8_t StoredStencil = 0;
  if (Stencil.TestEnable) {
    Expected<uint8_t> Stored =
        readStencil(StencilAttachment, SampleCount, PX, PY, Sample);
    if (!Stored)
      return Stored.takeError();
    StoredStencil = *Stored;
    uint8_t Masked = StoredStencil & Face.CompareMask;
    uint8_t Ref = Face.Reference & Face.CompareMask;
    StencilPass = compareOp(Face.Compare, static_cast<float>(Ref),
                            static_cast<float>(Masked));
  }

  auto applyFace = [&](StencilOp Op) -> Error {
    uint8_t Updated = applyStencilOp(Op, StoredStencil, Face.Reference);
    uint8_t Merged =
        (StoredStencil & ~Face.WriteMask) | (Updated & Face.WriteMask);
    return writeStencil(StencilAttachment, SampleCount, PX, PY, Sample, Merged);
  };

  if (!StencilPass) {
    if (Stencil.TestEnable)
      if (Error E = applyFace(Face.FailOp))
        return std::move(E);
    return false;
  }

  bool DepthPass = true;
  if (Depth.TestEnable) {
    Expected<float> OldDepth =
        readDepth(DepthAttachment, SampleCount, PX, PY, Sample);
    if (!OldDepth)
      return OldDepth.takeError();
    // (roadmap L353) Quantize the incoming fragment's own depth to the
    // attachment's storage domain before comparing -- see
    // `quantizeDepthForFormat`'s own comment for why comparing it
    // unquantized against the already-quantized `OldDepth` is wrong.
    Expected<float> NewDepthQuantized = quantizeDepthForFormat(
        DepthAttachment.Format, NewDepth, Depth.SinglePrecisionUnorm);
    if (!NewDepthQuantized)
      return NewDepthQuantized.takeError();
    DepthPass = compareOp(Depth.Compare, *NewDepthQuantized, *OldDepth);
  }

  // WARP with the bounds test on: the depth comparison only selects the
  // stencil op, and the bounds result alone decides the color and depth
  // write. With the depth test off, an out-of-bounds sample that passes
  // the stencil test keeps its stencil value.
  if (Depth.BoundsTestEnable && Depth.Direct3DBounds) {
    if (Stencil.TestEnable && (Depth.TestEnable || BoundsPass))
      if (Error E = applyFace(DepthPass ? Face.PassOp : Face.DepthFailOp))
        return std::move(E);
    if (!BoundsPass)
      return false;
    if (Depth.TestEnable && Depth.WriteEnable)
      if (Error E = writeDepth(DepthAttachment, SampleCount, PX, PY, Sample,
                               NewDepth, Depth.SinglePrecisionUnorm))
        return std::move(E);
    return true;
  }

  if (!DepthPass) {
    if (Stencil.TestEnable)
      if (Error E = applyFace(Face.DepthFailOp))
        return std::move(E);
    return false;
  }

  if (Stencil.TestEnable)
    if (Error E = applyFace(Face.PassOp))
      return std::move(E);
  // (roadmap L248) Per the Vulkan spec, `depthWriteEnable` only controls
  // depth writes *when* `depthTestEnable` is true -- depth writes are
  // always disabled when the depth test itself is disabled, regardless of
  // `depthWriteEnable`'s own value (there is no way to write depth without
  // testing it; `VK_COMPARE_OP_ALWAYS` with `depthTestEnable` true is the
  // spec's documented way to get an always-passing test that still
  // writes).
  if (Depth.TestEnable && Depth.WriteEnable) {
    if (Error E = writeDepth(DepthAttachment, SampleCount, PX, PY, Sample,
                             NewDepth, Depth.SinglePrecisionUnorm))
      return std::move(E);
  }
  return true;
}

//===----------------------------------------------------------------------===//
// Blending, write masks, and logic ops
//===----------------------------------------------------------------------===//

/// Evaluates one blend operand (`Src`/`DstColorFactor`/`SrcAlphaFactor`/
/// etc.) at color channel \p Channel (0=R, 1=G, 2=B, 3=A), matching
/// Vulkan's `VkBlendFactor`/Direct3D's `D3D12_BLEND` semantics. \p Src1 is
/// the fragment stage's second color output (`SV_Target0`'s `Index=1`
/// companion), read by the four dual-source (`VK_BLEND_FACTOR_SRC1_*`)
/// factors; every other pipeline never reads it (see "Dual-source
/// blending" in feme/docs/FeMeGraphicsDesign.md).
double blendFactorValue(BlendFactor F, unsigned Channel,
                        const std::array<double, 4> &Src,
                        const std::array<double, 4> &Dst,
                        const std::array<float, 4> &Constant,
                        const std::array<double, 4> &Src1) {
  switch (F) {
  case BlendFactor::Zero:
    return 0.0;
  case BlendFactor::One:
    return 1.0;
  case BlendFactor::SrcColor:
    return Src[Channel];
  case BlendFactor::OneMinusSrcColor:
    return 1.0 - Src[Channel];
  case BlendFactor::DstColor:
    return Dst[Channel];
  case BlendFactor::OneMinusDstColor:
    return 1.0 - Dst[Channel];
  case BlendFactor::SrcAlpha:
    return Src[3];
  case BlendFactor::OneMinusSrcAlpha:
    return 1.0 - Src[3];
  case BlendFactor::DstAlpha:
    return Dst[3];
  case BlendFactor::OneMinusDstAlpha:
    return 1.0 - Dst[3];
  case BlendFactor::ConstantColor:
    return Constant[Channel];
  case BlendFactor::OneMinusConstantColor:
    return 1.0 - Constant[Channel];
  case BlendFactor::ConstantAlpha:
    return Constant[3];
  case BlendFactor::OneMinusConstantAlpha:
    return 1.0 - Constant[3];
  case BlendFactor::SrcAlphaSaturate:
    return Channel == 3 ? 1.0 : std::min(Src[3], 1.0 - Dst[3]);
  case BlendFactor::Src1Color:
    return Src1[Channel];
  case BlendFactor::OneMinusSrc1Color:
    return 1.0 - Src1[Channel];
  case BlendFactor::Src1Alpha:
    return Src1[3];
  case BlendFactor::OneMinusSrc1Alpha:
    return 1.0 - Src1[3];
  }
  llvm_unreachable("unhandled BlendFactor");
}

/// \p Src/\p Dst are the raw (unscaled) operands and \p SrcTerm/\p DstTerm
/// are those same operands pre-multiplied by their respective blend
/// factors. (Roadmap L125y) `Min`/`Max` are special-cased to use the raw,
/// unscaled operands: per the Vulkan/Direct3D spec, "the blend
/// operations MIN and MAX ... ignore the blend factor" and simply
/// compute the component-wise minimum/maximum of the raw source and
/// destination values, unlike every other op (which combines each
/// operand's own blend-factor-scaled term).
double applyBlendOp(BlendOp Op, double Src, double Dst, double SrcTerm,
                    double DstTerm) {
  switch (Op) {
  case BlendOp::Add:
    return SrcTerm + DstTerm;
  case BlendOp::Subtract:
    return SrcTerm - DstTerm;
  case BlendOp::ReverseSubtract:
    return DstTerm - SrcTerm;
  case BlendOp::Min:
    return std::min(Src, Dst);
  case BlendOp::Max:
    return std::max(Src, Dst);
  }
  llvm_unreachable("unhandled BlendOp");
}

/// Blends \p Src (the fragment's new color) with \p Dst (the attachment's
/// existing color) per \p Blend's equation, matching every graphics API's
/// shared "scale each operand, then combine" blend model (except `Min`/
/// `Max`, which ignore the factors entirely -- see `applyBlendOp`'s own
/// comment). \p Src1 is the fragment stage's second color output, or
/// all-zero for a pipeline with no dual-source blend factor (see
/// `blendFactorValue`'s own comment).
std::array<double, 4> blendColor(const BlendState &Blend,
                                 const std::array<double, 4> &Src,
                                 const std::array<double, 4> &Dst,
                                 const std::array<float, 4> &Constant,
                                 const std::array<double, 4> &Src1) {
  std::array<double, 4> Result;
  for (unsigned C = 0; C != 3; ++C) {
    double SF =
        blendFactorValue(Blend.SrcColorFactor, C, Src, Dst, Constant, Src1);
    double DF =
        blendFactorValue(Blend.DstColorFactor, C, Src, Dst, Constant, Src1);
    Result[C] = applyBlendOp(Blend.ColorOp, Src[C], Dst[C], Src[C] * SF,
                             Dst[C] * DF);
  }
  double SFA =
      blendFactorValue(Blend.SrcAlphaFactor, 3, Src, Dst, Constant, Src1);
  double DFA =
      blendFactorValue(Blend.DstAlphaFactor, 3, Src, Dst, Constant, Src1);
  Result[3] = applyBlendOp(Blend.AlphaOp, Src[3], Dst[3], Src[3] * SFA,
                           Dst[3] * DFA);
  return Result;
}

/// Applies \p Op ("Set"/"Copy"/"And"/etc., matching Vulkan's `VkLogicOp`)
/// bitwise to one byte of a fragment's new color (\p Src) and an
/// attachment's existing value (\p Dst).
uint8_t applyLogicOp(LogicOp Op, uint8_t Src, uint8_t Dst) {
  switch (Op) {
  case LogicOp::Clear:
    return 0;
  case LogicOp::Set:
    return 0xFF;
  case LogicOp::Copy:
    return Src;
  case LogicOp::CopyInverted:
    return static_cast<uint8_t>(~Src);
  case LogicOp::NoOp:
    return Dst;
  case LogicOp::Invert:
    return static_cast<uint8_t>(~Dst);
  case LogicOp::And:
    return Src & Dst;
  case LogicOp::Nand:
    return static_cast<uint8_t>(~(Src & Dst));
  case LogicOp::Or:
    return Src | Dst;
  case LogicOp::Nor:
    return static_cast<uint8_t>(~(Src | Dst));
  case LogicOp::Xor:
    return Src ^ Dst;
  case LogicOp::Equivalent:
    return static_cast<uint8_t>(~(Src ^ Dst));
  case LogicOp::AndReverse:
    return Src & static_cast<uint8_t>(~Dst);
  case LogicOp::AndInverted:
    return static_cast<uint8_t>(~Src) & Dst;
  case LogicOp::OrReverse:
    return Src | static_cast<uint8_t>(~Dst);
  case LogicOp::OrInverted:
    return static_cast<uint8_t>(~Src) | Dst;
  }
  llvm_unreachable("unhandled LogicOp");
}

/// Reads \p Elem's up-to-4-component fragment color output at row
/// \p Invocation into \p RGBA, filling any component beyond \p Elem's own
/// `ComponentCount` with its SPIR-V/GLSL-defined default value (roadmap
/// H7t: a fragment output narrower than 4 components, e.g. a `vec3`, is
/// legal per spec -- the missing components are simply never written by
/// the shader, and read back as `0.0` for a missing green/blue channel or
/// `1.0` for a missing alpha, mirroring `ImageFixture.cpp`'s own
/// `unpackColor`'s "missing channel reads as its identity value"
/// precedent for a color format lacking a channel entirely). \p Elem must
/// already be known to be a `Float`-typed output (checked once, by
/// whichever of `executeDraws`' own three per-element validations below
/// looked it up), so no further type check is done here.
void readFragmentColor(const StageStorage &FSOutput,
                       const SignatureElement &Elem, uint32_t Invocation,
                       std::array<double, 4> &RGBA, uint32_t Row = 0) {
  for (unsigned C = 0; C != 4; ++C)
    RGBA[C] = C < Elem.ComponentCount
                  ? FSOutput.readFloat(Elem.ElementID, Elem.FirstComponent + C,
                                          Invocation, Row)
                  : (C == 3 ? 1.0 : 0.0);
}

/// (Roadmap L277) The multi-element counterpart of `readFragmentColor`
/// above, for a color attachment whose location is covered by *several*
/// split fragment-output elements at once (SPIR-V's `Component`
/// decoration letting more than one otherwise-unrelated interface
/// variable share one `Location`, e.g. two separate scalar `int` outputs
/// -- one at `Component=0`, one at `Component=1` -- together forming one
/// `ivec2` color write). Every component not covered by any element in
/// \p Elems keeps its own SPIR-V/GLSL-defined identity value, exactly
/// like the single-element overload's own `ComponentCount`-gated
/// default; a component covered by more than one element (not
/// well-formed input, but not rejected upstream either) simply keeps
/// whichever element's own write happens to run last, mirroring how an
/// analogous overlap is handled elsewhere in this file (e.g.
/// `StageLink.cpp`'s own per-element copy loop).
void readFragmentColor(const StageStorage &FSOutput,
                       ArrayRef<const SignatureElement *> Elems,
                       uint32_t Invocation, std::array<double, 4> &RGBA,
                       ArrayRef<uint32_t> Rows) {
  RGBA = {0.0, 0.0, 0.0, 1.0};
  for (size_t I = 0; I != Elems.size(); ++I) {
    const SignatureElement &Elem = *Elems[I];
    for (unsigned C = 0; C != Elem.ComponentCount; ++C) {
      unsigned Dest = Elem.FirstComponent + C;
      if (Dest < 4)
        RGBA[Dest] = FSOutput.readFloat(Elem.ElementID, Elem.FirstComponent + C,
                                          Invocation, Rows[I]);
    }
  }
}

/// (Roadmap H8p/L125u/L277) The integer counterpart of `readFragmentColor`
/// above, for one of `isIntegerColorAttachmentFormat`'s (RuntimeABI.h) 7
/// real integer color-attachment formats -- reads every one of \p Elems'
/// raw `UInt`/`SInt` values directly (via `readRaw`, reinterpreting each
/// bit pattern per \p Unsigned rather than `readFloat`'s IEEE-754
/// interpretation), matching `ImageFixture.cpp`'s own "an integer
/// attachment value is a raw reference value, not a normalized fraction"
/// convention (`S8_UINT`'s clear-color precedent). Every element in
/// \p Elems must already be known to be an integer-typed output matching
/// its own attachment's width (checked once by `executeDraws`' own
/// `expectedColorComponentType`-based validation below); \p Unsigned must
/// come from the *attachment's own format*
/// (`cpu::isUnsignedIntegerColorAttachmentFormat`), not any element's own
/// `ComponentType` -- a SPIR-V-sourced stage's signature can never
/// actually report `UInt` (`isCompatibleColorComponentType`'s own comment,
/// `Pipeline.h`), so `ComponentType` is always `SInt` regardless of
/// whether the real shader value is signed or unsigned. Reinterpreting an
/// unsigned attachment's own raw value as signed here previously turned
/// every value at or above `2^31` negative, which `packClearColor`'s own
/// unsigned-range clamp (`ImageFixture.cpp`) then floored to `0` --
/// exactly the hard cutoff `dEQP-VK.pipeline.monolithic.sampler.
/// exact_sampling.r32_uint.*` caught. \p Elems may hold more than one
/// element when SPIR-V's `Component` decoration splits a single color
/// attachment's location across several otherwise-unrelated interface
/// variables -- see `readFragmentColor`'s own multi-element overload
/// above for why. Any component not covered by any element in \p Elems
/// keeps its own SPIR-V/GLSL-defined identity value (`0` here, `1` for a
/// missing alpha), exactly like the single-element case's own
/// `ComponentCount`-gated default used to.
void readFragmentColorInt(const StageStorage &FSOutput,
                          ArrayRef<const SignatureElement *> Elems,
                          uint32_t Invocation, bool Unsigned,
                          std::array<double, 4> &RGBA, ArrayRef<uint32_t> Rows) {
  bool Signed = !Unsigned;
  RGBA = {0.0, 0.0, 0.0, 1.0};
  for (size_t I = 0; I != Elems.size(); ++I) {
    const SignatureElement &Elem = *Elems[I];
    for (unsigned C = 0; C != Elem.ComponentCount; ++C) {
      unsigned Dest = Elem.FirstComponent + C;
      if (Dest >= 4)
        continue;
      uint32_t Raw =
          FSOutput.readRaw(Elem.ElementID, Elem.FirstComponent + C, Invocation,
                          Rows[I]);
      RGBA[Dest] = Signed ? static_cast<double>(static_cast<int32_t>(Raw))
                          : static_cast<double>(Raw);
    }
  }
}

/// (Roadmap L411) Returns the value range Vulkan's own blend-clamping
/// rule requires \p Format's blend inputs (fragment/attachment colors,
/// and blend-constant factors) be clamped to before evaluating the
/// blend equation -- `[0, 1]` for a `_UNORM` format or `[-1, 1]` for a
/// `_SNORM` format -- or `std::nullopt` for a floating-point format
/// (per spec: "If the color attachment is floating-point, no clamping
/// occurs"). Every blend-eligible format `mergeColor` can reach here
/// (`RenderPass.cpp`'s own `isSupportedColorAttachmentFormat`) is
/// either float (checked first) or a fixed-point normalized format --
/// and of those, only `R16G16B16A16_SNORM` is signed (that same
/// predicate never admits `R8G8B8A8_SNORM`/`B8G8R8A8_SNORM` at all,
/// confirmed by CTS itself reporting both `NotSupported` for
/// blending), so this can be a short, explicit check rather than a
/// fully enumerated per-format table. `R11G11B10_FLOAT` (an *unsigned*
/// float format, packed into `B10G11R11_UFLOAT_PACK32`) was missing
/// from the float list below until `L411` root-caused it: every other
/// float format was already listed, but this one fell through to the
/// `[0, 1]` UNORM-style default, silently clamping any intermediate
/// blend value above `1.0` (e.g. a prior draw's `Add`-blended result in
/// this unsigned-float format, which has no upper bound at `1.0`)
/// before a later draw's `Max`/`Min` blend op could ever see it --
/// `dEQP-VK.pipeline.*.blend.dual_source.*b10g11r11_ufloat_pack32*`'s
/// 66 residual "Image mismatch" Fails, see `VulkanCTSReport.md`.
std::optional<std::pair<double, double>>
blendClampRange(cpu::ResourceFormat Format) {
  switch (Format) {
  case cpu::ResourceFormat::R32_FLOAT:
  case cpu::ResourceFormat::R32G32_FLOAT:
  case cpu::ResourceFormat::R32G32B32_FLOAT:
  case cpu::ResourceFormat::R32G32B32A32_FLOAT:
  case cpu::ResourceFormat::R16G16B16A16_FLOAT:
  case cpu::ResourceFormat::R16_FLOAT:
  case cpu::ResourceFormat::R16G16_FLOAT:
  case cpu::ResourceFormat::R11G11B10_FLOAT:
  case cpu::ResourceFormat::E5B9G9R9_UFLOAT:
    return std::nullopt;
  case cpu::ResourceFormat::R8_SNORM:
  case cpu::ResourceFormat::R8G8_SNORM:
  case cpu::ResourceFormat::R8G8B8A8_SNORM:
  case cpu::ResourceFormat::R16_SNORM:
  case cpu::ResourceFormat::R16G16_SNORM:
  case cpu::ResourceFormat::R16G16B16A16_SNORM:
    return std::make_pair(-1.0, 1.0);
  default:
    return std::make_pair(0.0, 1.0);
  }
}

/// (Roadmap L237) Whether \p Format supports a logic op at all, per spec:
/// "Logical operations are applied only for signed and unsigned integer
/// and normalized integer framebuffer color attachments... not applied to
/// floating-point or sRGB format color attachments." `dEQP-VK.pipeline.
/// monolithic.logic_op_na_formats.*` ("na" = "not applicable") exercises
/// exactly this -- a `logicOpEnable` pipeline drawing to one of these
/// formats must still succeed, simply behaving as if blending were
/// disabled for that draw (`mergeColor`'s own caller below), not fail.
/// Every format `RenderPass.cpp`'s own `isSupportedColorAttachmentFormat`
/// admits is either one of the floats/sRGB formats explicitly excluded
/// here or a normalized/integer format that does support a logic op, so
/// this can enumerate the (short) exclusion list rather than needing a
/// fully-enumerated inclusion table.
bool formatSupportsLogicOp(cpu::ResourceFormat Format) {
  switch (Format) {
  case cpu::ResourceFormat::R32_FLOAT:
  case cpu::ResourceFormat::R32G32_FLOAT:
  case cpu::ResourceFormat::R32G32B32_FLOAT:
  case cpu::ResourceFormat::R32G32B32A32_FLOAT:
  case cpu::ResourceFormat::R16G16B16A16_FLOAT:
  case cpu::ResourceFormat::R16_FLOAT:
  case cpu::ResourceFormat::R16G16_FLOAT:
  case cpu::ResourceFormat::R11G11B10_FLOAT:
  case cpu::ResourceFormat::R8G8B8A8_UNORM_SRGB:
  case cpu::ResourceFormat::B8G8R8A8_UNORM_SRGB:
    return false;
  default:
    return true;
  }
}

/// (Roadmap L237) The uniform per-component byte width `mergeColor`'s
/// real logic-op implementation below needs to apply `applyLogicOp` at
/// the right byte granularity -- `std::nullopt` for a packed-bitfield
/// format (e.g. `R10G10B10A2_*`, whose sub-byte component boundaries
/// `applyLogicOp`'s own whole-byte operation cannot express) or a
/// channel-reordered format (e.g. `B8G8R8A8_*`, whose memory byte order
/// does not match `Blend.WriteMask`'s logical R/G/B/A bit order) -- no
/// real `logic_op`/`logic_op_na_formats` CTS case exercises either of
/// those today, so both are left as an explicit "not yet implemented"
/// error below rather than guessed at. Every format returned here is
/// already covered by `formatSupportsLogicOp` returning `true`.
std::optional<unsigned>
logicOpComponentByteWidth(cpu::ResourceFormat Format) {
  switch (Format) {
  case cpu::ResourceFormat::R8_UNORM:
  case cpu::ResourceFormat::R8_UINT:
  case cpu::ResourceFormat::R8_SINT:
  case cpu::ResourceFormat::R8G8_UNORM:
  case cpu::ResourceFormat::R8G8_UINT:
  case cpu::ResourceFormat::R8G8_SINT:
  case cpu::ResourceFormat::R8G8B8A8_UNORM:
  case cpu::ResourceFormat::R8G8B8A8_UINT:
  case cpu::ResourceFormat::R8G8B8A8_SINT:
    return 1;
  case cpu::ResourceFormat::R16_UINT:
  case cpu::ResourceFormat::R16_SINT:
  case cpu::ResourceFormat::R16G16_UINT:
  case cpu::ResourceFormat::R16G16_SINT:
  case cpu::ResourceFormat::R16G16B16A16_UNORM:
  case cpu::ResourceFormat::R16G16B16A16_SNORM:
  case cpu::ResourceFormat::R16G16B16A16_UINT:
  case cpu::ResourceFormat::R16G16B16A16_SINT:
    return 2;
  case cpu::ResourceFormat::R32_UINT:
  case cpu::ResourceFormat::R32_SINT:
  case cpu::ResourceFormat::R32G32_UINT:
  case cpu::ResourceFormat::R32G32_SINT:
  case cpu::ResourceFormat::R32G32B32_UINT:
  case cpu::ResourceFormat::R32G32B32_SINT:
  case cpu::ResourceFormat::R32G32B32A32_UINT:
  case cpu::ResourceFormat::R32G32B32A32_SINT:
    return 4;
  default:
    return std::nullopt;
  }
}

/// Merges a fragment's new color \p Src into \p Texel (the attachment's
/// existing texel, read and overwritten in place) per \p Pipeline's blend/
/// logic-op/write-mask state (roadmap R33). A logic op, when enabled,
/// takes priority over blending -- matching Vulkan/Direct3D, where
/// enabling one disables the other. Per spec, a format that does not
/// support logic ops at all (`formatSupportsLogicOp`) simply behaves as
/// if blending were disabled instead of erroring (roadmap L237); a
/// format that does but has no byte-level implementation yet
/// (`logicOpComponentByteWidth`) still errors, matching this file's usual
/// "mechanical, added on demand" precedent. \p Src1 is the fragment
/// stage's second color output for a dual-source blend factor (see
/// `blendColor`'s own comment), or all-zero when the pipeline has none.
Error mergeColor(const BlendState &Blend, bool LogicOpEnable, LogicOp Logic,
                 const std::array<float, 4> &BlendConstants,
                 cpu::ResourceFormat Format, const std::array<double, 4> &Src,
                 const std::array<double, 4> &Src1,
                 MutableArrayRef<uint8_t> Texel,
                 bool TruncateSmallFloats = false,
                 bool SinglePrecisionUnorm = false) {
  if (LogicOpEnable && formatSupportsLogicOp(Format)) {
    std::optional<unsigned> CompWidth = logicOpComponentByteWidth(Format);
    if (!CompWidth && Format == cpu::ResourceFormat::R10G10B10A2_UINT) {
      // Packed fields: apply the op per component, then mask to its width.
      std::array<double, 4> SrcValues{}, DstValues{};
      std::array<uint8_t, 4> SrcBytes{};
      if (Error E = packClearColor(Format, Src, SrcBytes))
        return E;
      if (Error E = unpackColor(Format, SrcBytes, SrcValues))
        return E;
      if (Error E = unpackColor(Format, Texel, DstValues))
        return E;
      constexpr std::array<unsigned, 4> Bits = {10, 10, 10, 2};
      for (unsigned C = 0; C != 4; ++C)
        if ((Blend.WriteMask >> C) & 1u) {
          uint32_t Mask = (1u << Bits[C]) - 1u;
          uint32_t S = static_cast<uint32_t>(SrcValues[C]);
          uint32_t D = static_cast<uint32_t>(DstValues[C]);
          uint32_t R = 0;
          for (unsigned B = 0; B != 4; ++B)
            R |= uint32_t(applyLogicOp(Logic, uint8_t(S >> (8 * B)),
                                       uint8_t(D >> (8 * B))))
                 << (8 * B);
          DstValues[C] = static_cast<double>(R & Mask);
        }
      return packClearColor(Format, DstValues, Texel);
    }
    if (!CompWidth)
      return createStringError(inconvertibleErrorCode(),
                               "logic ops are not yet implemented for this "
                               "packed/channel-reordered color format "
                               "(mechanical, added on demand)");
    std::array<uint8_t, 16> SrcBytesStorage{};
    MutableArrayRef<uint8_t> SrcBytes(SrcBytesStorage.data(), Texel.size());
    if (Error E = packClearColor(Format, Src, SrcBytes))
      return E;
    unsigned NumComponents = Texel.size() / *CompWidth;
    for (unsigned C = 0; C != NumComponents; ++C) {
      if (!((Blend.WriteMask >> C) & 1u))
        continue;
      for (unsigned B = 0; B != *CompWidth; ++B) {
        unsigned Idx = C * *CompWidth + B;
        Texel[Idx] = applyLogicOp(Logic, SrcBytes[Idx], Texel[Idx]);
      }
    }
    return Error::success();
  }

  std::array<double, 4> Final = Src;
  if (Blend.BlendEnable && !LogicOpEnable) {
    // (Roadmap H8p) Blending is only defined for a floating-point/
    // normalized color format per spec (an integer format's own
    // `VkFormatFeatureFlags` never advertises `COLOR_ATTACHMENT_BLEND_
    // BIT`, confirmed by the real CTS run this row's own investigation
    // used, `Format.cpp`'s `formatFeatureFlags`) -- this combination was
    // unreachable before this row (no integer fragment output could be
    // drawn at all), but is newly reachable now, so it needs its own
    // explicit rejection rather than silently blending nonsensical bits.
    if (cpu::isIntegerColorAttachmentFormat(Format))
      return createStringError(inconvertibleErrorCode(),
                               "blending is not defined for an integer "
                               "color attachment format");
    std::array<double, 4> Dst{};
    if (Error E = unpackColor(Format, Texel, Dst))
      return E;
    // (Roadmap L125z) Per spec, a fixed-point (normalized) attachment's
    // source/destination colors and blend-constant factors are each
    // clamped to the format's own `[0, 1]`/`[-1, 1]` range *before* the
    // blend equation runs -- not just clamped once at the very end when
    // the result is packed back to bits (`packClearColor`'s own clamp,
    // still needed for the *result*, is not a substitute: clamping the
    // inputs first changes the product/sum that clamp then sees, e.g.
    // `clamp(2.0)*0.5 = 0.5` vs the unclamped `2.0*0.5 = 1.0`).
    std::array<double, 4> ClampedSrc = Src;
    std::array<double, 4> ClampedDst = Dst;
    std::array<double, 4> ClampedSrc1 = Src1;
    std::array<float, 4> ClampedConstants = BlendConstants;
    if (std::optional<std::pair<double, double>> Range =
            blendClampRange(Format)) {
      for (unsigned C = 0; C != 4; ++C) {
        ClampedSrc[C] = std::clamp(ClampedSrc[C], Range->first, Range->second);
        ClampedDst[C] = std::clamp(ClampedDst[C], Range->first, Range->second);
        ClampedSrc1[C] =
            std::clamp(ClampedSrc1[C], Range->first, Range->second);
        ClampedConstants[C] = static_cast<float>(std::clamp(
            static_cast<double>(ClampedConstants[C]), Range->first,
            Range->second));
      }
    }
    Final = blendColor(Blend, ClampedSrc, ClampedDst, ClampedConstants,
                       ClampedSrc1);
  }
  if (Blend.WriteMask != 0xF) {
    std::array<double, 4> Dst{};
    if (Error E = unpackColor(Format, Texel, Dst))
      return E;
    for (unsigned C = 0; C != 4; ++C)
      if (!((Blend.WriteMask >> C) & 1u))
        Final[C] = Dst[C];
  }
  if (TruncateSmallFloats)
    truncateSmallFloats(Format, Final);
  if (SinglePrecisionUnorm)
    quantizeUnormSinglePrecision(Format, Final);
  return packClearColor(Format, Final, Texel);
}

} // namespace

/// (Roadmap H21c/H21e/L419(n)) Captures every `Output`-direction element of
/// \p Elements with its own `XfbBuffer`/`XfbOffset`/`XfbStride` into \p
/// Draw's own bound transform-feedback buffers, emitting one XFB record
/// per entry of \p FlatIndices (in order) and reading each element's
/// scalar values from \p Output's row `FlatIndices[Pos]` for the record at
/// output position `Pos` -- the shared logic roadmap H21c's original
/// vertex-shader-only capture used, factored out so H21e's geometry-
/// shader-sourced capture (a different `Elements`/`Output`/`FlatIndices`
/// triple, the same buffer-write shape) can reuse it verbatim rather than
/// duplicating it.
///
/// (Roadmap L419(n)) `FlatIndices` decouples the *write* position (`Pos`,
/// always sequential, one per captured XFB record) from the *read*
/// position (`FlatIndices[Pos]`, the source vertex-shader invocation):
/// for `List`-style topologies and the geometry-shader-sourced path, every
/// invocation is already its own output record in order, so `FlatIndices`
/// is simply `{0, 1, ..., Count-1}`; for `Strip`/`Fan`/`*WithAdjacency`
/// topologies (no geometry shader), the Vulkan spec requires XFB to
/// capture one record per *assembled primitive's* vertex, which duplicates
/// shared vertices (strips/fans) or drops adjacency-only vertices
/// (adjacency topologies) relative to the raw per-invocation count --
/// exactly what a non-trivial `FlatIndices` sequence (built from the same
/// `TriIndices`/`LineIndices` primitive assembly consumed for rasterizing)
/// supplies.
/// (Roadmap L419(n)) Builds the trivial `{0, 1, ..., Count-1}` source-index
/// sequence `captureTransformFeedback`'s geometry-shader-sourced callers
/// want: that path's own `Output` (`GeomStreamOutput`/a `flattenStream`
/// result) is already merged into one in-order record per captured
/// vertex, so every output position's source row is itself.
static llvm::SmallVector<uint32_t, 16>
makeSequentialXfbIndices(uint32_t Count) {
  llvm::SmallVector<uint32_t, 16> Indices;
  Indices.reserve(Count);
  for (uint32_t Flat = 0; Flat != Count; ++Flat)
    Indices.push_back(Flat);
  return Indices;
}

static void captureTransformFeedback(llvm::ArrayRef<const SignatureElement *>
                                         Elements,
                                     const StageStorage &Output,
                                     llvm::ArrayRef<uint32_t> FlatIndices,
                                     const PreparedDraw &Draw) {
  uint32_t Count = static_cast<uint32_t>(FlatIndices.size());
  // Every element captured to the same `XfbBuffer` shares that buffer's
  // own per-vertex record stride (a real shader repeats SPIR-V's
  // `XfbStride` decoration on every one of that buffer's captured
  // variables); \p Count newly emitted vertices must advance that
  // buffer's running byte counter exactly once, not once per element
  // captured to it, so each buffer's base (already-captured) vertex
  // count is computed once, from the first such element found, before
  // the per-element write loop below.
  //
  // (Roadmap H101g) An `XfbBufferArrayStride != 0` element's own
  // `RowCount` rows do *not* share one buffer the way every other
  // element's rows do -- GLSL's own "array of block instances" syntax
  // (`layout(...) out BlockB { ... } blockB[N];`) captures each
  // `blockB[k]` to its own, separately-bound buffer `XfbBuffer + k` --
  // so this element's own progress must be tracked (and later advanced)
  // once per instance, at `BufIdx + Instance`, not once at `BufIdx`
  // alone.
  struct XfbBufferProgress {
    uint32_t Stride = 0;
    uint64_t BaseVertex = 0;
    bool Seen = false;
  };
  llvm::SmallVector<XfbBufferProgress, 4> Progress(Draw.XfbBuffers.size());
  auto SeedProgress = [&](uint32_t BufIdx, uint32_t Stride) {
    if (BufIdx >= Draw.XfbBuffers.size() ||
        !Draw.XfbBuffers[BufIdx].CapturedBytes || Stride == 0)
      return;
    XfbBufferProgress &Prog = Progress[BufIdx];
    if (Prog.Seen)
      return;
    Prog.Stride = Stride;
    Prog.BaseVertex = *Draw.XfbBuffers[BufIdx].CapturedBytes / Stride;
    Prog.Seen = true;
  };
  for (const SignatureElement *Elt : Elements) {
    if (Elt->Direction != SignatureDirection::Output || !Elt->XfbBuffer)
      continue;
    uint32_t BaseBufIdx = *Elt->XfbBuffer;
    if (Elt->XfbBufferArrayStride != 0) {
      uint32_t InstanceCount = Elt->RowCount / Elt->XfbBufferArrayStride;
      for (uint32_t Instance = 0; Instance != InstanceCount; ++Instance)
        SeedProgress(BaseBufIdx + Instance, Elt->XfbStride);
    } else {
      SeedProgress(BaseBufIdx, Elt->XfbStride);
    }
  }
  for (const SignatureElement *Elt : Elements) {
    // (Roadmap L419(p)) `Elt->XfbBuffer` being set but `Elt->XfbOffset`
    // absent is a deliberate "hole": glslang stamps every scalar sharing a
    // `Component`-packed `Location` with the whole group's `XfbBuffer`/
    // `XfbStride` even when this particular one carries no explicit
    // `xfb_offset` of its own, meaning it is not actually written to the
    // buffer at all (see `SignatureElement::XfbOffset`'s own comment).
    // Skipping it here, rather than defaulting its offset to 0, is what
    // keeps it from silently overwriting whatever another, genuinely
    // captured element at byte offset 0 of the same buffer/record wrote.
    if (Elt->Direction != SignatureDirection::Output || !Elt->XfbBuffer ||
        !Elt->XfbOffset)
      continue;
    uint32_t BaseBufIdx = *Elt->XfbBuffer;
    if (Elt->XfbStride == 0)
      continue;
    // (Roadmap H101b) An element with `RowCount > 1` (e.g. a multi-
    // member interface block's own array-typed member, `ivec2 b[3]`,
    // decomposed into one `SignatureElement` per member -- see
    // `CanonicalizeStage.cpp`'s `addElements` -- rather than one per
    // array row) captures every one of its rows, not just row 0: each
    // row occupies its own consecutive `ComponentCount`-many-`uint32_t`
    // span in the XFB record, exactly the same back-to-back packing
    // `resolveRowComponent`/`getMemberOffset` already assume when
    // resolving a *load*/*store*'s own byte offset back into this same
    // `(Row, Component)` shape (CanonicalizeStage.cpp). Before this,
    // only `Row=0` was ever captured (`readRaw`'s own `Row` parameter
    // defaults to 0), silently leaving every later row's own XFB bytes
    // at whatever the buffer was already filled with (typically zero)
    // -- found via `dEQP-VK.transform_feedback.fuzz.random_geometry.
    // all_instance_array.75`'s own `ivec2 b[3]` member, whose `b[1]`/
    // `b[2]` rows read back as 0 instead of their real stored value.
    //
    // (Roadmap H101g) `XfbBufferArrayStride != 0` is the one exception
    // to that same-buffer packing: `Row` splits into `(Instance,
    // InnerRow) = (Row / XfbBufferArrayStride, Row %
    // XfbBufferArrayStride)`, and each row goes to buffer `BaseBufIdx +
    // Instance` at byte offset `InnerRow * ComponentCount * 4` within
    // it, rather than every row packing into `BaseBufIdx` alone -- see
    // this function's own leading comment and `Signature.h`'s
    // `XfbBufferArrayStride` for the full story.
    uint64_t RowSizeBytes = uint64_t(Elt->ComponentCount) * sizeof(uint32_t);
    for (uint32_t Row = 0; Row != Elt->RowCount; ++Row) {
      uint32_t BufIdx = BaseBufIdx;
      uint64_t RowByteOffset = Row * RowSizeBytes;
      if (Elt->XfbBufferArrayStride != 0) {
        BufIdx = BaseBufIdx + Row / Elt->XfbBufferArrayStride;
        RowByteOffset =
            (Row % Elt->XfbBufferArrayStride) * RowSizeBytes;
      }
      // A leaf of an array of structs steps by the struct's own size
      // between instances (see `SignatureElement::XfbInstanceRows`).
      if (Elt->XfbInstanceRows != 0)
        RowByteOffset =
            uint64_t(Row / Elt->XfbInstanceRows) * Elt->XfbInstanceStride +
            uint64_t(Row % Elt->XfbInstanceRows) * RowSizeBytes;
      if (BufIdx >= Draw.XfbBuffers.size())
        continue;
      const feme::graphics::PreparedDraw::XfbCaptureBuffer &CB =
          Draw.XfbBuffers[BufIdx];
      if (!CB.CapturedBytes)
        continue;
      uint64_t BaseVertex = Progress[BufIdx].BaseVertex;
      for (uint32_t Pos = 0; Pos != Count; ++Pos) {
        uint32_t Flat = FlatIndices[Pos];
        uint64_t RecordStart =
            (BaseVertex + Pos) * Elt->XfbStride + *Elt->XfbOffset;
        uint64_t RowStart = RecordStart + RowByteOffset;
        for (uint32_t C = 0; C != Elt->ComponentCount; ++C) {
          uint64_t Dst = RowStart + uint64_t(C) * sizeof(uint32_t);
          // (roadmap F10-style) A destination past the bound buffer's own
          // byte range is dropped, not fatal -- the same "clamp/skip
          // rather than fail the whole draw" out-of-bounds convention
          // `robustBufferAccess` already uses elsewhere in this file.
          if (Dst + sizeof(uint32_t) > CB.Data.size())
            continue;
          uint32_t Bits = Output.readRaw(Elt->ElementID,
                                        Elt->FirstComponent + C, Flat, Row);
          std::memcpy(CB.Data.data() + Dst, &Bits, sizeof(Bits));
        }
      }
    }
  }
  for (size_t BufIdx = 0; BufIdx != Progress.size(); ++BufIdx)
    if (Progress[BufIdx].Seen)
      *Draw.XfbBuffers[BufIdx].CapturedBytes +=
          uint64_t(Count) * Progress[BufIdx].Stride;
}

/// Direct3D stream output of one stream's primitives, each
/// \p VerticesPerPrimitive consecutive entries of \p Vertices naming rows of
/// \p Output. A primitive is written only when every buffer the stream
/// writes has room for all of it; dropped primitives still count as
/// storage needed. Every buffer the stream writes gets its filled size back,
/// clamped to the view size.
static void captureD3DStreamOutput(const PreparedDraw &Draw, uint32_t Stream,
                                   const StageStorage &Output,
                                   llvm::ArrayRef<uint32_t> Vertices,
                                   uint32_t VerticesPerPrimitive) {
  const PreparedDraw::D3DStreamOutputState &SO = *Draw.D3DStreamOutput;
  std::array<bool, 4> Used{};
  for (const auto &Entry : SO.Entries)
    if (Entry.Stream == Stream && Entry.OutputSlot < 4)
      Used[Entry.OutputSlot] = true;
  std::array<uint64_t, 4> Offsets{};
  for (unsigned Slot = 0; Slot != 4; ++Slot)
    if (Used[Slot] && SO.Buffers[Slot].FilledSize)
      Offsets[Slot] = *SO.Buffers[Slot].FilledSize;
  uint64_t Primitives =
      VerticesPerPrimitive ? Vertices.size() / VerticesPerPrimitive : 0;
  uint64_t Written = 0;
  for (uint64_t P = 0; P != Primitives; ++P) {
    bool Fits = true;
    for (unsigned Slot = 0; Slot != 4 && Fits; ++Slot)
      if (Used[Slot])
        Fits =
            Offsets[Slot] + uint64_t(VerticesPerPrimitive) * SO.Strides[Slot] <=
            SO.Buffers[Slot].Data.size();
    if (!Fits)
      continue;
    ++Written;
    for (uint32_t V = 0; V != VerticesPerPrimitive; ++V) {
      uint32_t Flat = Vertices[P * VerticesPerPrimitive + V];
      std::array<uint64_t, 4> Cursor = Offsets;
      for (const auto &Entry : SO.Entries) {
        if (Entry.Stream != Stream || Entry.OutputSlot >= 4)
          continue;
        uint64_t &At = Cursor[Entry.OutputSlot];
        for (uint32_t C = 0; C != Entry.ComponentCount; ++C, At += 4) {
          if (!Entry.ElementID)
            continue;
          uint32_t Bits = Output.readRaw(
              *Entry.ElementID, Entry.FirstComponent + C, Flat, Entry.Row);
          std::memcpy(SO.Buffers[Entry.OutputSlot].Data.data() + At, &Bits,
                      sizeof(Bits));
        }
      }
      for (unsigned Slot = 0; Slot != 4; ++Slot)
        if (Used[Slot])
          Offsets[Slot] += SO.Strides[Slot];
    }
  }
  for (unsigned Slot = 0; Slot != 4; ++Slot)
    if (Used[Slot] && SO.Buffers[Slot].FilledSize)
      *SO.Buffers[Slot].FilledSize = static_cast<uint32_t>(
          std::min<uint64_t>(Offsets[Slot], SO.Buffers[Slot].Data.size()));
  if (SO.Counters && Stream < 4) {
    (*SO.Counters)[Stream].PrimitivesWritten += Written;
    (*SO.Counters)[Stream].PrimitivesStorageNeeded += Primitives;
  }
}

static Error executeDrawsImpl(const GraphicsPipeline &Pipeline,
                              const PreparedDraw &Draw, uint32_t WorkerCount,
                              ThreadPoolInterface *Pool) {
  const bool D3DRaster = Pipeline.getDirect3DRasterization();
  const bool D3DMultisample = Pipeline.getDirect3DMultisample();
  uint32_t SampleCount = Pipeline.getSampleCount();
  if (SampleCount != 1 && SampleCount != 2 && SampleCount != 4 &&
      SampleCount != 8 && SampleCount != 16)
    return createStringError(inconvertibleErrorCode(),
                             "sample count %u is not yet supported (only 1, "
                             "2, 4, 8 and 16 are implemented, roadmap "
                             "R33/C4b)",
                             SampleCount);
  // Direct3D's ForcedSampleCount rasterizes at its own count; every other
  // pipeline rasterizes at its targets' count.
  const uint32_t ForcedSampleCount = Pipeline.getForcedSampleCount();
  const uint32_t RasterSampleCount =
      ForcedSampleCount ? ForcedSampleCount : SampleCount;
  const uint32_t TargetSampleBits =
      SampleCount >= 32 ? ~0u : (1u << SampleCount) - 1;
  Expected<ArrayRef<std::array<float, 2>>> SamplePositions =
      samplePositions(RasterSampleCount);
  if (!SamplePositions)
    return SamplePositions.takeError();
  // Per-pixel sample offsets of a repeating 2x2 pixel grid, indexed
  // (x & 1) + (y & 1) * 2: the standard pattern in every pixel unless
  // the pipeline centers its samples or the draw programs its positions.
  std::array<std::array<std::array<float, 2>, 16>, 4> SampleGrid{};
  for (auto &Pixel : SampleGrid)
    for (uint32_t S = 0; S != RasterSampleCount; ++S)
      Pixel[S] = Pipeline.getCenterSamplePattern()
                     ? std::array<float, 2>{0.5f, 0.5f}
                     : (*SamplePositions)[S];
  if (Draw.CustomSampleCount && Draw.CustomSampleCount == RasterSampleCount)
    SampleGrid = Draw.CustomSamplePositions;
  auto samplePosition = [&](uint32_t S, int32_t PX,
                            int32_t PY) -> const std::array<float, 2> & {
    return SampleGrid[(PX & 1) + (PY & 1) * 2][S];
  };
  if (!Draw.ResolveAttachments.empty() &&
      Draw.ResolveAttachments.size() != Draw.Attachments.size())
    return createStringError(inconvertibleErrorCode(),
                             "the draw has %zu resolve attachment(s) but "
                             "%zu color attachment(s); they must match "
                             "one-for-one or ResolveAttachments must be "
                             "empty",
                             Draw.ResolveAttachments.size(),
                             Draw.Attachments.size());
  // (Roadmap L417) Per the Vulkan spec, enabling the depth test, depth
  // write, or depth bounds test against a render target with no bound
  // depth attachment is legal, exactly like the analogous stencil case
  // directly below: there is nothing to test or write, so every
  // depth-attachment-consulting check must behave as if all three were
  // disabled, not hard-error. This used to hard-error here, latching the
  // device lost, for any pipeline whose static depth state enabled
  // testing/writes even though the render target legitimately bound no
  // depth attachment (`dEQP-VK.renderpasses.dynamic_rendering.*.
  // suballocation.ignore_ds_aspect.*.stencil_attachment_depth_aspect.*`,
  // which binds only the stencil aspect of a combined depth/stencil
  // image) -- a copy of `getDepthState()` with all three forced off in
  // this no-attachment case is handed to every depth-consulting check
  // below instead (`testDepthStencil`'s own precondition that
  // `DepthAttachment` is only dereferenced when `Depth.TestEnable` is
  // true still holds, since this copy's `TestEnable` is false exactly
  // when the attachment is unbound).
  DepthState PipelineDepth = Pipeline.getDepthState();
  if (Draw.DepthStencil.Depth.Data.empty()) {
    PipelineDepth.TestEnable = false;
    PipelineDepth.WriteEnable = false;
    PipelineDepth.BoundsTestEnable = false;
  }
  // (Roadmap L394) Per the Vulkan spec, enabling the stencil test (static
  // or dynamic, `dEQP-VK.pipeline.*.stencil.no_stencil_att.*`'s own shape)
  // against a render target with no stencil attachment is legal: the
  // stencil test is simply never performed (nothing to compare against or
  // write to), exactly as if `stencilTestEnable` were false, and the draw
  // must otherwise proceed normally (its color/depth results are
  // unaffected). This used to hard-error here, latching the device lost
  // -- a copy of `getStencilState()` with `TestEnable` forced off in this
  // no-attachment case is handed to every stencil-consulting check below
  // instead (`testDepthStencil`'s own precondition that `StencilAttachment`
  // is only dereferenced when `Stencil.TestEnable` is true still holds,
  // since this copy's `TestEnable` is false exactly when the attachment is
  // unbound).
  StencilState PipelineStencil = Pipeline.getStencilState();
  if (Draw.DepthStencil.Stencil.Data.empty())
    PipelineStencil.TestEnable = false;
  // A depth-only pipeline (no fragment shader color output) legally has
  // zero color attachments (`dEQP-VK.multiview.depth_without_fragment_
  // shader`'s own shape, roadmap H2b); the count-match check below is
  // what actually enforces consistency between the pipeline and the draw,
  // in the zero-attachment case as much as any other.
  if (Pipeline.getColorBlends().size() != Draw.Attachments.size())
    return createStringError(inconvertibleErrorCode(),
                             "the pipeline has %zu color blend state(s) but "
                             "the draw has %zu color attachment(s)",
                             Pipeline.getColorBlends().size(),
                             Draw.Attachments.size());
  // (roadmap H6e) A mesh pipeline has no vertex-input/input-assembly state
  // at all (roadmap H6f): `Pipeline.getTopology()` is meaningless for one,
  // and `Draw.MeshDraws`' own group-count draws below replace `Draw.Draws`
  // entirely, so this topology/tessellation/geometry-adjacency acceptance
  // check -- along with every other vertex-pipeline-only check up to the
  // mesh-path branch further down -- only applies to a conventional
  // pipeline.
  if (!Pipeline.hasMeshStages()) {
    switch (Pipeline.getTopology()) {
    case PrimitiveTopology::PointList:
    case PrimitiveTopology::LineList:
    case PrimitiveTopology::LineStrip:
    case PrimitiveTopology::TriangleList:
    case PrimitiveTopology::TriangleStrip:
    case PrimitiveTopology::TriangleFan:
    case PrimitiveTopology::LineListWithAdjacency:
    case PrimitiveTopology::LineStripWithAdjacency:
    case PrimitiveTopology::TriangleListWithAdjacency:
    case PrimitiveTopology::TriangleStripWithAdjacency:
      // (roadmap H7l) An adjacency topology's own adjacency vertices are
      // visible only to a bound geometry stage (`VUID-VkPipelineInput
      // AssemblyStateCreateInfo-topology-00738` requires the
      // `geometryShader` *device feature*, which this ICD always
      // advertises -- not that this particular pipeline binds a geometry
      // stage). Without one, the primitives below are assembled from the
      // adjacency topology's own *core* vertices only (`stripAdjacency`),
      // exactly as the spec's own "Primitive Topologies" text describes:
      // "if there is no geometry shader, ... adjacency ... is ignored".
      if (Pipeline.hasTessellationStages())
        return createStringError(inconvertibleErrorCode(),
                                 "a pipeline with tessellation stages must "
                                 "use the patch-list topology");
      break;
    case PrimitiveTopology::PatchList:
      if (!Pipeline.hasTessellationStages())
        return createStringError(inconvertibleErrorCode(),
                                 "the patch-list topology requires a "
                                 "pipeline with tessellation stages");
      break;
    }
    if (!Draw.MeshDraws.empty())
      return createStringError(inconvertibleErrorCode(),
                               "a non-mesh pipeline's draw cannot supply "
                               "MeshDraws; use Draws instead");
  } else if (!Draw.Draws.empty()) {
    return createStringError(inconvertibleErrorCode(),
                             "a mesh pipeline's draw cannot supply Draws; "
                             "use MeshDraws instead");
  }

  // (roadmap H6e) A mesh pipeline runs no vertex stage at all -- its
  // compiled mesh (and, optionally, task) stage is the entire
  // pre-rasterization chain -- so `VSSigValue` stays an unused, empty
  // signature in that case; `RasterSig`'s own computation further down
  // substitutes the mesh stage's signature instead in that case, never
  // reading `PreGeometrySig`/`VSSigValue`.
  EntrySignature VSSigValue;
  if (!Pipeline.hasMeshStages()) {
    Expected<EntrySignature> VSSig =
        getStageSignature(Pipeline.getVertexStage());
    if (!VSSig)
      return VSSig.takeError();
    VSSigValue = std::move(*VSSig);
  }
  // (roadmap H2j) A depth/stencil-only pipeline may legally omit its
  // fragment stage entirely; `FSSig` is then left with no elements at all,
  // which every loop below over `FSSig.Elements` (varying linkage, color
  // outputs, depth/stencil overrides) already treats as "this stage
  // declares none of these", exactly the right behavior for "no fragment
  // stage runs at all".
  EntrySignature FSSig;
  if (Pipeline.hasFragmentStage()) {
    Expected<EntrySignature> Sig =
        getStageSignature(Pipeline.getFragmentStage());
    if (!Sig)
      return Sig.takeError();
    FSSig = std::move(*Sig);
  }

  // (roadmap H4) The stage whose per-vertex outputs actually reach
  // clipping, the viewport transform and the interpolator: the domain
  // stage on a tessellating pipeline, otherwise the vertex stage. Every
  // lookup below -- `SV_Position`, the layer/viewport-index outputs, and
  // the fragment stage's varying linkage -- is against *that* stage's
  // signature, since on a tessellating pipeline the vertex stage's own
  // outputs are consumed by the hull stage instead and need not include
  // `SV_Position` at all.
  std::optional<PatchPipelineLinkage> TessLink;
  if (Pipeline.hasTessellationStages()) {
    PatchPipelineStages Stages{Pipeline.getHullStage(),
                               Pipeline.getPatchConstantStage(),
                               Pipeline.getDomainStage()};
    Expected<PatchPipelineLinkage> Link = linkPatchPipeline(VSSigValue, Stages);
    if (!Link)
      return Link.takeError();
    TessLink = std::move(*Link);
  }
  // (roadmap H5d) The stage whose primitives a geometry stage assembles
  // from: the domain stage's evaluated vertices on a tessellating
  // pipeline, otherwise the vertex stage's own -- the same "last
  // pre-vertex-stage-chain output" `TessLink` above already names.
  const EntrySignature &PreGeometrySig =
      TessLink ? TessLink->DomainSig : VSSigValue;

  // (roadmap H5d) A geometry stage, if present, becomes the new "last
  // pre-rasterization stage": every lookup below that used to read the
  // vertex/domain stage's own signature now reads the geometry stage's
  // instead, exactly mirroring how tessellation's own `TessLink` already
  // substitutes the domain stage for the vertex stage above.
  std::optional<EntrySignature> GSSig;
  SmallVector<LinkedStageElement, 4> GeomInputLinks;
  GeometryInputPrimitive GeomExpectedInput = GeometryInputPrimitive::Points;
  uint32_t GeomVerticesPerPrimitive = 0;
  if (Pipeline.hasGeometryStages()) {
    Expected<EntrySignature> Sig =
        getStageSignature(Pipeline.getGeometryStage());
    if (!Sig)
      return Sig.takeError();
    GSSig = std::move(*Sig);

    // The geometry stage's own declared input primitive class must match
    // what its producer (the tessellator's output primitive, or the
    // draw's own topology) actually assembles -- there is no implicit
    // conversion between e.g. a triangle and a triangle-with-adjacency
    // input.
    if (TessLink) {
      switch (Pipeline.getTessellationState().OutputPrimitive) {
      case TessOutputPrimitive::Point:
        GeomExpectedInput = GeometryInputPrimitive::Points;
        break;
      case TessOutputPrimitive::Line:
        GeomExpectedInput = GeometryInputPrimitive::Lines;
        break;
      case TessOutputPrimitive::TriangleCw:
      case TessOutputPrimitive::TriangleCcw:
        GeomExpectedInput = GeometryInputPrimitive::Triangles;
        break;
      }
    } else {
      switch (Pipeline.getTopology()) {
      case PrimitiveTopology::PointList:
        GeomExpectedInput = GeometryInputPrimitive::Points;
        break;
      case PrimitiveTopology::LineList:
      case PrimitiveTopology::LineStrip:
        GeomExpectedInput = GeometryInputPrimitive::Lines;
        break;
      case PrimitiveTopology::LineListWithAdjacency:
      case PrimitiveTopology::LineStripWithAdjacency:
        GeomExpectedInput = GeometryInputPrimitive::LinesAdjacency;
        break;
      case PrimitiveTopology::TriangleList:
      case PrimitiveTopology::TriangleStrip:
      case PrimitiveTopology::TriangleFan:
        GeomExpectedInput = GeometryInputPrimitive::Triangles;
        break;
      case PrimitiveTopology::TriangleListWithAdjacency:
      case PrimitiveTopology::TriangleStripWithAdjacency:
        GeomExpectedInput = GeometryInputPrimitive::TrianglesAdjacency;
        break;
      case PrimitiveTopology::PatchList:
        llvm_unreachable("PatchList always sets TessLink");
      }
    }
    if (Pipeline.getGeometryState().InputPrimitive != GeomExpectedInput)
      return createStringError(inconvertibleErrorCode(),
                               "the geometry stage's declared input "
                               "primitive class does not match the "
                               "pipeline's topology/tessellation output "
                               "primitive");
    GeomVerticesPerPrimitive = getVerticesPerPrimitive(GeomExpectedInput);

    // Links every geometry-input element (except `SV_PrimitiveID`/
    // `gl_InvocationID`, both sourced from `FemeGeometryInvocation`
    // instead, roadmap H5d-a; and `gl_ViewIndex`, likewise sourced from
    // `FemeGeometryInvocation`, roadmap H51/L109) to the producing
    // stage's matching output by `Location`/system value (e.g.
    // `SV_Position`), mirroring the fragment-input varying linkage below.
    Expected<SmallVector<LinkedStageElement, 4>> Links = linkStageElements(
        PreGeometrySig, SignatureDirection::Output, *GSSig,
        SignatureDirection::Input,
        "vertex/domain stage output -> geometry stage input",
        [](const SignatureElement &Elt) {
          return Elt.SystemValue != SignatureSystemValue::PrimitiveID &&
                 Elt.SystemValue != SignatureSystemValue::InvocationID &&
                 Elt.SystemValue != SignatureSystemValue::ViewIndex;
        });
    if (!Links)
      return Links.takeError();
    GeomInputLinks = std::move(*Links);
  }
  // (roadmap H6e) On a mesh pipeline, the mesh stage's own output
  // signature is the "last pre-rasterization stage" (there is no
  // vertex/tessellation/geometry chain at all to substitute), so it takes
  // priority over `GSSig`/`PreGeometrySig`, neither of which is ever
  // populated for a mesh pipeline (`Pipeline.hasGeometryStages()` and
  // `Pipeline.hasTessellationStages()` are both false on one).
  std::optional<EntrySignature> MeshSig;
  if (Pipeline.hasMeshStages()) {
    Expected<EntrySignature> Sig = getStageSignature(Pipeline.getMeshStage());
    if (!Sig)
      return Sig.takeError();
    MeshSig = std::move(*Sig);
  }
  // A Direct3D geometry stage declares each stream's outputs separately and
  // only the rasterized stream's reach the rasterizer, so the others are
  // dropped from the signature rasterization reads and links against.
  std::optional<EntrySignature> RasterStreamSig;
  if (!MeshSig && GSSig && D3DRaster) {
    uint32_t StreamCount =
        std::max(1u, Pipeline.getGeometryState().StreamCount);
    for (const SignatureElement &Elt : GSSig->Elements)
      if (Elt.Direction == SignatureDirection::Output)
        StreamCount = std::max(StreamCount, Elt.Stream + 1);
    uint32_t Stream = std::min(Pipeline.getRasterState().RasterizationStream,
                               StreamCount - 1);
    if (StreamCount > 1) {
      RasterStreamSig = *GSSig;
      llvm::erase_if(RasterStreamSig->Elements,
                     [Stream](const SignatureElement &Elt) {
                       return Elt.Direction == SignatureDirection::Output &&
                              Elt.Stream != Stream;
                     });
    }
  }
  const EntrySignature &RasterSig =
      MeshSig ? *MeshSig
              : (RasterStreamSig ? *RasterStreamSig
                                 : (GSSig ? *GSSig : PreGeometrySig));

  // (roadmap H5e-b, narrowed by roadmap H21d) A geometry stage that
  // *cannot* emit a single vertex -- `dEQP-VK.geometry.emit.*_emit_0_end_0`'s
  // degenerate `void main(void) {}` bodies, which call neither
  // `EmitVertex` nor `EndPrimitive` and so also declare `max_vertices =
  // 0` -- has an entirely empty signature: SPIR-V only lists an entry
  // point's *used* interface variables, and this shape uses none at all
  // (mirrors `GraphicsPipeline.cpp`'s `validateStageInterfaces`'s own
  // `GeometryNeverWrites` relaxation, made at pipeline-creation time for
  // the same reason). Such a stage can never contribute a single vertex
  // to the rasterizer on any invocation, for any draw, so every draw
  // command against this pipeline is legally a no-op rather than "the
  // last pre-rasterization stage does not write an SV_Position output".
  //
  // An empty signature alone does *not* imply that, though: a geometry
  // stage that emits real primitives but writes zero per-vertex
  // attributes on every one of them (e.g. `VK_EXT_primitives_generated_
  // query`'s own CTS shaders for every input topology but `point_list`,
  // which call `EmitVertex()`/`EndPrimitive()` a real, nonzero number of
  // times per invocation but never touch `gl_Position`/any other output)
  // reflects identically -- zero signature elements -- while still
  // needing every one of those emissions counted by `ClippingInvocations`/
  // `GeometryShaderPrimitives`. `GeometryState::MaxOutputVertices` (the
  // entry point's own declared `max_vertices`) tells the two apart: zero
  // only for a body that provably never calls `EmitVertex` at all, since
  // `EmitVertex` requires a nonzero output-vertex budget to legally write
  // into.
  if (GSSig && GSSig->Elements.empty() &&
      Pipeline.getGeometryState().MaxOutputVertices == 0)
    return Error::success();

  // (roadmap H95) A mesh entry point whose signature is entirely empty
  // (SPIR-V only lists an entry point's *used* interface variables, so
  // this shape arises whenever the entry writes no per-vertex/
  // per-primitive output at all -- e.g. the `properties.*_payload_size`/
  // `*_shared_memory_size` CTS cases' `SetMeshOutputsEXT(0, 0)`-only
  // bodies, which only ever write to a bound storage buffer) can never
  // contribute a single vertex to the rasterizer, exactly like a geometry
  // stage that emits real primitives but writes no per-vertex attributes
  // on any of them (see the comment just above) -- but, unlike that early
  // return, this must *not* itself skip the mesh (and, if bound, task)
  // stage's own dispatch below: a mesh entry can have side effects (that
  // same storage-buffer write) that must still run on every dispatched
  // invocation even though nothing it does ever reaches the rasterizer.
  // This was previously handled by an unconditional early
  // `return Error::success()` here, which happened to be correct only by
  // accident for every mesh entry this implementation could compile
  // before H93b (real per-vertex output writes)/H95 (side-effect-only
  // bodies): both landed such an entry only ever being reached with no
  // actual work left to lose by skipping its dispatch outright. That
  // stopped being true the moment a real, side-effect-only mesh body
  // (this case) needed the dispatch to still happen -- silently dropping
  // every one of its invocations' writes is the root cause of
  // `dEQP-VK.mesh_shader.ext.properties.*_payload_size`/
  // `*_shared_memory_size`'s "Unexpected shared memory result: 0".

  const SignatureElement *VSPosition = findElement(
      RasterSig, SignatureDirection::Output, SignatureSystemValue::Position);
  const SignatureElement *VSLayerOut =
      findElement(RasterSig, SignatureDirection::Output,
                  SignatureSystemValue::RenderTargetArrayIndex);
  const SignatureElement *VSViewportOut =
      findElement(RasterSig, SignatureDirection::Output,
                  SignatureSystemValue::ViewportArrayIndex);
  // (Roadmap H93b) A mesh (or, in principle, geometry) entry's own
  // authored `gl_PrimitiveID` output -- absent for every other
  // pre-rasterization chain (a plain vertex shader has no `gl_PrimitiveID`
  // output to write at all). When present, a fragment invocation's own
  // `gl_PrimitiveID` input must reflect *this* value, not the raster-order
  // `PrimitiveCounter` fallback `pushQuadTriangle`/the triangle path below
  // use when it is absent -- see `PrimitiveState::AuthoredPrimitiveID`'s
  // own comment for why reading it back at any one of the primitive's own
  // vertices is correct.
  const SignatureElement *VSPrimitiveIDOut =
      findElement(RasterSig, SignatureDirection::Output,
                  SignatureSystemValue::PrimitiveID);
  // (Roadmap H106) A mesh entry's own authored `gl_CullPrimitiveEXT`
  // output -- absent for every other pre-rasterization chain, just like
  // `VSPrimitiveIDOut` above. When present, `resolvePrimitiveState`
  // reads it back once per primitive and `PrimitiveState::Culled` skips
  // rasterizing that primitive outright.
  const SignatureElement *VSCullPrimitiveOut =
      findElement(RasterSig, SignatureDirection::Output,
                  SignatureSystemValue::CullPrimitive);
  // (roadmap H7e) Optional: not every vertex shader writes `gl_PointSize`,
  // and only a point-topology draw's own quad expansion ever reads it.
  const SignatureElement *VSPointSize = findElement(
      RasterSig, SignatureDirection::Output, SignatureSystemValue::PointSize);
  // (roadmap H7h) Optional: not every vertex shader writes
  // `gl_ClipDistance`/`gl_CullDistance`; `RowCount` gives how many of the
  // up to `maxClipDistances`/`maxCullDistances` (8) planes were actually
  // declared, read by `clipTriangle`'s/`isCulledByCullDistance`'s own
  // per-plane loops below.
  const SignatureElement *VSClipDistance =
      findElement(RasterSig, SignatureDirection::Output,
                  SignatureSystemValue::ClipDistance);
  const SignatureElement *VSCullDistance =
      findElement(RasterSig, SignatureDirection::Output,
                  SignatureSystemValue::CullDistance);
  // Each plane is one component of one row: SPIR-V declares a single
  // one-component array, while DXIL declares up to two four-component
  // elements by semantic index.
  struct DistancePlane {
    uint32_t ElementID, Component, Row;
  };
  auto collectPlanes = [&](SignatureSystemValue SystemValue) {
    SmallVector<DistancePlane, 8> Planes;
    for (const SignatureElement &E : RasterSig.Elements)
      if (E.Direction == SignatureDirection::Output &&
          E.SystemValue == SystemValue)
        for (uint32_t Row = 0; Row != E.RowCount; ++Row)
          for (uint32_t C = 0; C != E.ComponentCount; ++C)
            if (Planes.size() < 8)
              Planes.push_back({E.ElementID, E.FirstComponent + C, Row});
    return Planes;
  };
  SmallVector<DistancePlane, 8> ClipPlanes =
      collectPlanes(SignatureSystemValue::ClipDistance);
  SmallVector<DistancePlane, 8> CullPlanes =
      collectPlanes(SignatureSystemValue::CullDistance);
  unsigned ClipDistanceCount = ClipPlanes.size();
  unsigned CullDistanceCount = CullPlanes.size();
  // (roadmap H21d) The same "an entirely empty signature is legal, not a
  // validation failure" relaxation the early-return above already applies
  // to a geometry stage that can never emit at all (`MaxOutputVertices ==
  // 0`) extends here to one that *does* emit real primitives but writes
  // no per-vertex attributes on any of them -- `GSSig->Elements.empty()`
  // reaching this point (rather than triggering that earlier early
  // return) already proves `MaxOutputVertices != 0`, i.e. a real,
  // nonzero-budget `EmitVertex`/`EndPrimitive` user. Such a stage still
  // needs every emission counted (`RasterizePrimitives`'s own
  // `ClippingInvocations` increment below runs unconditionally, before
  // ever reading `VSPosition`), but has no meaningful position to clip or
  // rasterize with, so `RasterizePrimitives` bails out immediately after
  // counting rather than dereferencing a null `VSPosition`.
  //
  // (roadmap L238) That same graceful `RasterizePrimitives`-side bail-out
  // (`if (!VSPosition) return Error::success();`, just above its
  // `vertexAt` lambda) now runs for *any* pipeline missing `SV_Position`
  // entirely, not just these two special cases: per the Vulkan spec,
  // omitting the last pre-rasterization stage's `SV_Position`/
  // `gl_Position` output is always legal (the position used for
  // clipping/rasterization is simply undefined), so there is no longer a
  // hard error here at all -- only a genuinely malformed one (written,
  // but the wrong component count) still is, below. `dEQP-VK.pipeline.
  // monolithic.no_position.*`'s own real shape (any subset of the
  // pre-rasterization chain may legally omit writing position) is exactly
  // this case: its own fragment shader always outputs the same color as
  // the render target's clear color regardless of whether -- or where --
  // any triangle is ever rasterized, so this executor's own choice to
  // rasterize nothing at all for such a pipeline (rather than committing
  // to a compliant but unnecessary substitute position value) is a
  // legal, if arbitrary, resolution of that "undefined" language.
  if (VSPosition && VSPosition->ComponentCount != 4)
    return createStringError(inconvertibleErrorCode(),
                             "SV_Position output must have 4 components");

  // Link every non-system-value fragment input to the vertex output at the
  // same `Location` (Vulkan-style linkage; see "Normalized pipeline").
  SmallVector<LinkedVarying, 8> Varyings;
  for (const SignatureElement &FSIn : FSSig.Elements) {
    if (FSIn.Direction != SignatureDirection::Input)
      continue;
    // (roadmap H7x) `gl_ClipDistance`/`gl_CullDistance` read back by the
    // fragment stage: these carry no `Location` (they are builtins), so
    // they link by `SystemValue` against the same `VSClipDistance`/
    // `VSCullDistance` output this function's own vertex-side clip/cull
    // consumer (roadmap H7h) already resolved above, rather than by
    // `Location` like an ordinary varying below. Once linked, the
    // interpolation loops above/below need no further special-casing:
    // both already read/write generically over `LinkedVarying::RowCount`.
    if (FSIn.SystemValue == SignatureSystemValue::ClipDistance ||
        FSIn.SystemValue == SignatureSystemValue::CullDistance) {
      bool IsClip = FSIn.SystemValue == SignatureSystemValue::ClipDistance;
      const SignatureElement *VSOut = IsClip ? VSClipDistance : VSCullDistance;
      for (const SignatureElement &E : RasterSig.Elements)
        if (E.Direction == SignatureDirection::Output &&
            E.SystemValue == FSIn.SystemValue &&
            E.SemanticIndex == FSIn.SemanticIndex)
          VSOut = &E;
      if (!VSOut)
        return createStringError(inconvertibleErrorCode(),
                                 "fragment stage reads gl_%sDistance but the "
                                 "last pre-rasterization stage does not "
                                 "write it",
                                 IsClip ? "Clip" : "Cull");
      if (FSIn.ComponentCount > VSOut->ComponentCount ||
          FSIn.RowCount > VSOut->RowCount)
        return createStringError(inconvertibleErrorCode(),
                                 "vertex output and fragment input "
                                 "gl_%sDistance disagree on element count",
                                 IsClip ? "Clip" : "Cull");
      Varyings.push_back({VSOut->ElementID, FSIn.ElementID, FSIn.ComponentCount,
                          FSIn.RowCount, FSIn.ComponentType, FSIn.Interpolation,
                          VSOut->FirstComponent, FSIn.FirstComponent});
      continue;
    }
    if (FSIn.SystemValue == SignatureSystemValue::Barycentrics) {
      // (W4 slice 2) `SV_Barycentrics` has no producer: it is a synthetic
      // varying the triangle setup below seeds with unit vectors at each
      // original vertex, so clipping and interpolation treat it exactly
      // like any other `Float` varying.
      Varyings.push_back({SyntheticBarycentricsElementID, FSIn.ElementID,
                          FSIn.ComponentCount, FSIn.RowCount,
                          SignatureComponentType::Float, FSIn.Interpolation, 0,
                          FSIn.FirstComponent});
      continue;
    }
    if (FSIn.SystemValue != SignatureSystemValue::None)
      continue;
    if (!FSIn.Location)
      return createStringError(inconvertibleErrorCode(),
                               "fragment input element %u has no location "
                               "to link against a vertex output",
                               FSIn.ElementID);
    const SignatureElement *VSOut = nullptr;
    if (MeshSig && D3DRaster) {
      // A Direct3D mesh shader packs its per-vertex and per-primitive
      // outputs independently of the pixel shader's inputs, which link to
      // them by semantic.
      for (const SignatureElement &Out : MeshSig->Elements)
        if (Out.Direction == SignatureDirection::Output &&
            Out.SystemValue == SignatureSystemValue::None &&
            Out.SemanticIndex == FSIn.SemanticIndex &&
            StringRef(Out.SemanticName).equals_insensitive(FSIn.SemanticName))
          VSOut = &Out;
    } else {
      VSOut = findElementByLocation(RasterSig, SignatureDirection::Output,
                                    *FSIn.Location, /*Index=*/0,
                                    FSIn.FirstComponent);
    }
    // (roadmap H108) It is legal Vulkan for the last pre-rasterization
    // stage to never write a `Location` that the fragment stage reads --
    // e.g. `dEQP-VK.mesh_shader.ext.synchronization.mesh_to_frag.*.
    // subpass_dependency`'s mesh module never writes its own
    // `primitiveValue` output (only the sibling "passthrough" mesh module
    // used by the two-pipeline `memory_barrier`/`specific_barrier`
    // variants of the same test does), yet the shared fragment module
    // unconditionally reads it. Per the spec's "Shader Interfaces" text,
    // an unmatched fragment input simply has an undefined value rather
    // than making the pipeline invalid -- the same "stricter than the
    // spec allows" pattern already fixed for a missing fragment stage
    // (roadmap H2j) and an ignored mesh input-assembly state (roadmap
    // H6g-b) above. This was originally rejected outright
    // (`VK_ERROR_INITIALIZATION_FAILED` at `vkQueueSubmit`), breaking
    // every one of these otherwise-valid subpass-self-dependency shapes.
    // Leaving `FSIn` out of `Varyings` below is a valid realization of
    // "undefined value": `buildStageStorage` zero-fills the fragment
    // input storage, so the shader simply reads zero for this location.
    if (!VSOut)
      continue;
    // (roadmap L94(i)) `VK_KHR_maintenance4` allows a fragment input to
    // declare fewer vector components than its matching producer output;
    // only the fragment's own leading components are read (already what
    // this `Varyings` entry's `FSIn.ComponentCount` bound below does).
    // Mirrors the same relaxation in `GraphicsPipeline.cpp`'s
    // `validateStageInterfaces` and `StageLink.cpp`'s `linkStageElements`.
    if (FSIn.ComponentCount > VSOut->ComponentCount ||
        VSOut->RowCount != FSIn.RowCount ||
        VSOut->ComponentType != FSIn.ComponentType)
      return createStringError(inconvertibleErrorCode(),
                               "vertex output and fragment input at "
                               "location %u disagree on component/row "
                               "count or type",
                               *FSIn.Location);
    Varyings.push_back({VSOut->ElementID, FSIn.ElementID, FSIn.ComponentCount,
                        FSIn.RowCount, FSIn.ComponentType, FSIn.Interpolation,
                        VSOut->FirstComponent, FSIn.FirstComponent});
  }

  // One `SV_TargetN` fragment output per color attachment (roadmap R33's
  // "multiple render targets"), linked by `Location` the same way varyings
  // are: `FSColors[i]` writes into `Draw.Attachments[i]`.
  //
  // (roadmap L379(b)) `vkCmdSetRenderingAttachmentLocations` can remap
  // which output location feeds which attachment index; per
  // `VkRenderingAttachmentLocationInfo`'s own spec text ("map the
  // specified location value to the color attachment specified ... at the
  // corresponding index"), `Draw.ColorAttachmentLocations[AttachmentIndex]`
  // names that attachment's own *source location* directly (or
  // `0xFFFFFFFF`/`VK_ATTACHMENT_UNUSED` for "writes nowhere"), the
  // identity mapping when empty -- this function previously (incorrectly)
  // treated the array as indexed the other way around (by location,
  // naming an attachment index), an O(N) search that only ever produced
  // the right answer for a self-inverse (e.g. two-attachment swap)
  // permutation, confirmed wrong-pixel on
  // `dEQP-VK.renderpasses.dynamic_rendering.graphics_pipeline_library.
  // local_read.mapping_1_attachments_to_locs_from_1`.
  auto locationForAttachment = [&](uint32_t I) -> std::optional<uint32_t> {
    if (Draw.ColorAttachmentLocations.empty())
      return I;
    if (I >= Draw.ColorAttachmentLocations.size())
      return std::nullopt;
    uint32_t Location = Draw.ColorAttachmentLocations[I];
    // `VK_ATTACHMENT_UNUSED` (`0xFFFFFFFF`) -- this file has no Vulkan
    // header dependency, so the sentinel is spelled out literally, as the
    // surrounding file already does elsewhere for the same constant.
    if (Location == 0xFFFFFFFFu)
      return std::nullopt;
    return Location;
  };
  SmallVector<SmallVector<const SignatureElement *, 2>, 4> FSColors;
  // (Roadmap L134(b)) The `Row` within each of `FSColors[I]`'s own
  // elements that this attachment's own location resolves to -- parallel
  // to `FSColors[I]` itself, one entry per split element. Distinct from
  // index 0 whenever a single fragment-output *array* element
  // (`RowCount > 1`) spans several consecutive locations, each bound to
  // a different color attachment. Always `0` for a plain (non-array,
  // `RowCount == 1`) output, matching every prior behavior.
  SmallVector<SmallVector<uint32_t, 2>, 4> FSColorRows;
  // (roadmap H9a) A fragment-less pipeline (`GraphicsPipeline.cpp`'s own
  // pipeline-creation-time rejection of this shape removed by this same
  // row) has no fragment output to link against any color attachment at
  // all -- skip this whole per-location lookup/validation loop entirely
  // rather than have every location's lookup fail against `FSSig`'s own
  // (correctly empty) element list. `FSColors` is only ever read later,
  // within the per-quad shading path below the `!Pipeline.
  // hasFragmentStage()` early return this same file already has, so
  // leaving it empty here is never observed.
  if (Pipeline.hasFragmentStage()) {
    for (uint32_t I = 0; I != Draw.Attachments.size(); ++I) {
      if (Draw.Attachments[I].Data.empty()) {
        // (Roadmap E5) `VK_KHR_maintenance5`: this color slot's
        // `VkRenderingAttachmentInfo::imageView` was `VK_NULL_HANDLE` --
        // present but unused. The spec requires the fragment shader not to
        // write here, so no output is required (or consulted) at this
        // location either.
        FSColors.push_back({});
        FSColorRows.push_back({});
        continue;
      }
      std::optional<uint32_t> Loc = locationForAttachment(I);
      if (!Loc) {
        // (roadmap F8) No fragment output location is remapped onto this
        // attachment: it keeps whatever it already held, exactly like an
        // unused `VkRenderingAttachmentInfo` slot above.
        FSColors.push_back({});
        FSColorRows.push_back({});
        continue;
      }
      // (Roadmap L277) `findElementsCoveringLocation`, not
      // `findElementCoveringLocation`: SPIR-V's `Component` decoration
      // lets several otherwise-unrelated fragment-output elements share
      // one `Location`, each occupying its own disjoint component
      // sub-range (e.g. `dEQP-VK.glsl.440.linkage.varying.component.
      // frag_out.ivec2.*`'s two separate scalar `int` outputs, together
      // forming one `ivec2` color write) -- looking up only a single,
      // fixed-`Component` element (as this loop did before) silently
      // drops every other split element's own component(s).
      SmallVector<const SignatureElement *, 2> ThisFSColors;
      SmallVector<uint32_t, 2> ThisFSColorRows;
      findElementsCoveringLocation(FSSig, SignatureDirection::Output, *Loc,
                                   ThisFSColors, ThisFSColorRows);
      // (roadmap H11) A genuinely bound color attachment whose location
      // the fragment stage simply never declares an output for is legal
      // per the Vulkan spec's own fragment-output-interface rules (the
      // attachment keeps whatever it already held -- the same "nothing to
      // write" case as an unused `VK_NULL_HANDLE` slot or an unmapped
      // `vkCmdSetRenderingAttachmentLocations` location above), not a
      // draw-time error: `GraphicsPipeline.cpp`'s own parallel
      // pipeline-creation-time check was relaxed the same way by this same
      // row, since one pipeline's declared attachment formats need not
      // all be written by every draw that reuses it (CTS's own
      // `dEQP-VK.renderpasses.*.unused_clear_attachments.*` family shares
      // one pipeline, with its fragment stage declaring only the
      // locations *some* draw plans to use, across every location a real,
      // possibly-bound attachment format occupies).
      if (ThisFSColors.empty()) {
        FSColors.push_back({});
        FSColorRows.push_back({});
        continue;
      }
      // (Roadmap H8p) An integer color attachment (one of
      // `isIntegerColorAttachmentFormat`'s 7 formats, RuntimeABI.h) expects
      // a matching `UInt`/`SInt` fragment output instead of `Float` --
      // `expectedColorComponentType` (Pipeline.h) resolves which, so a real
      // `ivec4`/`uvec4` fragment output can now be drawn to a real integer
      // attachment rather than being hard-rejected outright regardless of
      // the attachment's own format. (Roadmap L277) Every split element
      // covering this location must independently satisfy this, and their
      // combined `FirstComponent + ComponentCount` span must not exceed 4.
      SignatureComponentType Want =
          expectedColorComponentType(Draw.Attachments[I].Format);
      for (const SignatureElement *FSColor : ThisFSColors)
        if (FSColor->ComponentCount == 0 ||
            FSColor->FirstComponent + FSColor->ComponentCount > 4 ||
            !isCompatibleColorComponentType(Want, FSColor->ComponentType))
          return createStringError(
              inconvertibleErrorCode(),
              "the fragment output at location %u mapped to color "
              "attachment %u must be a%s output of 1-4 components",
              *Loc, I,
              Want == SignatureComponentType::Float ? " floating-point"
                                                    : "n integer");
      FSColors.push_back(std::move(ThisFSColors));
      FSColorRows.push_back(std::move(ThisFSColorRows));
    }
  }

  // Dual-source blending (`VK_BLEND_FACTOR_SRC1_*`, "Dual-source blending"
  // in feme/docs/FeMeGraphicsDesign.md): `SV_Target0`'s `Index=1`
  // companion, an `EntrySignature` element sharing `Location == 0` but
  // with `Index == 1` (see `SignatureElement::Index`'s own comment).
  // Vulkan requires a pipeline using a `SRC1` factor to have exactly one
  // color attachment, so this is only ever looked up against attachment
  // 0; every other attachment's blend state reading a `SRC1` factor would
  // be a validation bug upstream, not something this executor need
  // consider.
  auto usesDualSourceBlend = [](BlendFactor F) {
    return F == BlendFactor::Src1Color || F == BlendFactor::OneMinusSrc1Color ||
           F == BlendFactor::Src1Alpha || F == BlendFactor::OneMinusSrc1Alpha;
  };
  bool NeedsSrc1 =
      !Pipeline.getColorBlends().empty() &&
      (usesDualSourceBlend(Pipeline.getColorBlends()[0].SrcColorFactor) ||
       usesDualSourceBlend(Pipeline.getColorBlends()[0].DstColorFactor) ||
       usesDualSourceBlend(Pipeline.getColorBlends()[0].SrcAlphaFactor) ||
       usesDualSourceBlend(Pipeline.getColorBlends()[0].DstAlphaFactor));
  const SignatureElement *FSColor1 = nullptr;
  if (NeedsSrc1 && Pipeline.getDualSourceAtLocationOne()) {
    FSColor1 = findElementByLocation(FSSig, SignatureDirection::Output, 1);
    if (!FSColor1 || FSColor1->ComponentCount == 0 ||
        FSColor1->ComponentCount > 4 ||
        FSColor1->ComponentType != SignatureComponentType::Float)
      return createStringError(inconvertibleErrorCode(),
                               "a dual-source blend factor is used but the "
                               "fragment stage has no floating-point output "
                               "at location 1");
  } else if (NeedsSrc1) {
    FSColor1 = findElementByLocation(FSSig, SignatureDirection::Output, 0,
                                     /*Index=*/1);
    if (!FSColor1)
      return createStringError(inconvertibleErrorCode(),
                               "a dual-source blend factor is used but the "
                               "fragment stage has no Index=1 output at "
                               "location 0");
    if (FSColor1->ComponentCount == 0 || FSColor1->ComponentCount > 4 ||
        FSColor1->ComponentType != SignatureComponentType::Float)
      return createStringError(inconvertibleErrorCode(),
                               "the Index=1 output at location 0 must be a "
                               "floating-point output of 1-4 components");
  }

  // (roadmap H7n) `alphaToCoverageEnable` generates its coverage mask from
  // the fragment stage's own output at location 0 -- independent of
  // `vkCmdSetRenderingAttachmentLocations`'s own remapping (`FSColors`
  // above) and of whether attachment 0 is even bound/written at all (a
  // real conformance case, `dEQP-VK.pipeline.*.multisample.
  // alpha_to_coverage_color_unused_attachment.*`, writes its quad color to
  // location 1 and leaves location 0's own alpha as the only
  // coverage-relevant output, with attachment 0 itself unused), so this is
  // looked up directly rather than reusing `FSColors[0]`.
  const SignatureElement *FSAlphaToCoverage = nullptr;
  if (Pipeline.getAlphaToCoverageEnable()) {
    FSAlphaToCoverage =
        findElementByLocation(FSSig, SignatureDirection::Output, 0);
    if (!FSAlphaToCoverage)
      return createStringError(inconvertibleErrorCode(),
                               "alphaToCoverageEnable is set but the "
                               "fragment stage has no output at location 0");
    if (FSAlphaToCoverage->ComponentCount == 0 ||
        FSAlphaToCoverage->ComponentCount > 4 ||
        FSAlphaToCoverage->ComponentType != SignatureComponentType::Float)
      return createStringError(inconvertibleErrorCode(),
                               "the output at location 0 must be a "
                               "floating-point output of 1-4 components "
                               "when alphaToCoverageEnable is set");
  }

  // (Roadmap L111(b)) `gl_SampleMask`/`SV_Coverage`'s own *output*-direction
  // form: a fragment shader may narrow its own coverage mask explicitly
  // (e.g. `gl_SampleMask[0] = sampleMask & gl_SampleMaskIn[0];`), ANDed
  // into each lane's coverage the same way `alphaToCoverageEnable`'s own
  // derived mask is, just always-on rather than gated by a pipeline state
  // bit (matching "the sample mask test" in `fragops.adoc`: a coverage bit
  // this output clears is cleared unconditionally, regardless of any other
  // multisample state). Absent (the common case -- most fragment shaders
  // never write this), \c nullptr, leaving every lane's coverage
  // unmodified exactly as before this row existed.
  const SignatureElement *FSSampleMaskOut = findElement(
      FSSig, SignatureDirection::Output, SignatureSystemValue::Coverage);
  if (FSSampleMaskOut &&
      (FSSampleMaskOut->ComponentCount != 1 ||
       (FSSampleMaskOut->ComponentType != SignatureComponentType::SInt &&
        FSSampleMaskOut->ComponentType != SignatureComponentType::UInt)))
    return createStringError(inconvertibleErrorCode(),
                             "a gl_SampleMask/SV_Coverage output must be a "
                             "single-component signed or unsigned integer");

  // (Roadmap E5/H3) The extent used to clamp each selected scissor rect
  // below, from the bound (non-unused) attachments only, since attachment 0
  // itself may be an unused `VK_NULL_HANDLE` slot with no extent of its own.
  // Bound attachments may differ in size (D3D12 MismatchingOutputDimensions;
  // a Vulkan framebuffer may be smaller than its attachments): like stock
  // WARP, draw only within the extent every bound attachment shares.
  uint32_t ExtentWidth = 0, ExtentHeight = 0;
  bool HaveExtent = false;
  auto ShareExtent = [&](const AttachmentView &A) {
    if (A.Data.empty())
      return;
    ExtentWidth = HaveExtent ? std::min(ExtentWidth, A.Width) : A.Width;
    ExtentHeight = HaveExtent ? std::min(ExtentHeight, A.Height) : A.Height;
    HaveExtent = true;
  };
  for (const AttachmentView &A : Draw.Attachments)
    ShareExtent(A);
  ShareExtent(Draw.DepthStencil.Depth);
  ShareExtent(Draw.DepthStencil.Stencil);
  // (roadmap H29k) A subpass with *no* attachments at all -- neither color
  // nor depth/stencil (e.g. a fragment stage kept alive purely for its
  // descriptor side effects, as `dEQP-VK.pipeline.pipeline_library.
  // graphics_library.independent_sets_random.*.mesh_frag.*`'s own shape)
  // -- leaves both loops above empty, so `ExtentWidth`/`ExtentHeight` stay
  // `0`; every triangle's scissor then got clamped against a degenerate
  // 0x0 rectangle below, and the tile-binning early-return
  // (`MinX >= MaxX || MinY >= MaxY`) discarded the entire draw before a
  // single fragment ran, even though `Draw.Scissors` (already clipped
  // against the real render area by `CommandBuffer.cpp`'s
  // `runPreparedDraw`) names a perfectly valid, non-empty rectangle. Fall
  // back to the union of the already-render-area-clipped scissor rects in
  // that case: there is nothing attachment-shaped to validate a triangle's
  // position against, but the render area itself still bounds where a
  // fragment may legally land.
  if (ExtentWidth == 0 && ExtentHeight == 0) {
    for (const ScissorRect &S : Draw.Scissors) {
      if (S.Width == 0 || S.Height == 0)
        continue;
      int64_t Right = int64_t(S.X) + S.Width;
      int64_t Bottom = int64_t(S.Y) + S.Height;
      if (Right > 0)
        ExtentWidth = std::max(ExtentWidth, uint32_t(Right));
      if (Bottom > 0)
        ExtentHeight = std::max(ExtentHeight, uint32_t(Bottom));
    }
  }
  SmallVector<uint32_t, 4> ColorElemSizes;
  for (const AttachmentView &A : Draw.Attachments) {
    if (A.Data.empty()) {
      // An unused slot has no format/extent to validate against.
      ColorElemSizes.push_back(0);
      continue;
    }
    Expected<uint32_t> ElemSize = getFixtureFormatElementSize(A.Format);
    if (!ElemSize)
      return ElemSize.takeError();
    ColorElemSizes.push_back(*ElemSize);
    size_t ExpectedSize =
        (size_t)A.Width * A.Height * A.ArrayLayers * SampleCount * *ElemSize;
    if (A.Data.size() != ExpectedSize)
      return createStringError(
          inconvertibleErrorCode(),
          "a color attachment's data is %zu byte(s), "
          "expected %zu (width * height * layer count * sample "
          "count * element size)",
          A.Data.size(), ExpectedSize);
  }

  uint32_t DrawLayerCount = getDrawLayerCount(Draw);

  // --- Depth/stencil test/write setup (roadmap R33). ---
  //
  // An early test -- performed before the fragment stage runs, using the
  // rasterizer's own interpolated depth and each face's fixed stencil
  // reference -- is only correct when the fragment stage cannot override
  // either (no `SV_Depth`/`SV_StencilRef` output), cannot conditionally
  // suppress its own side effects (no discard/demote), and has no *other*
  // observable side effects (no UAV/SSBO/image store or atomic) that must
  // run regardless of what the test decides: "An early depth pass may
  // reject side-effect invocations before fragment execution only when the
  // source API permits it" ("Early and late tests" in
  // feme/docs/FeMeGraphicsDesign.md). Per the Vulkan spec's own "Early
  // Fragment Tests" section (roadmap L329), an implementation may only
  // skip a rejected fragment's shader invocation as an *optimization* of
  // the late-test default when doing so would not change any effect the
  // API guarantees is observable -- a `fragmentStoresAndAtomics` write is
  // exactly such an effect, since it is not gated on the depth/stencil
  // test's own outcome (unlike the color/depth/stencil writes an early
  // test's own rejection already correctly suppresses). Every other case
  // defers the test until after the fragment stage returns, matching
  // output merge's own "depth, stencil, blend, and attachment writes in
  // specification order".
  //
  // (roadmap L356) That whole "may only skip as an optimization" rule is
  // the *implicit* default, used when the fragment stage declares nothing
  // about its own ordering. When it instead explicitly declares
  // `layout(early_fragment_tests) in;` (`FSExplicitEarlyFragmentTests`
  // below), the application has made a binding promise of its own that
  // overrides the usual discard/demote/memory-side-effect disqualifiers:
  // the spec requires testing (and, for any storage write, gating that
  // write on the test's own outcome) to happen before the fragment stage
  // runs, even though that stage goes on to discard or write storage
  // afterward.
  const SignatureElement *FSDepthOut = findElement(
      FSSig, SignatureDirection::Output, SignatureSystemValue::Depth);
  const SignatureElement *FSStencilRefOut = findElement(
      FSSig, SignatureDirection::Output, SignatureSystemValue::StencilRef);
  // (roadmap H2j) A fragment-less pipeline can neither write `SV_Depth`/
  // `SV_StencilRef` (its empty `FSSig` above already guarantees `FSDepthOut`/
  // `FSStencilRefOut` are null) nor discard/demote/store, so
  // `UseEarlyDepthStencil` below is unconditionally true whenever
  // depth/stencil testing is needed at all
  // at all -- matching "only vertex-stage clip/rasterize/early-depth-test,
  // no per-fragment shading" exactly.
  uint32_t FSFlags = Pipeline.hasFragmentStage()
                         ? Pipeline.getFragmentStage().SideEffectFlags
                         : 0;
  bool FSMayDiscard = (FSFlags & (cpu::FEME_CPU_ARTIFACT_USES_DISCARD |
                                  cpu::FEME_CPU_ARTIFACT_USES_DEMOTE)) != 0;
  // (roadmap L329) See this block's own leading comment: a storage
  // buffer/image write or atomic the fragment stage performs is an
  // observable effect the Vulkan spec requires regardless of the
  // depth/stencil test's own outcome, so it rules out the early-test path
  // exactly like a discard/demote or an `SV_Depth`/`SV_StencilRef` write
  // does.
  bool FSHasMemorySideEffects =
      (FSFlags & cpu::FEME_CPU_ARTIFACT_USES_MEMORY_SIDE_EFFECTS) != 0;
  // (roadmap L356) The fragment stage's own explicit `layout(early_
  // fragment_tests) in;` (SPIR-V's `EarlyFragmentTests` execution mode):
  // per spec, this is not merely a hint the "may skip a rejected
  // invocation as an optimization" wording above covers -- it is the
  // application's own binding promise that depth/stencil testing (and, for
  // a shader storage/image write, *gating* that write on the test's own
  // outcome) happens before the fragment stage runs, full stop, so
  // `UseEarlyDepthStencil` below must honor it unconditionally, overriding
  // `FSMayDiscard`/`FSHasMemorySideEffects` exactly like the automatic,
  // declaration-free inference never could: discarding or storing *after*
  // an already-complete early test/write no longer gets to undo it (see
  // `dEQP-VK.fragment_operations.early_fragment.discard_early_fragment_
  // tests_depth`/`.early_fragment_tests_depth`/the `samplemask_*_depth_
  // samples_*` family, all of which write/atomic or discard *after*
  // relying on exactly this).
  //
  // Unlike the implicit/automatic path, an explicit declaration also
  // overrides `FSDepthOut`/`FSStencilRefOut`/`FSSampleMaskOut`: it is
  // entirely legal GLSL/SPIR-V to combine `early_fragment_tests` with a
  // `gl_FragDepth`/`gl_FragStencilRefARB`/`gl_SampleMask` write in the same
  // shader (`discard_early_fragment_tests_depth`'s own fragment shader
  // does exactly this, see `vktFragmentOperationsEarlyFragmentTests.cpp`)
  // -- the spec simply says any such write is *ignored* for the test/write
  // that already happened early, using the rasterizer's own interpolated
  // depth, the pipeline's fixed stencil reference, and the rasterizer's
  // own full per-sample coverage, respectively (the early path below never
  // reads `FSDepthOut`/`FSStencilRefOut`/`FSSampleMaskOut` at all, so this
  // is automatically what happens once `UseEarlyDepthStencil` is allowed
  // to become `true` here). `alphaToCoverageEnable` and a self-referencing
  // depth/stencil input attachment remain unconditional disqualifiers even
  // for an explicit declaration: the former is a fixed-function behavior
  // keyed off the shaded color's alpha, not a value the application could
  // have promised to ignore, and the latter needs the fragment stage's own
  // `subpassLoad` to observe only earlier-ordered fragments' writes, never
  // this invocation's own early one.
  bool FSExplicitEarlyFragmentTests =
      (FSFlags & cpu::FEME_CPU_ARTIFACT_USES_EARLY_FRAGMENT_TESTS) != 0;
  bool DepthTestOrWrite = PipelineDepth.TestEnable || PipelineDepth.WriteEnable;
  // (roadmap H7d) `BoundsTestEnable` also needs the depth-read path active
  // even when neither the regular depth test nor a depth write is
  // enabled -- a pipeline may legally enable only the bounds test.
  bool NeedsDepthStencil = DepthTestOrWrite || PipelineDepth.BoundsTestEnable ||
                           PipelineStencil.TestEnable;
  // (roadmap H7n) `alphaToCoverageEnable` also forces the late path: its
  // own coverage mask depends on the fragment stage's shaded alpha output,
  // which isn't known until after the fragment stage runs, exactly like a
  // `SV_Depth`/`SV_StencilRef` write or a discard/demote above. (Roadmap
  // L111(b)) An explicit `gl_SampleMask`/`SV_Coverage` output forces it for
  // the identical reason -- the narrowed mask it produces is not known
  // until the fragment stage itself has run.
  // (roadmap L330) A subpass whose fragment stage reads its *own*
  // depth/stencil attachment back as an input attachment
  // (`subpassLoad(in_ds)`/`usubpassInput`/`isubpassInput`,
  // `VK_EXT_rasterization_order_attachment_access`'s "feedback loop"
  // pattern, see `dEQP-VK.rasterization.rasterization_order_attachment_
  // access.*`) also needs the late path, for a reason none of the checks
  // above cover: an early test's write (this very fragment's own
  // depth/stencil update) would already be visible to this *same*
  // invocation's `subpassLoad` of that attachment if the test ran before
  // the fragment stage, even though the extension's whole contract is
  // that such a read observes only *earlier*-ordered fragments' writes,
  // never its own -- exactly the "read-before-write" ordering a
  // `VK_STENCIL_OP_INCREMENT_AND_WRAP`-as-accumulator shader like this
  // one depends on. Detected generically (not just for this one CTS
  // family) by comparing `Draw.SubpassInputHeap` entries' own `Data`
  // pointers against the depth/stencil attachment's own -- `resolve
  // AttachmentView` (RenderPass.cpp) never copies attachment bytes, so a
  // self-referencing input attachment's heap entry and `Draw.DepthStencil.
  // Depth`/`Stencil` always share the identical base pointer when they
  // name the same image.
  // (Roadmap L390) `CommandBuffer.cpp`'s `buildSubpassInputHeap` always
  // appends two trailing placeholder slots to `Draw.SubpassInputHeap` --
  // for a `subpassInput`/`usubpassInput` variable with no
  // `InputAttachmentIndex` decoration at all, reading the current
  // subpass's depth/stencil attachment *directly* -- populated from
  // `Draw.DepthStencil.Depth`/`Stencil`'s own pointer unconditionally,
  // independent of whether any shader in this draw's pipeline actually
  // reaches one. Unlike every other (indexed) entry, which only exists
  // because a real `InputAttachmentIndex`-decorated `subpassLoad` can
  // reach it, these two always equal `Depth`/`Stencil`'s own pointer by
  // construction and so must be excluded from this self-referencing scan
  // -- otherwise *every* depth/stencil draw would false-positive here,
  // even ones with no fragment stage at all to declare any kind of
  // subpass input
  // (`DepthStencilResolveSkipsAspectResolveAttachmentDoesNotHave`, this
  // mechanism's own regression test, caught exactly that).
  bool HasSelfReferencingDepthStencilInput = false;
  if (NeedsDepthStencil) {
    const uint8_t *DepthData = Draw.DepthStencil.Depth.Data.data();
    const uint8_t *StencilData = Draw.DepthStencil.Stencil.Data.data();
    size_t TrailingDirectSlots =
        std::min<size_t>(2, Draw.SubpassInputHeap.size());
    for (const cpu::FemeImageDescriptor &Entry :
        Draw.SubpassInputHeap.drop_back(TrailingDirectSlots)) {
      if (!Entry.Data)
        continue;
      if ((DepthData && Entry.Data == DepthData) ||
          (StencilData && Entry.Data == StencilData)) {
        HasSelfReferencingDepthStencilInput = true;
        break;
      }
    }
  }
  bool UseEarlyDepthStencil =
      NeedsDepthStencil &&
      (FSExplicitEarlyFragmentTests ||
       (!FSDepthOut && !FSStencilRefOut && !FSMayDiscard &&
        !FSHasMemorySideEffects && !FSSampleMaskOut)) &&
      !Pipeline.getAlphaToCoverageEnable() &&
      !HasSelfReferencingDepthStencilInput;
  // (roadmap H4) Which primitive class actually reaches the rasterizer. A
  // patch-list pipeline's own topology says nothing about that -- the
  // tessellator's `TessOutputPrimitive` does -- so this is the
  // tessellator's output primitive when tessellating and the topology's
  // own class otherwise.
  enum class RasterPrimitiveClass { Point, Line, Triangle };
  RasterPrimitiveClass RasterClass = RasterPrimitiveClass::Triangle;
  if (GSSig) {
    // (roadmap H5d) A geometry stage's own declared output primitive
    // class -- not the topology/tessellator's -- is what rasterization
    // now sees: the geometry stage is the new "last pre-rasterization
    // stage".
    switch (Pipeline.getGeometryState().OutputPrimitive) {
    case GeometryOutputPrimitive::Points:
      RasterClass = RasterPrimitiveClass::Point;
      break;
    case GeometryOutputPrimitive::LineStrip:
      RasterClass = RasterPrimitiveClass::Line;
      break;
    case GeometryOutputPrimitive::TriangleStrip:
      RasterClass = RasterPrimitiveClass::Triangle;
      break;
    }
  } else if (Pipeline.hasMeshStages()) {
    // (roadmap H6e) A mesh pipeline has no topology/tessellation/geometry
    // state at all -- its own `MeshState::OutputTopology` is the sole
    // source of the rasterized primitive class, mirroring how `GSSig`
    // above supersedes the topology for a geometry pipeline.
    switch (Pipeline.getMeshState().OutputTopology) {
    case MeshOutputTopology::Points:
      RasterClass = RasterPrimitiveClass::Point;
      break;
    case MeshOutputTopology::Lines:
      RasterClass = RasterPrimitiveClass::Line;
      break;
    case MeshOutputTopology::Triangles:
      RasterClass = RasterPrimitiveClass::Triangle;
      break;
    }
  } else if (TessLink) {
    switch (Pipeline.getTessellationState().OutputPrimitive) {
    case TessOutputPrimitive::Point:
      RasterClass = RasterPrimitiveClass::Point;
      break;
    case TessOutputPrimitive::Line:
      RasterClass = RasterPrimitiveClass::Line;
      break;
    case TessOutputPrimitive::TriangleCw:
    case TessOutputPrimitive::TriangleCcw:
      RasterClass = RasterPrimitiveClass::Triangle;
      break;
    }
  } else if (Pipeline.getTopology() == PrimitiveTopology::PointList) {
    RasterClass = RasterPrimitiveClass::Point;
  } else if (Pipeline.getTopology() == PrimitiveTopology::LineList ||
             Pipeline.getTopology() == PrimitiveTopology::LineStrip ||
             Pipeline.getTopology() ==
                 PrimitiveTopology::LineListWithAdjacency ||
             Pipeline.getTopology() ==
                 PrimitiveTopology::LineStripWithAdjacency) {
    RasterClass = RasterPrimitiveClass::Line;
  }
  // (roadmap H6e) Shared by every pre-rasterization stage chain -- vertex,
  // tessellation, geometry, and now mesh: clips, viewport-transforms,
  // culls, bins into tiles and rasterizes \p AbsTriIndices/\p
  // AbsLineIndices' primitives (or every one of \p RasterOutRef's own
  // invocations, for a point-class \p RasterClass) against the bound
  // fragment stage. Exactly the same "last pre-rasterization stage's own
  // vertex storage substitutes for the vertex stage's" pattern
  // tessellation (`TessOutput`/`RasterOut`) and geometry
  // (`GeomStreamOutput`/`RasterOut`, roadmap H5d) already established --
  // the mesh path (roadmap H6e) feeds its own assembled meshlets' merged
  // storage through this exact same function rather than a fourth copy
  // of it, per this milestone's own "same clipping/rasterization path"
  // charter.
  auto RasterizePrimitives =
      [&](const StageStorage &RasterOutRef,
          llvm::ArrayRef<std::array<uint32_t, 3>> AbsTriIndices,
          llvm::ArrayRef<std::array<uint32_t, 2>> AbsLineIndices,
          RasterPrimitiveClass RasterClass,
          // (roadmap H93) Explicit point-primitive-to-vertex-row indices,
          // mirroring `AbsTriIndices`/`AbsLineIndices` above. Left empty
          // (the default), a point primitive is assumed to map 1:1 onto
          // `RasterOutRef`'s own invocation range in row order -- true for
          // every non-mesh point-topology chain (vertex/geometry), where
          // each emitted point owns its own exclusive vertex row and no
          // two point primitives ever reference the same one. A mesh
          // entry's own `gl_PrimitivePointIndicesEXT` can legally violate
          // that assumption (multiple point primitives naming the same
          // vertex), so its caller below always passes real indices.
          llvm::ArrayRef<uint32_t> AbsPointIndices = {},
          // Vulkan resets fallback PrimitiveID values for every instance.
          // A zero period means this batch has no known instance boundary.
          uint32_t FallbackPrimitiveIDPeriod = 0,
          // Explicit per-primitive fallback IDs, in primitive order; when
          // non-empty they replace the running count.
          llvm::ArrayRef<uint32_t> FallbackPrimitiveIDs = {}) -> Error {
    const StageStorage *RasterOut = &RasterOutRef;
    uint32_t PrimitiveCounter = 0;
    auto nextFallbackPrimitiveID = [&]() {
      if (!FallbackPrimitiveIDs.empty()) {
        uint32_t Index = PrimitiveCounter++;
        return Index < FallbackPrimitiveIDs.size() ? FallbackPrimitiveIDs[Index]
                                                   : 0u;
      }
      uint32_t ID = PrimitiveCounter++;
      if (FallbackPrimitiveIDPeriod != 0 &&
          PrimitiveCounter == FallbackPrimitiveIDPeriod)
        PrimitiveCounter = 0;
      return ID;
    };

    // (roadmap H9) `CLIPPING_INVOCATIONS`: one per primitive entering
    // this shared clip/rasterize path, regardless of which
    // pre-rasterization chain (vertex, tessellation, geometry, mesh)
    // assembled it -- exactly why this single lambda, not a per-chain
    // counter, is the right place for both clipping counters.
    if (Draw.Stats) {
      Draw.Stats->ClippingInvocations +=
          RasterClass == RasterPrimitiveClass::Point
              ? (AbsPointIndices.empty() ? RasterOutRef.InvocationCount
                                         : AbsPointIndices.size())
              : AbsTriIndices.size() + AbsLineIndices.size();
      // Direct3D drops a mesh shader's SV_CullPrimitive primitives before
      // the clipper, so they never count there.
      if (D3DRaster && VSCullPrimitiveOut)
        for (const std::array<uint32_t, 3> &Tri : AbsTriIndices)
          if (RasterOut->readRaw(VSCullPrimitiveOut->ElementID,
                                 VSCullPrimitiveOut->FirstComponent,
                                 Tri[0]) != 0)
            --Draw.Stats->ClippingInvocations;
    }
    // D3D's clipper drops a primitive wholly outside one of the view
    // volume's x or y planes before setup, even within the guard band, so
    // it never counts as a clipper output primitive.
    auto CountsAsClipped = [&](std::initializer_list<const RasterVertex *> Vs) {
      if (!D3DRaster)
        return true;
      for (unsigned Axis = 0; Axis != 2; ++Axis) {
        bool AllAbove = true, AllBelow = true;
        for (const RasterVertex *V : Vs) {
          AllAbove &= V->Clip[Axis] > V->Clip[3];
          AllBelow &= V->Clip[Axis] < -V->Clip[3];
        }
        if (AllAbove || AllBelow)
          return false;
      }
      return true;
    };

    // (roadmap H21d, widened by roadmap L238) No `VSPosition` means the
    // last pre-rasterization stage never wrote `SV_Position`/
    // `gl_Position` at all -- legal per the Vulkan spec for any pipeline
    // (see `validateStageInterfaces`'s own updated comment,
    // `GraphicsPipeline.cpp`), not just the geometry-emits-without-
    // attributes/mesh-emits-without-attributes special cases this early
    // return originally covered -- there is no meaningful clip-space
    // position to transform or bin with, so every one of this call's own
    // primitives has already been counted above and contributes no
    // pixels, exactly as if it clipped away entirely.
    if (!VSPosition)
      return Error::success();

    // (roadmap H35/H74) `rasterizerDiscardEnable`: every pre-rasterization
    // stage chain (vertex, tessellation, geometry, mesh/task) has already
    // run in full by the time any call reaches this shared entry point --
    // including `VK_EXT_transform_feedback` capture, which happens at each
    // chain's own call site before this lambda ever runs (see
    // `captureTransformFeedback`'s callers) -- so a transform-feedback-only
    // capture pipeline still gets its real captured output. Only
    // rasterization itself and everything downstream of it (clipping, the
    // viewport transform, fragment invocation, and attachment writes) is
    // skipped, per `RasterState::DiscardEnable`'s own comment.
    if (Pipeline.getRasterState().DiscardEnable)
      return Error::success();

    std::optional<size_t> BarycentricsOffset;
    unsigned BarycentricsCount = 0;
    {
      size_t Offset = 0;
      for (const LinkedVarying &LV : Varyings) {
        if (LV.VSElementID == SyntheticBarycentricsElementID) {
          BarycentricsOffset = Offset;
          BarycentricsCount = std::min(LV.ComponentCount, 3u);
        }
        Offset += LV.RowCount * LV.ComponentCount;
      }
    }

    auto vertexAt = [&](uint32_t Flat) {
      RasterVertex V;
      for (unsigned C = 0; C != 4; ++C)
        V.Clip[C] = RasterOut->readFloat(VSPosition->ElementID, C, Flat);
      if (VSPointSize)
        V.PointSize = RasterOut->readFloat(VSPointSize->ElementID, 0, Flat);
      for (unsigned I = 0; I != ClipDistanceCount; ++I)
        V.ClipDistances[I] = RasterOut->readFloat(ClipPlanes[I].ElementID,
                                                  ClipPlanes[I].Component, Flat,
                                                  ClipPlanes[I].Row);
      for (unsigned I = 0; I != CullDistanceCount; ++I)
        V.CullDistances[I] = RasterOut->readFloat(CullPlanes[I].ElementID,
                                                  CullPlanes[I].Component, Flat,
                                                  CullPlanes[I].Row);
      V.Varyings.resize(0);
      for (const LinkedVarying &LV : Varyings)
        for (uint32_t Row = 0; Row != LV.RowCount; ++Row)
          for (uint32_t C = 0; C != LV.ComponentCount; ++C)
            V.Varyings.push_back(
                LV.VSElementID == SyntheticBarycentricsElementID
                    ? 0u
                    : RasterOut->readRaw(LV.VSElementID,
                                         LV.SourceFirstComponent + C, Flat,
                                         Row));
      return V;
    };

    // Maps one already-clipped vertex's clip-space position to its
    // rasterizer-space position/`1/w`/viewport-mapped depth (Vulkan's
    // "coordinate transformations"). Shared by the triangle path below and
    // the point/line quad-expansion path further down so both apply
    // exactly the same viewport transform.
    struct PrimitiveState {
      const ViewportState *Viewport = nullptr;
      const ScissorRect *Scissor = nullptr;
      uint32_t TargetLayer = 0;
      // The layer a fragment shader reads back: `TargetLayer`, or under
      // Direct3D rasterization the shader's unresolved output.
      uint32_t ShaderLayer = 0;
      // (Roadmap H3a) The resolved `gl_ViewportIndex` value itself, not
      // just the `Draw.Viewports`/`Draw.Scissors` slot it selects: a
      // fragment shader reading `gl_ViewportIndex` back as an input (e.g.
      // `dEQP-VK.draw.*.shader_viewport_index.fragment_shader_*`) needs the
      // resolved index value carried all the way to `FemeFragmentInvocation
      // ::ViewportIndex`, mirroring how `TargetLayer` above is already
      // carried through for `gl_Layer`/`SV_RenderTargetArrayIndex`.
      uint32_t ViewportIndex = 0;
      // The logical primitive's ID, resolved before clipping or point/line
      // expansion so every synthetic triangle keeps the same value.
      uint32_t PrimitiveID = 0;
      // (Roadmap H106) `true` when a mesh entry's own authored
      // `gl_CullPrimitiveEXT` output requested this primitive be
      // discarded; see `VSCullPrimitiveOut`'s own comment.
      bool Culled = false;
      // The facing of the polygon a point or line was decomposed from;
      // line and point primitives are front facing.
      bool FrontFacing = true;
    };
    auto resolvePrimitiveState =
        [&](uint32_t Invocation) -> std::optional<PrimitiveState> {
      uint32_t FallbackPrimitiveID =
          VSPrimitiveIDOut ? 0 : nextFallbackPrimitiveID();
      int32_t RequestedViewport = 0;
      if (VSViewportOut)
        RequestedViewport =
            readSignedStageValue(*RasterOut, *VSViewportOut, Invocation);
      std::optional<uint32_t> ViewportIndex =
          resolveViewportArrayIndex(RequestedViewport, Draw.Viewports.size());
      std::optional<uint32_t> ScissorIndex =
          resolveViewportArrayIndex(RequestedViewport, Draw.Scissors.size());
      if (D3DRaster) {
        uint32_t Requested =
            static_cast<uint32_t>(RequestedViewport) + Draw.D3DViewportOffset;
        ViewportIndex = std::min<uint32_t>(
            Requested, static_cast<uint32_t>(Draw.Viewports.size()) - 1);
        ScissorIndex = Requested < Draw.Scissors.size() ? Requested : 0;
      }
      if (!ViewportIndex || !ScissorIndex)
        return std::nullopt;

      // Default to layer 0, not `Draw.ViewIndex`: for multiview, the caller
      // (CommandBuffer.cpp) already invokes one `Draw` per view with its
      // attachments pre-sliced down to that single view's own layer, so
      // `DrawLayerCount` here is already 1 and `Draw.ViewIndex` (which can be
      // > 0) would spuriously fail `resolveRenderTargetArrayLayer` below and
      // discard every primitive. `Draw.ViewIndex` remains available to the
      // shader itself via the `ViewIndex` built-in (see `Inv.ViewIndex`);
      // this default only matters when there is no `VSLayerOut` (no shader
      // output layer), i.e. no explicit `gl_Layer`/`SV_RenderTargetArrayIndex`
      // write routing the primitive to a specific array layer.
      int32_t RequestedLayer = 0;
      if (VSLayerOut)
        RequestedLayer =
            readSignedStageValue(*RasterOut, *VSLayerOut, Invocation);
      std::optional<uint32_t> Layer = resolveRenderTargetArrayLayer(
          D3DRaster
              ? static_cast<int32_t>(static_cast<uint32_t>(RequestedLayer) +
                                     Draw.D3DLayerOffset)
              : RequestedLayer,
          DrawLayerCount);
      if (D3DRaster && !Layer)
        Layer = 0;
      if (!Layer)
        return std::nullopt;

      // (Roadmap H93b) `unflattenMeshPrimitiveRow` (and its geometry-stage
      // analogue, if one ever exists) already replicates a `PerPrimitive`
      // output -- `gl_PrimitiveID` included -- into every one of its own
      // primitive's vertex slots, exactly like `gl_Layer`/
      // `gl_ViewportIndex` above; reading it back at this same
      // \p Invocation is therefore correct regardless of which of that
      // primitive's own vertices \p Invocation names.
      std::optional<uint32_t> AuthoredPrimitiveID;
      if (VSPrimitiveIDOut)
        AuthoredPrimitiveID =
            RasterOut->readRaw(VSPrimitiveIDOut->ElementID,
                               VSPrimitiveIDOut->FirstComponent, Invocation);
      uint32_t PrimitiveID =
          AuthoredPrimitiveID ? *AuthoredPrimitiveID : FallbackPrimitiveID;

      // (Roadmap H106) Same replication argument as `AuthoredPrimitiveID`
      // just above: `unflattenMeshPrimitiveRow` already replicated
      // `gl_CullPrimitiveEXT` into every one of this primitive's own
      // vertex slots, so reading it back at this same \p Invocation is
      // correct regardless of which of the primitive's own vertices it
      // names. The value is a `bool` widened to `i32` (see
      // `getSystemValueForBuiltIn`'s own comment), so any nonzero raw
      // bit pattern means "cull".
      bool Culled = false;
      if (VSCullPrimitiveOut)
        Culled = RasterOut->readRaw(VSCullPrimitiveOut->ElementID,
                                    VSCullPrimitiveOut->FirstComponent,
                                    Invocation) != 0;

      // Direct3D's pixel shader reads back the indices as written.
      return PrimitiveState{
          &Draw.Viewports[*ViewportIndex],
          &Draw.Scissors[*ScissorIndex],
          *Layer,
          D3DRaster ? static_cast<uint32_t>(RequestedLayer) : *Layer,
          D3DRaster ? static_cast<uint32_t>(RequestedViewport) : *ViewportIndex,
          PrimitiveID,
          Culled};
    };

    auto projectVertex = [&](const RasterVertex &Vtx,
                             const ViewportState &Viewport,
                             std::array<float, 2> &Screen, float &InvW,
                             float &Depth) {
      float W = Vtx.Clip[3];
      float NdcX = Vtx.Clip[0] / W;
      float NdcY = Vtx.Clip[1] / W;
      float NdcZ = Vtx.Clip[2] / W;
      // (Roadmap L24) Per the Vulkan spec's own viewport transform
      // (`vkCmdSetViewport`'s "Coordinate Transformations" chapter), both
      // X and Y map from clip-space NDC into window space with the exact
      // same affine formula -- `Viewport.{X,Y} + (Ndc*0.5+0.5)*Viewport.
      // {Width,Height}` -- with no sign asymmetry between the two axes: a
      // real Vulkan NDC cube already has +Y pointing toward the *bottom*
      // of the viewport when `Viewport.Height` is positive (confirmed
      // against the spec's own worked formula), so no extra "1 - Ndc"
      // flip belongs here (a previous version of this formula had one,
      // erroneously matching D3D's own opposite-signed NDC convention
      // instead -- a real `gs_selective_output.test` re-run exposed it as
      // a visible top/bottom row swap for any content asymmetric enough
      // to notice, most other content being accidentally Y-symmetric
      // enough to mask it). `CanonicalizeStage.cpp`'s own former
      // `SV_POSITION`-store negation (removed alongside this fix) used to
      // compensate for the very same erroneous flip one level upstream --
      // see that file's own updated comment for why removing it, rather
      // than keeping both, is the correct fix (roadmap L24).
      Screen = {Viewport.X + (NdcX * 0.5f + 0.5f) * Viewport.Width,
                Viewport.Y + (NdcY * 0.5f + 0.5f) * Viewport.Height};
      InvW = 1.0f / W;
      Depth =
          Viewport.MinDepth + NdcZ * (Viewport.MaxDepth - Viewport.MinDepth);
      // (roadmap H7d) `depthClampEnable`: NOT clamped here. Per the
      // Vulkan spec, depth clamping is a per-*fragment* operation applied
      // to the (possibly out-of-[0,1]) depth *after* it has been
      // interpolated across the primitive, not a per-vertex clamp
      // applied before interpolation -- e.g. a triangle with one vertex
      // at depth 0.5 and two at depth -0.5 must clamp to a *uniform* 0.0
      // wherever the interpolated depth is negative, not interpolate
      // between 0.5 and a clamped-to-0.0 endpoint (which would smear a
      // gradient across the whole primitive instead). `Depth` here stays
      // the raw, unclamped viewport-mapped value; the actual clamp
      // happens once interpolated, at each `ScreenTriangle`'s single
      // depth-clamp choke point below.
    };

    // Screen-space triangles plus their owning varying storage, binned into
    // tiles for the deferred per-tile rasterization pass below.
    std::vector<ScreenTriangle> ScreenTris;
    std::vector<std::unique_ptr<SmallVector<uint32_t, 8>>> TriVaryingStore;

    // Points/lines (roadmap C4) -- and, since roadmap H7c, a
    // `PolygonMode::Line`/`Point` triangle's own edges/vertices -- reuse the
    // triangle rasterizer above by expanding each into a two-triangle
    // screen-space quad -- there being no separate point/line rasterizer,
    // only this mechanical pre-expansion -- rather than clip/rasterize a
    // 1- or 2-vertex primitive directly. The selected viewport/scissor's
    // bounds (via the tile-binning pass below) are the only "clipping" a
    // point/line gets: there is no Sutherland-Hodgman-style near/far/side-
    // plane clip here, only a whole-primitive reject when a vertex is
    // behind the eye (`W` at or below `clipTriangle`'s own `ClipEpsilon`
    // guard), since Vulkan's own point/line clipping rules are a
    // documented deviation this milestone accepts (see
    // FeMeGraphicsDesign.md's status note). `pointSizeRange`
    // (`PhysicalDeviceInfo.cpp`) is fixed at "1.0 is the only legal size"
    // (`largePoints` is not an advertised device feature), so a point's
    // quad expansion always hardcodes a 0.5-pixel half-extent. A line's
    // width/style is no longer hardcoded the same way: roadmap F5 threads
    // `RasterState::LineWidth`/`LineMode`/stipple fields
    // (`vkCmdSetLineWidth`/`VkPipelineRasterizationLineStateCreateInfo`'s
    // values) through the expansion below -- see `LineRasterizationMode`'s
    // own comment (feme/include/feme/Graphics/Pipeline.h) for the three
    // styles' shapes.
    //
    /// One corner of a synthetic point/line quad triangle, bundling every
    /// per-vertex value `pushQuadTriangle` needs: `Edge`/`Arc` (roadmap
    /// F5's per-corner perpendicular/arc-length distance, 0 and
    /// meaningless for a point) ride along the same varying-interpolation
    /// path `Depth`/`InvW` already use.
    struct QuadCorner {
      std::array<float, 2> Pos;
      float InvW;
      float Depth;
      const RasterVertex *Vtx;
      float Edge = 0.0f;
      float Arc = 0.0f;
      // (Roadmap L280) This corner's own `gl_PointCoord` `(s, t)` value
      // (0 and meaningless for a line/real triangle); see
      // `ScreenTriangle::PointCoordS`/`PointCoordT`'s own comment.
      float PointS = 0.0f;
      float PointT = 0.0f;
    };
    auto pushQuadTriangle = [&](QuadCorner A, QuadCorner B, QuadCorner C,
                                const PrimitiveState &Primitive, bool IsLine) {
      std::array<std::array<float, 2>, 3> Screen = {A.Pos, B.Pos, C.Pos};
      std::array<float, 3> InvW = {A.InvW, B.InvW, C.InvW};
      std::array<float, 3> Depth = {A.Depth, B.Depth, C.Depth};
      std::array<float, 3> Edge = {A.Edge, B.Edge, C.Edge};
      std::array<float, 3> Arc = {A.Arc, B.Arc, C.Arc};
      std::array<float, 3> PointS = {A.PointS, B.PointS, C.PointS};
      std::array<float, 3> PointT = {A.PointT, B.PointT, C.PointT};
      std::array<const RasterVertex *, 3> Src = {A.Vtx, B.Vtx, C.Vtx};
      float SArea = edgeFn(Screen[0], Screen[1], Screen[2]);
      if (SArea == 0.0f)
        return;
      if (SArea < 0.0f) {
        std::swap(Screen[1], Screen[2]);
        std::swap(InvW[1], InvW[2]);
        std::swap(Depth[1], Depth[2]);
        std::swap(Edge[1], Edge[2]);
        std::swap(Arc[1], Arc[2]);
        std::swap(PointS[1], PointS[2]);
        std::swap(PointT[1], PointT[2]);
        std::swap(Src[1], Src[2]);
      }
      auto VaryingBits = std::make_unique<SmallVector<uint32_t, 8>>();
      for (unsigned K = 0; K != 3; ++K)
        VaryingBits->append(Src[K]->Varyings.begin(), Src[K]->Varyings.end());
      ScreenTriangle ST;
      ST.Pos = Screen;
      ST.InvW = InvW;
      ST.Depth = Depth;
      ST.DepthClampLo =
          std::min(Primitive.Viewport->MinDepth, Primitive.Viewport->MaxDepth);
      ST.DepthClampHi =
          std::max(Primitive.Viewport->MinDepth, Primitive.Viewport->MaxDepth);
      ST.IsLine = IsLine;
      ST.EdgeDistance = Edge;
      ST.ArcLength = Arc;
      ST.PointCoordS = PointS;
      ST.PointCoordT = PointT;
      size_t Stride = Src[0]->Varyings.size();
      for (unsigned K = 0; K != 3; ++K)
        ST.Varyings[K] = VaryingBits->data() + K * Stride;
      // Points/lines are never culled: `VkCullModeFlags` only ever applies
      // to a "polygon" (Vulkan's "Culling" section), never to a point or
      // line primitive, so this synthetic triangle's winding carries no
      // front/back-facing meaning worth computing. The same is true of a
      // `PolygonMode::Line`/`Point` triangle's own decomposed edges/
      // vertices: the *triangle* itself was already culled by the caller
      // before decomposing it, using its own real winding, so the
      // synthetic sub-primitives below never need a second cull test. They
      // keep that triangle's facing.
      ST.FrontFacing = Primitive.FrontFacing;
      ST.PrimitiveID = Primitive.PrimitiveID;
      ST.TargetLayer = Primitive.TargetLayer;
      ST.ShaderLayer = Primitive.ShaderLayer;
      ST.ViewportIndex = Primitive.ViewportIndex;
      ST.ScissorMinX = std::max<int32_t>(0, Primitive.Scissor->X);
      ST.ScissorMinY = std::max<int32_t>(0, Primitive.Scissor->Y);
      ST.ScissorMaxX = std::min<int32_t>(
          ExtentWidth, Primitive.Scissor->X +
                           static_cast<int32_t>(Primitive.Scissor->Width));
      ST.ScissorMaxY = std::min<int32_t>(
          ExtentHeight, Primitive.Scissor->Y +
                            static_cast<int32_t>(Primitive.Scissor->Height));
      ScreenTris.push_back(ST);
      TriVaryingStore.push_back(std::move(VaryingBits));
    };

    // Expands one point (a real `PointList` invocation, or -- roadmap
    // H7c -- one vertex of a `PolygonMode::Point` triangle) into its
    // quad, `PointSize` pixels across (roadmap H7e; `largePoints`).
    // Vulkan clamps the derived size to `[pointSizeRange[0],
    // pointSizeRange[1]]` before rasterizing -- a real `deqp-vk` clamp
    // check (`dEQP-VK.rasterization.primitive_size.points.*`) exercises
    // exactly this path -- so this clamps to `[1.0,
    // Raster.MaxPointSize]` (`PhysicalDeviceInfo.cpp`'s own
    // `pointSizeRange[0]` is likewise fixed at `1.0`).
    auto emitPointQuad = [&](std::array<float, 2> P, float InvW, float Depth,
                             const RasterVertex &Vtx,
                             const PrimitiveState &Primitive) {
      float Half = std::clamp(Vtx.PointSize, 1.0f,
                              Pipeline.getRasterState().MaxPointSize) *
                   0.5f;
      QuadCorner TL{{P[0] - Half, P[1] - Half}, InvW, Depth, &Vtx,
                    /*Edge=*/0.0f, /*Arc=*/0.0f, /*PointS=*/0.0f,
                    /*PointT=*/0.0f};
      QuadCorner TR{{P[0] + Half, P[1] - Half}, InvW, Depth, &Vtx,
                    /*Edge=*/0.0f, /*Arc=*/0.0f, /*PointS=*/1.0f,
                    /*PointT=*/0.0f};
      QuadCorner BR{{P[0] + Half, P[1] + Half}, InvW, Depth, &Vtx,
                    /*Edge=*/0.0f, /*Arc=*/0.0f, /*PointS=*/1.0f,
                    /*PointT=*/1.0f};
      QuadCorner BL{{P[0] - Half, P[1] + Half}, InvW, Depth, &Vtx,
                    /*Edge=*/0.0f, /*Arc=*/0.0f, /*PointS=*/0.0f,
                    /*PointT=*/1.0f};
      pushQuadTriangle(TL, TR, BR, Primitive, /*IsLine=*/false);
      pushQuadTriangle(TL, BR, BL, Primitive, /*IsLine=*/false);
    };

    // Expands one line segment (a real `LineList`/`LineStrip` segment, or
    // -- roadmap H7c -- one edge of a `PolygonMode::Line` triangle) per
    // `Pipeline.getRasterState()`'s own `LineMode`/`LineWidth`/stipple
    // fields -- shared by the topology-level line path below and the
    // triangle-edge path above so both honor exactly the same style,
    // per `VK_KHR_line_rasterization`'s own applicability to "any line
    // segment that is drawn ... when polygonMode is VK_POLYGON_MODE_LINE"
    // as well as an ordinary line-topology primitive. \p ArcAccum is the
    // stipple pattern's arc-length parameter at the segment's start (0 for
    // an independent segment, e.g. every triangle edge, since a polygon's
    // own edges have no Vulkan-defined "connected strip" continuity to
    // preserve); returns the arc length at the segment's end, for a
    // caller that does need to keep accumulating across contiguous
    // segments (a real `LineStrip`).
    auto emitLineSegment =
        [&](std::array<float, 2> P0, float InvW0, float Depth0,
            const RasterVertex &V0, std::array<float, 2> P1, float InvW1,
            float Depth1, const RasterVertex &V1,
            const PrimitiveState &Primitive, float ArcAccum) -> float {
      const RasterState &Raster = Pipeline.getRasterState();
      float Dx = P1[0] - P0[0], Dy = P1[1] - P0[1];
      float Len = std::sqrt(Dx * Dx + Dy * Dy);
      if (Len == 0.0f)
        return ArcAccum;
      float ArcEnd = ArcAccum + Len;

      if (Raster.LineMode == LineRasterizationMode::Bresenham ||
          Raster.LineMode == LineRasterizationMode::D3DAliased) {
        // `Bresenham` mode walks the integer pixel grid directly
        // (`LineRasterizationMode`'s comment). Per the spec's "Bresenham
        // Line Segment Rasterization" section (roadmap L312), a width-1
        // line walks exactly the diamond-exit-rule pixels below; a width
        // `W > 1` line instead offsets that walk by `-(W-1)/2` pixels in
        // the line's *minor* direction (x-major: offset `y`; y-major:
        // offset `x`) and replicates each walked pixel into a `W`-tall
        // column (x-major) or `W`-wide row (y-major) of fragments, with
        // every fragment in that column/row sharing the one set of
        // interpolated attributes computed for the walked (lowest)
        // fragment -- the spec's "preferred method" of attribute
        // interpolation for wide Bresenham lines.
        bool XMajor = std::abs(Dx) >= std::abs(Dy);
        int32_t W = Raster.LineMode == LineRasterizationMode::D3DAliased
                        ? 1
                        : std::clamp(static_cast<int32_t>(
                                         std::lround(Raster.LineWidth)),
                                     1, 64);
        float MinorOffset = (W - 1) * 0.5f;
        std::array<float, 2> P0a = P0, P1a = P1;
        if (XMajor) {
          P0a[1] -= MinorOffset;
          P1a[1] -= MinorOffset;
        } else {
          P0a[0] -= MinorOffset;
          P1a[0] -= MinorOffset;
        }
        int32_t X0 = static_cast<int32_t>(std::floor(P0a[0]));
        int32_t Y0 = static_cast<int32_t>(std::floor(P0a[1]));
        int32_t X1 = static_cast<int32_t>(std::floor(P1a[0]));
        int32_t Y1 = static_cast<int32_t>(std::floor(P1a[1]));
        int32_t StepDx = std::abs(X1 - X0), Sx = X0 < X1 ? 1 : -1;
        int32_t StepDy = -std::abs(Y1 - Y0), Sy = Y0 < Y1 ? 1 : -1;
        int32_t Err = StepDx + StepDy;
        int32_t X = X0, Y = Y0;
        // (roadmap L328) The classic integer DDA walked above (`X`/`Y`/
        // `Err`) is exact only for axis-aligned/45-degree lines; for
        // other slopes it can select a different pixel than the spec's
        // literal "diamond-exit rule" (`primsrast.adoc`'s "Basic Line
        // Segment Rasterization"), which is what CTS's own reference
        // rasterizer actually verifies against (roadmap L326/L327). So
        // the DDA above is now used only as a *prediction* of where the
        // minor coordinate roughly sits at each major-axis step -- the
        // actual accept/reject decision for every candidate pixel is the
        // exact `doesLineSegmentExitDiamond` primitive below, tested
        // over a small window of candidates around that prediction
        // (rather than the reference's own brute-force whole-bounding-
        // -box sweep, `rrRasterizer.cpp`'s `init`/`rasterize`, which is
        // `O(length^2)` for near-45-degree lines): the window only needs
        // to be wide enough to cover how far the exact diamond-covered
        // pixel can stray from the plain DDA's own prediction within one
        // major step, which is at most a pixel or two even at the
        // steepest non-45-degree slopes the DDA doesn't handle exactly.
        constexpr int32_t CandidateWindow = 2;
        unsigned Bits = feme::graphics::LineSubPixelPrecisionBits;
        feme::graphics::SubpixelLineSegment SubLine{
            {feme::graphics::toSubpixelCoord(P0a[0], Bits),
             feme::graphics::toSubpixelCoord(P0a[1], Bits)},
            {feme::graphics::toSubpixelCoord(P1a[0], Bits),
             feme::graphics::toSubpixelCoord(P1a[1], Bits)}};
        auto PixelCenter = [Bits](int32_t Px,
                                  int32_t Py) -> feme::graphics::SubpixelPoint {
          int64_t HalfPixel = int64_t(1) << (Bits - 1);
          return {feme::graphics::toSubpixelCoord(Px, Bits) + HalfPixel,
                  feme::graphics::toSubpixelCoord(Py, Bits) + HalfPixel};
        };
        // (roadmap L325) The spec's "Line Stipple" section defines the
        // Bresenham stipple counter `s` as an *integer*, incremented by
        // exactly 1 "after production of each fragment of a line
        // segment" -- a per-fragment step count, not a continuous
        // arc-length/distance measure (unlike `Rectangular`/
        // `RectangularSmooth` mode below, whose own stipple parameter is
        // explicitly distance-based: "the rectangular region is
        // subdivided into adjacent unit-length rectangles"). Confirmed
        // against CTS's own reference rasterizer
        // (`SingleSampleLineRasterizer::rasterize`, `rrRasterizer.cpp`):
        // `m_stippleCounter` increments by exactly 1 per diamond-exit-
        // rule-produced pixel, shared by every one of that pixel's own
        // `W`-wide replicated fragments (a wide line's whole row/column
        // counts as one step, not `W` steps). `StippleCounter` starts at
        // `ArcAccum` so a `LineStrip`'s own stipple continuity across
        // segments (the spec's "preferred" carry-over behavior) is
        // preserved exactly as before, just now counting fragments
        // instead of accumulating distance.
        float StippleCounter = ArcAccum;
        llvm::DenseSet<uint64_t> EmittedPixels;
        auto EmitPixel = [&](int32_t Px, int32_t Py) {
          std::array<float, 2> Center{Px + 0.5f, Py + 0.5f};
          float T = ((Center[0] - P0a[0]) * Dx + (Center[1] - P0a[1]) * Dy) /
                    (Len * Len);
          T = std::clamp(T, 0.0f, 1.0f);
          RasterVertex Vt = lerpVertex(V0, V1, T, Varyings);
          float InvWt = InvW0 + (InvW1 - InvW0) * T;
          float Deptht = Depth0 + (Depth1 - Depth0) * T;
          float Arc = StippleCounter;
          for (int32_t I = 0; I < W; ++I) {
            int32_t FX = XMajor ? Px : Px + I;
            int32_t FY = XMajor ? Py + I : Py;
            QuadCorner TL{
                {float(FX), float(FY)}, InvWt, Deptht, &Vt, 0.0f, Arc};
            QuadCorner TR{
                {float(FX + 1), float(FY)}, InvWt, Deptht, &Vt, 0.0f, Arc};
            QuadCorner BR{
                {float(FX + 1), float(FY + 1)}, InvWt, Deptht, &Vt, 0.0f, Arc};
            QuadCorner BL{
                {float(FX), float(FY + 1)}, InvWt, Deptht, &Vt, 0.0f, Arc};
            pushQuadTriangle(TL, TR, BR, Primitive, /*IsLine=*/true);
            pushQuadTriangle(TL, BR, BL, Primitive, /*IsLine=*/true);
          }
          StippleCounter += 1.0f;
        };
        if (Raster.LineMode == LineRasterizationMode::D3DAliased) {
          // See `LineRasterizationMode::D3DAliased` for the rule.
          auto InDiamond = [XMajor](float X, float Y, float CX, float CY) {
            float Dist = std::abs(X - CX) + std::abs(Y - CY);
            bool Inclusive = Y > CY || (Y == CY && !XMajor && X > CX);
            return Inclusive ? Dist <= 0.5f : Dist < 0.5f;
          };
          float C0X = std::ceil(P0[0]) - 0.5f, C0Y = std::ceil(P0[1]) - 0.5f;
          float C1X = std::ceil(P1[0]) - 0.5f, C1Y = std::ceil(P1[1]) - 0.5f;
          bool StartIn = InDiamond(P0[0], P0[1], C0X, C0Y);
          bool EndIn = InDiamond(P1[0], P1[1], C1X, C1Y);
          if (StartIn && EndIn && C0X == C1X && C0Y == C1Y)
            return ArcAccum;
          float SX = P0[0], SY = P0[1], LDx = Dx, LDy = Dy;
          constexpr float Nudge = 1.0f / 256.0f;
          // Moves the start (\p MoveStart) or the end of the segment so its
          // major coordinate lands \p Nudge before the center (\p CX, \p CY)
          // in the direction of travel, keeping the segment's slope.
          auto Pull = [&](float CX, float CY, bool MoveStart) {
            float PX = MoveStart ? SX : SX + LDx;
            float PY = MoveStart ? SY : SY + LDy;
            float AX, AY;
            if (XMajor) {
              AX = (PX - CX) + (LDx > 0 ? Nudge : -Nudge);
              AY = (LDy / LDx) * AX;
            } else {
              AY = (PY - CY) + (LDy > 0 ? Nudge : -Nudge);
              AX = (LDx / LDy) * AY;
            }
            if (MoveStart) {
              SX -= AX;
              SY -= AY;
              LDx += AX;
              LDy += AY;
            } else {
              LDx -= AX;
              LDy -= AY;
            }
          };
          if (StartIn)
            Pull(C0X, C0Y, /*MoveStart=*/true);
          if (EndIn)
            Pull(C1X, C1Y, /*MoveStart=*/false);
          const float Half = 0.5f;
          const float HalfInclusive = std::nextafter(0.5f, 1.0f);
          float RightLimit = XMajor ? Half : HalfInclusive;
          float NegInvDx = -1.0f / LDx, NegInvDy = -1.0f / LDy;
          auto Covered = [&](int32_t Px, int32_t Py) {
            float CX = Px + 0.5f, CY = Py + 0.5f;
            float TX = (SX - CX) * NegInvDx;
            if (TX >= 0.0f && TX <= 1.0f) {
              float YD = SY - CY + LDy * TX;
              if (YD > -Half && YD < HalfInclusive)
                return true;
            }
            float TY = (SY - CY) * NegInvDy;
            if (TY >= 0.0f && TY <= 1.0f) {
              float XD = SX - CX + LDx * TY;
              if (XD > -Half && XD < RightLimit)
                return true;
            }
            return false;
          };
          // Walk the major axis one pixel column (row) at a time, testing a
          // few minor-axis candidates around the segment's crossing.
          float MajorStart = XMajor ? SX : SY, MinorStart = XMajor ? SY : SX;
          float MajorDelta = XMajor ? LDx : LDy,
                MinorDelta = XMajor ? LDy : LDx;
          if (MajorDelta == 0.0f)
            return StippleCounter;
          int32_t MajorExtent = XMajor ? ExtentWidth : ExtentHeight;
          int32_t MajorLo =
              std::max<int32_t>(-1, static_cast<int32_t>(std::floor(std::min(
                                        MajorStart, MajorStart + MajorDelta))) -
                                        1);
          int32_t MajorHi = std::min<int32_t>(
              MajorExtent, static_cast<int32_t>(std::floor(
                               std::max(MajorStart, MajorStart + MajorDelta))) +
                               1);
          for (int32_t M = MajorLo; M <= MajorHi; ++M) {
            float T =
                std::clamp((M + 0.5f - MajorStart) / MajorDelta, 0.0f, 1.0f);
            int32_t Minor =
                static_cast<int32_t>(std::floor(MinorStart + MinorDelta * T));
            for (int32_t D = -CandidateWindow; D <= CandidateWindow; ++D) {
              int32_t Px = XMajor ? M : Minor + D;
              int32_t Py = XMajor ? Minor + D : M;
              if (Covered(Px, Py))
                EmitPixel(Px, Py);
            }
          }
          return StippleCounter;
        }
        auto TryCandidate = [&](int32_t Px, int32_t Py) {
          uint64_t Key =
              (static_cast<uint64_t>(static_cast<uint32_t>(Px)) << 32) |
              static_cast<uint32_t>(Py);
          if (!EmittedPixels.insert(Key).second)
            return;
          if (feme::graphics::doesLineSegmentExitDiamond(
                  SubLine, PixelCenter(Px, Py), Bits))
            EmitPixel(Px, Py);
        };
        int32_t MajorSteps = std::max(StepDx, -StepDy);
        for (int32_t Step = 0;; ++Step) {
          if (XMajor) {
            for (int32_t D = -CandidateWindow; D <= CandidateWindow; ++D)
              TryCandidate(X, Y + D);
          } else {
            for (int32_t D = -CandidateWindow; D <= CandidateWindow; ++D)
              TryCandidate(X + D, Y);
          }
          if (Step == MajorSteps)
            break;
          int32_t E2 = 2 * Err;
          if (E2 >= StepDy) {
            Err += StepDy;
            X += Sx;
          }
          if (E2 <= StepDx) {
            Err += StepDx;
            Y += Sy;
          }
        }
        return StippleCounter;
      } else if (Raster.LineMode == LineRasterizationMode::D3DAntialiased ||
                 Raster.LineMode == LineRasterizationMode::D3DQuadrilateral ||
                 Raster.LineMode ==
                     LineRasterizationMode::D3DQuadrilateralNarrow) {
        // See `LineRasterizationMode::D3DAntialiased` for the rule.
        auto Snap = [](float V) { return std::nearbyint(V * 256.0f); };
        float F0X = Snap(P0[0]), F0Y = Snap(P0[1]);
        float F1X = Snap(P1[0]), F1Y = Snap(P1[1]);
        float PerpX = (F1Y - F0Y) / 256.0f, PerpY = -(F1X - F0X) / 256.0f;
        float PerpLen = std::sqrt(PerpX * PerpX + PerpY * PerpY);
        if (PerpLen == 0.0f)
          return ArcAccum;
        float HalfWidth =
            Raster.LineMode == LineRasterizationMode::D3DAntialiased     ? 2.0f
            : Raster.LineMode == LineRasterizationMode::D3DQuadrilateral ? 0.7f
                                                                         : 0.5f;
        float Scale = HalfWidth / PerpLen;
        float FX = std::nearbyint(PerpX * Scale * 256.0f) / 256.0f;
        float FY = std::nearbyint(PerpY * Scale * 256.0f) / 256.0f;
        F0X /= 256.0f;
        F0Y /= 256.0f;
        F1X /= 256.0f;
        F1Y /= 256.0f;
        // The corners' signed distances from the snapped centerline.
        float Edge = (FX * PerpX + FY * PerpY) / PerpLen;
        QuadCorner Q0{
            {F0X - FX, F0Y - FY}, InvW0, Depth0, &V0, -Edge, ArcAccum};
        QuadCorner Q1{{F0X + FX, F0Y + FY}, InvW0, Depth0, &V0, Edge, ArcAccum};
        QuadCorner Q2{{F1X + FX, F1Y + FY}, InvW1, Depth1, &V1, Edge, ArcEnd};
        QuadCorner Q3{{F1X - FX, F1Y - FY}, InvW1, Depth1, &V1, -Edge, ArcEnd};
        pushQuadTriangle(Q0, Q1, Q2, Primitive, /*IsLine=*/true);
        pushQuadTriangle(Q0, Q2, Q3, Primitive, /*IsLine=*/true);
      } else {
        // `Rectangular`/`RectangularSmooth`: a screen-space rectangle
        // `Raster.LineWidth` pixels wide, generalizing the fixed 1-pixel-
        // wide quad roadmap C4d built. `RectangularSmooth` additionally
        // feathers the quad 1 pixel wider than the nominal width on each
        // side so a fragment near the true edge gets a fractional
        // `EdgeDistance` to antialias against (see "Smooth line
        // antialiasing" in feme/docs/FeMeGraphicsDesign.md), rather than
        // the binary in/out test `Rectangular` still uses.
        float HalfWidth = Raster.LineWidth * 0.5f;
        float Feather =
            Raster.LineMode == LineRasterizationMode::RectangularSmooth ? 1.0f
                                                                        : 0.0f;
        float HalfExtent = HalfWidth + Feather;
        std::array<float, 2> Perp{-Dy / Len * HalfExtent,
                                  Dx / Len * HalfExtent};
        QuadCorner QA{{P0[0] + Perp[0], P0[1] + Perp[1]},
                      InvW0,
                      Depth0,
                      &V0,
                      HalfExtent,
                      ArcAccum};
        QuadCorner QB{{P0[0] - Perp[0], P0[1] - Perp[1]},
                      InvW0,
                      Depth0,
                      &V0,
                      -HalfExtent,
                      ArcAccum};
        QuadCorner QC{{P1[0] - Perp[0], P1[1] - Perp[1]},
                      InvW1,
                      Depth1,
                      &V1,
                      -HalfExtent,
                      ArcEnd};
        QuadCorner QD{{P1[0] + Perp[0], P1[1] + Perp[1]},
                      InvW1,
                      Depth1,
                      &V1,
                      HalfExtent,
                      ArcEnd};
        pushQuadTriangle(QA, QB, QC, Primitive, /*IsLine=*/true);
        pushQuadTriangle(QA, QC, QD, Primitive, /*IsLine=*/true);
      }
      return ArcEnd;
    };

    for (std::array<uint32_t, 3> Tri : AbsTriIndices) {
      std::optional<PrimitiveState> Primitive = resolvePrimitiveState(Tri[0]);
      if (!Primitive) {
        continue;
      }
      // (Roadmap H106) A mesh entry's own authored `gl_CullPrimitiveEXT`:
      // a whole-primitive discard, tested before any of the other tests
      // below run (a culled primitive has no fragments to clip/rasterize
      // regardless).
      if (Primitive->Culled)
        continue;
      std::array<RasterVertex, 3> V = {vertexAt(Tri[0]), vertexAt(Tri[1]),
                                       vertexAt(Tri[2])};
      // (roadmap H7h) `gl_CullDistance`: a whole-primitive discard, tested
      // before clipping even runs (a primitive already culled here has no
      // fragments to clip toward regardless).
      if (isCulledByCullDistance(V, CullDistanceCount))
        continue;
      // (W4 slice 2) Seed `SV_Barycentrics` with unit vectors in assembly
      // order, and keep the unclipped vertices' raw varyings for
      // `GetAttributeAtVertex`.
      if (BarycentricsOffset)
        for (unsigned K = 0; K != 3; ++K)
          for (unsigned C = 0; C != BarycentricsCount; ++C) {
            float One = C == K ? 1.0f : 0.0f;
            memcpy(&V[K].Varyings[*BarycentricsOffset + C], &One, 4);
          }
      auto OrigBits = std::make_unique<SmallVector<uint32_t, 8>>();
      for (unsigned K = 0; K != 3; ++K)
        OrigBits->append(V[K].Varyings.begin(), V[K].Varyings.end());
      std::array<const uint32_t *, 3> OrigVaryings;
      for (unsigned K = 0; K != 3; ++K)
        OrigVaryings[K] = OrigBits->data() + K * V[0].Varyings.size();
      TriVaryingStore.push_back(std::move(OrigBits));
      std::vector<RasterVertex> Clipped = clipTriangle(
          V, Varyings, !Pipeline.getRasterState().depthClipEnabled(),
          ClipDistanceCount);
      // (roadmap H9) `CLIPPING_PRIMITIVES`: the clip stage's own fan
      // triangulation of `Clipped`'s polygon (`Clipped.size() - 2`
      // triangles for an `N`-vertex polygon, 0 if fully clipped away) --
      // counted here, before the backface-cull test below, since culling
      // is Vulkan's own separate downstream stage.
      if (Draw.Stats && Clipped.size() >= 3 &&
          CountsAsClipped({&V[0], &V[1], &V[2]}))
        Draw.Stats->ClippingPrimitives += Clipped.size() - 2;
      // (W4 slice 8) Stock WARP derives the inner-coverage test from the
      // unclipped triangle's snapped vertices and applies it to every piece
      // of the clipped fan; it has no screen position for a vertex behind
      // the eye, where each piece keeps its own test.
      bool WholeInnerValid = false, WholeInner = false;
      std::array<float, 6> WholeInnerPlanes{};
      if (D3DRaster && Pipeline.getDirect3DConservative() &&
          Pipeline.getRasterState().Polygon == PolygonMode::Fill &&
          Clipped.size() >= 3 && V[0].Clip[3] > 0.0f && V[1].Clip[3] > 0.0f &&
          V[2].Clip[3] > 0.0f) {
        std::array<int32_t, 3> WholeX, WholeY;
        for (unsigned K = 0; K != 3; ++K) {
          std::array<float, 2> S;
          float W, D;
          projectVertex(V[K], *Primitive->Viewport, S, W, D);
          WholeX[K] = int32_t(std::nearbyint(S[0] * 256.0f));
          WholeY[K] = int32_t(std::nearbyint(S[1] * 256.0f));
        }
        WholeInnerValid = true;
        WholeInner = conservativeDeterminant(WholeX, WholeY) != 0 &&
                     conservativeInner(WholeX, WholeY, WholeInnerPlanes);
      }
      for (size_t I = 1; I + 1 < Clipped.size(); ++I) {
        std::array<const RasterVertex *, 3> Poly = {&Clipped[0], &Clipped[I],
                                                    &Clipped[I + 1]};
        std::array<std::array<float, 2>, 3> Screen;
        std::array<float, 3> InvW, Depth;
        for (unsigned K = 0; K != 3; ++K)
          projectVertex(*Poly[K], *Primitive->Viewport, Screen[K], InvW[K],
                        Depth[K]);

        // `SArea` uses the same directed-edge formula (`edgeFn`) the
        // rasterizer's own coverage test does below, so that after the
        // positive-orientation normalization a covered point's edge
        // values are guaranteed non-negative. (Roadmap L24) Per the
        // Vulkan spec's own front-facing formula ("Basic Polygon
        // Rasterization": `a = -1/2 * sum(xf[i]*yf[i+1] -
        // xf[i+1]*yf[i])`, evaluated directly on framebuffer/window
        // coordinates, i.e. exactly `Screen` here), a triangle is
        // front-facing under `FrontFace::CounterClockwise` exactly when
        // `a > 0`; expanding that sum shows `sign(a) == sign(SArea)`
        // (both are the same directed-edge cross product up to a
        // positive constant factor), so `IsCCW` is `SArea`'s own raw
        // sign, with *no* additional negation or viewport-relative
        // correction -- confirmed against a real `dEQP-VK.rasterization.
        // culling.*` CTS re-run (42/43 Pass, matching this project's
        // pre-L24 baseline exactly) as well as this project's own
        // `GraphicsSystemValues.test` (`SV_IsFrontFace`, rendered through
        // a *negative*-`Height` viewport, see `offload-test-suite`'s own
        // `VulkanRenderEncoder::setViewport`) and `gs_selective_output.
        // test`/`QuadDomainTessellation.test` (positive-`Height`
        // viewports). `CullsBackFacingTrianglesWhenConfigured`'s own
        // expectation (see its updated comment) was the one thing that
        // needed correcting to match, not this formula: it had been
        // hand-derived against the *old*, buggy `projectVertex` Y
        // formula this same roadmap row's fix replaces.
        float SArea = edgeFn(Screen[0], Screen[1], Screen[2]);
        // (W4 slice 3) Direct3D conservative rasterization works on the
        // 16.8 snapped vertices and, like stock WARP, keeps a degenerate
        // triangle, which faces backward.
        const bool Conservative =
            D3DRaster && Pipeline.getDirect3DConservative() &&
            Pipeline.getRasterState().Polygon == PolygonMode::Fill;
        std::array<int32_t, 3> FixedX{}, FixedY{};
        int64_t FixedDet = 0;
        if (Conservative) {
          for (unsigned K = 0; K != 3; ++K) {
            FixedX[K] = int32_t(std::nearbyint(Screen[K][0] * 256.0f));
            FixedY[K] = int32_t(std::nearbyint(Screen[K][1] * 256.0f));
          }
          FixedDet = conservativeDeterminant(FixedX, FixedY);
        } else if (SArea == 0.0f) {
          continue;
        }
        bool IsCCW = Conservative ? FixedDet < 0 : SArea > 0.0f;
        bool FrontFacing = (Pipeline.getRasterState().Front ==
                            FrontFace::CounterClockwise) == IsCCW;
        if (Conservative && FixedDet == 0)
          FrontFacing = false;
        CullMode Cull = Pipeline.getRasterState().Cull;
        if (Cull == CullMode::FrontAndBack ||
            (Cull == CullMode::Front && FrontFacing) ||
            (Cull == CullMode::Back && !FrontFacing))
          continue;

        // (roadmap H7d, L331) `depthBiasEnable`: applies uniformly to a
        // `PolygonMode::Fill`/`Line`/`Point` triangle alike (confirmed via
        // real CTS test data, `vktDrawDepthBiasTests.cpp`'s
        // `depth_bias_triangle_list_{fill,line,point}` cases). `Point`/
        // `Line` (below) consume `Depth[K]` directly, with no further
        // interpolation of their own beyond what `emitPointQuad`/
        // `emitLineSegment` already do internally, so baking the bias
        // into a *copy* of `Depth` for them is exact (a single float
        // addition, no compounding rounding). `Fill`, in contrast,
        // bary-interpolates `Tri.Depth[0..2]` per-fragment (see the quad
        // loop below) -- baking the same bias into *that* array before
        // interpolation would add it three times over (once per vertex)
        // through three independently-rounded multiplications and a sum,
        // which is only mathematically equivalent to "bias the whole
        // interpolated surface once" in exact arithmetic, not float32: a
        // real CTS failure (`dEQP-VK.rasterization.depth_bias.
        // d24_unorm_constant_one_greater`) showed the compounded rounding
        // silently swallowing a `depthBiasConstantFactor == 1.0` bias
        // entirely for some fragments. Deferring `Fill`'s bias to a
        // single post-interpolation addition (`ST.DepthBiasOffset`,
        // applied once to the already-interpolated scalar depth) avoids
        // that compounding and fixed the failure.
        float FragmentBias = 0.0f;
        if (Pipeline.getRasterState().DepthBiasEnable) {
          const RasterState &Bias = Pipeline.getRasterState();
          // `maxSlope` reuses the same directed-edge-function shape as
          // `SArea`/`edgeFn` above, just with depth deltas standing in
          // for one of the two position deltas -- `abs()` makes it
          // sign-independent, so it needs no pre-/post-swap adjustment.
          float Dx1 = Screen[1][0] - Screen[0][0];
          float Dy1 = Screen[1][1] - Screen[0][1];
          float Dx2 = Screen[2][0] - Screen[0][0];
          float Dy2 = Screen[2][1] - Screen[0][1];
          float Dz1 = Depth[1] - Depth[0];
          float Dz2 = Depth[2] - Depth[0];
          float MaxSlope = 0.0f;
          if (SArea != 0.0f) {
            float DzDx = (Dz1 * Dy2 - Dz2 * Dy1) / SArea;
            float DzDy = (Dx1 * Dz2 - Dx2 * Dz1) / SArea;
            MaxSlope = std::max(std::fabs(DzDx), std::fabs(DzDy));
          }
          float MaxZ = std::max({Depth[0], Depth[1], Depth[2]});
          float R = depthBiasR(Draw.DepthStencil.Depth.Format, MaxZ);
          FragmentBias = Bias.DepthBiasConstantFactor * R +
                        Bias.DepthBiasSlopeFactor * MaxSlope;
          if (Bias.DepthBiasClamp > 0.0f)
            FragmentBias = std::min(FragmentBias, Bias.DepthBiasClamp);
          else if (Bias.DepthBiasClamp < 0.0f)
            FragmentBias = std::max(FragmentBias, Bias.DepthBiasClamp);
        }

        // (roadmap H7c) `fillModeNonSolid`: a surviving (post-cull)
        // triangle whose pipeline requests `PolygonMode::Line`/`Point`
        // rasterizes its own three edges/vertices instead of its filled
        // interior, reusing exactly the same quad-expansion machinery a
        // real line/point-topology primitive already uses below --
        // `emitLineSegment`'s `ArcAccum` starts fresh (0) at each edge,
        // since a polygon's own edges have no Vulkan-defined "connected
        // strip" stipple continuity to preserve, unlike a real
        // `LineStrip`'s segments.
        PolygonMode Polygon = Pipeline.getRasterState().Polygon;
        PrimitiveState Faced = *Primitive;
        Faced.FrontFacing = FrontFacing;
        if (Polygon == PolygonMode::Point) {
          for (unsigned K = 0; K != 3; ++K)
            emitPointQuad(Screen[K], InvW[K], Depth[K] + FragmentBias, *Poly[K],
                          Faced);
          continue;
        }
        if (Polygon == PolygonMode::Line) {
          for (unsigned K = 0; K != 3; ++K) {
            unsigned N = (K + 1) % 3;
            emitLineSegment(Screen[K], InvW[K], Depth[K] + FragmentBias,
                            *Poly[K], Screen[N], InvW[N],
                            Depth[N] + FragmentBias, *Poly[N], Faced,
                            /*ArcAccum=*/0.0f);
          }
          continue;
        }

        ScreenTriangle ST;
        if (Conservative) {
          ST.Conservative = true;
          ST.ConstantAttributes = FixedDet == 0 || SArea == 0.0f;
          const ViewportState &VP = *Primitive->Viewport;
          ConservativeClip Clip{
              std::max<int32_t>(
                  std::max<int32_t>(0, Primitive->Scissor->X),
                  int32_t(std::floor(std::min(VP.X, VP.X + VP.Width)))),
              std::max<int32_t>(
                  std::max<int32_t>(0, Primitive->Scissor->Y),
                  int32_t(std::floor(std::min(VP.Y, VP.Y + VP.Height)))),
              std::min<int32_t>(
                  std::min<int32_t>(
                      ExtentWidth,
                      Primitive->Scissor->X +
                          static_cast<int32_t>(Primitive->Scissor->Width)),
                  int32_t(std::ceil(std::max(VP.X, VP.X + VP.Width)))),
              std::min<int32_t>(
                  std::min<int32_t>(
                      ExtentHeight,
                      Primitive->Scissor->Y +
                          static_cast<int32_t>(Primitive->Scissor->Height)),
                  int32_t(std::ceil(std::max(VP.Y, VP.Y + VP.Height))))};
          // A pixel is covered when any sample's conservative triangle
          // covers it.
          std::map<int32_t, std::array<int32_t, 2>> Rows;
          for (uint32_t S = 0; S != RasterSampleCount; ++S) {
            const auto &Pos = SampleGrid[0][S];
            int32_t OffsetX = int32_t(std::nearbyint((Pos[0] - 0.5f) * 256));
            int32_t OffsetY = int32_t(std::nearbyint((Pos[1] - 0.5f) * 256));
            ConservativeCoverage One = conservativeSampleCoverage(
                FixedX, FixedY, Clip, RasterSampleCount > 1, OffsetX, OffsetY);
            for (size_t R = 0; R != One.Rows.size(); ++R) {
              auto Span = One.Rows[R];
              if (Span[0] >= Span[1])
                continue;
              auto [It, New] = Rows.try_emplace(One.Top + int32_t(R), Span);
              if (!New)
                It->second = {std::min(It->second[0], Span[0]),
                              std::max(It->second[1], Span[1])};
            }
          }
          ConservativeClip Band = conservativeTileBand(
              FixedX, FixedY, int32_t(ExtentWidth), int32_t(ExtentHeight));
          ConservativeClip &B = ST.CoverBounds;
          B = {INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN};
          bool Any = false;
          for (auto &[Row, Span] : Rows) {
            if (Row < Band.Top || Row >= Band.Bottom)
              continue;
            int32_t L = std::max(Span[0], Band.Left);
            int32_t R = std::min(Span[1], Band.Right);
            if (L >= R)
              continue;
            if (!Any)
              ST.Cover.Top = Row;
            while (ST.Cover.Top + int32_t(ST.Cover.Rows.size()) < Row)
              ST.Cover.Rows.push_back({0, 0});
            ST.Cover.Rows.push_back({L, R});
            B = {std::min(B.Left, L), std::min(B.Top, Row),
                 std::max(B.Right, R), std::max(B.Bottom, Row + 1)};
            Any = true;
          }
          if (!Any)
            continue;
          if (WholeInnerValid) {
            ST.HasInner = WholeInner;
            ST.InnerPlanes = WholeInnerPlanes;
          } else {
            ST.HasInner = FixedDet != 0 &&
                          conservativeInner(FixedX, FixedY, ST.InnerPlanes);
          }
        }

        if (SArea < 0.0f) {
          std::swap(Screen[1], Screen[2]);
          std::swap(InvW[1], InvW[2]);
          std::swap(Depth[1], Depth[2]);
          std::swap(Poly[1], Poly[2]);
        }

        auto VaryingBits = std::make_unique<SmallVector<uint32_t, 8>>();
        for (unsigned K = 0; K != 3; ++K)
          VaryingBits->append(Poly[K]->Varyings.begin(),
                              Poly[K]->Varyings.end());

        ST.Pos = Screen;
        ST.InvW = InvW;
        ST.Depth = Depth;
        ST.DepthClampLo = std::min(Primitive->Viewport->MinDepth,
                                   Primitive->Viewport->MaxDepth);
        ST.DepthClampHi = std::max(Primitive->Viewport->MinDepth,
                                   Primitive->Viewport->MaxDepth);
        ST.DepthBiasOffset = FragmentBias;
        size_t Stride = Poly[0]->Varyings.size();
        for (unsigned K = 0; K != 3; ++K)
          ST.Varyings[K] = VaryingBits->data() + K * Stride;
        ST.OrigVaryings = OrigVaryings;
        ST.FrontFacing = FrontFacing;
        ST.PrimitiveID = Primitive->PrimitiveID;
        ST.TargetLayer = Primitive->TargetLayer;
        ST.ShaderLayer = Primitive->ShaderLayer;
        ST.ViewportIndex = Primitive->ViewportIndex;
        ST.ScissorMinX = std::max<int32_t>(0, Primitive->Scissor->X);
        ST.ScissorMinY = std::max<int32_t>(0, Primitive->Scissor->Y);
        ST.ScissorMaxX = std::min<int32_t>(
            ExtentWidth, Primitive->Scissor->X +
                             static_cast<int32_t>(Primitive->Scissor->Width));
        ST.ScissorMaxY = std::min<int32_t>(
            ExtentHeight, Primitive->Scissor->Y +
                              static_cast<int32_t>(Primitive->Scissor->Height));
        ScreenTris.push_back(ST);
        TriVaryingStore.push_back(std::move(VaryingBits));
      }
    }

    if (RasterClass == RasterPrimitiveClass::Point) {
      uint32_t PointCount = AbsPointIndices.empty()
                                ? RasterOutRef.InvocationCount
                                : static_cast<uint32_t>(AbsPointIndices.size());
      for (uint32_t J = 0; J != PointCount; ++J) {
        uint32_t VertexIdx = AbsPointIndices.empty() ? J : AbsPointIndices[J];
        std::optional<PrimitiveState> Primitive =
            resolvePrimitiveState(VertexIdx);
        if (!Primitive)
          continue;
        // (Roadmap H106) See the identical triangle-path check above.
        if (Primitive->Culled)
          continue;
        RasterVertex V = vertexAt(VertexIdx);
        if (V.Clip[3] <= ClipEpsilon)
          continue;
        // (roadmap H7k) Per the Vulkan spec, a point primitive outside
        // the near/far Z range is discarded outright when depth clamp
        // is disabled (a point cannot be partially clipped like a
        // triangle or line -- see `pointPassesDepthClip`'s own comment).
        if (!pointPassesDepthClip(
                V, !Pipeline.getRasterState().depthClipEnabled()))
          continue;
        if (Draw.Stats && CountsAsClipped({&V}))
          ++Draw.Stats->ClippingPrimitives;
        std::array<float, 2> P;
        float InvW, Depth;
        projectVertex(V, *Primitive->Viewport, P, InvW, Depth);
        emitPointQuad(P, InvW, Depth, V, *Primitive);
      }
    } else if (RasterClass == RasterPrimitiveClass::Line) {
      // (roadmap F5) The stipple pattern's arc-length parameter keeps
      // accumulating across a `LineStrip`'s consecutive segments
      // (Vulkan's "continuously stippled" rule for connected strips);
      // a `LineList`'s independent segments -- and a strip's own
      // restart boundary, which also breaks segment contiguity --
      // instead each restart at 0. `AbsLineIndices` preserves assembly
      // order (and biases each instance's segments by its own base
      // invocation), so "the next segment's first vertex is the previous
      // segment's second" is exactly the contiguity test needed, with no
      // separate restart or instance-boundary bookkeeping here.
      float ArcAccum = 0.0f;
      std::optional<uint32_t> PrevEnd;
      for (std::array<uint32_t, 2> Ln : AbsLineIndices) {
        std::optional<PrimitiveState> Primitive = resolvePrimitiveState(Ln[0]);
        if (!Primitive)
          continue;
        // (Roadmap H106) See the identical triangle-path check above.
        if (Primitive->Culled)
          continue;
        if (!PrevEnd || *PrevEnd != Ln[0])
          ArcAccum = 0.0f;
        PrevEnd = Ln[1];
        RasterVertex V0 = vertexAt(Ln[0]);
        RasterVertex V1 = vertexAt(Ln[1]);
        if (V0.Clip[3] <= ClipEpsilon || V1.Clip[3] <= ClipEpsilon)
          continue;
        // (roadmap H7k) Per the Vulkan spec, a line segment straddling
        // the near/far plane is clipped to its own valid sub-segment
        // when depth clamp is disabled (unlike a point, a line is not
        // all-or-nothing -- see `clipLineDepthRange`'s own comment).
        std::optional<std::array<RasterVertex, 2>> ClippedLine =
            clipLineDepthRange(V0, V1, Varyings,
                               !Pipeline.getRasterState().depthClipEnabled());
        if (!ClippedLine)
          continue;
        if (Draw.Stats && CountsAsClipped({&V0, &V1}))
          ++Draw.Stats->ClippingPrimitives;
        V0 = (*ClippedLine)[0];
        V1 = (*ClippedLine)[1];
        std::array<float, 2> P0, P1;
        float InvW0, Depth0, InvW1, Depth1;
        projectVertex(V0, *Primitive->Viewport, P0, InvW0, Depth0);
        projectVertex(V1, *Primitive->Viewport, P1, InvW1, Depth1);
        ArcAccum = emitLineSegment(P0, InvW0, Depth0, V0, P1, InvW1, Depth1, V1,
                                   *Primitive, ArcAccum);
      }
    }

    // --- Bin primitives into tiles. ---
    int32_t MinX = 0, MinY = 0;
    int32_t MaxX = static_cast<int32_t>(ExtentWidth);
    int32_t MaxY = static_cast<int32_t>(ExtentHeight);
    if (MinX >= MaxX || MinY >= MaxY)
      return Error::success();
    int32_t TilesX = (MaxX - MinX + TileSize - 1) / TileSize;
    int32_t TilesY = (MaxY - MinY + TileSize - 1) / TileSize;
    std::vector<std::vector<uint32_t>> Bins((size_t)std::max(TilesX, 0) *
                                            std::max(TilesY, 0));

    auto tileIndex = [&](int32_t TX, int32_t TY) {
      return (size_t)TY * TilesX + TX;
    };

    for (uint32_t I = 0; I != ScreenTris.size(); ++I) {
      const ScreenTriangle &Tri = ScreenTris[I];
      if (Tri.ScissorMinX >= Tri.ScissorMaxX ||
          Tri.ScissorMinY >= Tri.ScissorMaxY)
        continue;
      float BBMinXf = std::min({Tri.Pos[0][0], Tri.Pos[1][0], Tri.Pos[2][0]});
      float BBMaxXf = std::max({Tri.Pos[0][0], Tri.Pos[1][0], Tri.Pos[2][0]});
      float BBMinYf = std::min({Tri.Pos[0][1], Tri.Pos[1][1], Tri.Pos[2][1]});
      float BBMaxYf = std::max({Tri.Pos[0][1], Tri.Pos[1][1], Tri.Pos[2][1]});
      int32_t BBMinX =
          std::max(Tri.ScissorMinX, static_cast<int32_t>(std::floor(BBMinXf)));
      int32_t BBMaxX =
          std::min(Tri.ScissorMaxX, static_cast<int32_t>(std::ceil(BBMaxXf)));
      int32_t BBMinY =
          std::max(Tri.ScissorMinY, static_cast<int32_t>(std::floor(BBMinYf)));
      int32_t BBMaxY =
          std::min(Tri.ScissorMaxY, static_cast<int32_t>(std::ceil(BBMaxYf)));
      if (Tri.Conservative) {
        BBMinX = std::max(MinX, Tri.CoverBounds.Left);
        BBMaxX = std::min(MaxX, Tri.CoverBounds.Right);
        BBMinY = std::max(MinY, Tri.CoverBounds.Top);
        BBMaxY = std::min(MaxY, Tri.CoverBounds.Bottom);
      }
      if (BBMinX >= BBMaxX || BBMinY >= BBMaxY)
        continue;
      int32_t TX0 = (BBMinX - MinX) / TileSize;
      int32_t TX1 = (BBMaxX - 1 - MinX) / TileSize;
      int32_t TY0 = (BBMinY - MinY) / TileSize;
      int32_t TY1 = (BBMaxY - 1 - MinY) / TileSize;
      for (int32_t TY = TY0; TY <= TY1; ++TY)
        for (int32_t TX = TX0; TX <= TX1; ++TX)
          Bins[tileIndex(TX, TY)].push_back(I);
    }

    // --- Per tile: generate covered 2x2 quads, interpolate, run fragments,
    // and perform output merge (painter's-order for a color/depth/stencil
    // value one tile writes more than once; across tiles, "Tiling and
    // scheduling" in feme/docs/FeMeGraphicsDesign.md's "each tile task
    // owns disjoint attachment regions" means processing order across
    // tiles cannot change the result, which is what makes the parallel
    // dispatch below (roadmap R33, "deterministic parallel tiled
    // schedules") safe). ---
    // Whether fragments shade per sample; see the pass loop in processTile.
    bool PerSampleShading =
        Pipeline.getSampleShadingEnable() ||
        findElement(FSSig, SignatureDirection::Input,
                    SignatureSystemValue::SampleIndex) ||
        (!D3DMultisample &&
         findElement(FSSig, SignatureDirection::Input,
                     SignatureSystemValue::SamplePosition)) ||
        llvm::any_of(FSSig.Elements, [](const SignatureElement &Elt) {
          return Elt.Direction == SignatureDirection::Input &&
                 (Elt.Interpolation ==
                      SignatureInterpolationMode::PerspectiveSample ||
                  Elt.Interpolation ==
                      SignatureInterpolationMode::NoPerspectiveSample);
        });
    // Direct3D 12 variable-rate shading (tier 1, `RSSetShadingRate`): like
    // stock WARP, a triangle draw at a per-draw rate other than 1x1 shades
    // one invocation per coarse pixel, at its center, and replicates the
    // result to the coarse pixel's covered samples. The rate is clamped so a
    // coarse pixel spans at most 16 samples. Points and lines shade at full
    // rate.
    const bool CoarseDraw = D3DRaster && Draw.D3DShadingRate != 0 &&
                            RasterClass == RasterPrimitiveClass::Triangle &&
                            !ForcedSampleCount && !PerSampleShading;
    int32_t CoarseW = 1, CoarseH = 1;
    if (CoarseDraw) {
      uint32_t MaxLogX = RasterSampleCount == 1   ? 2
                         : RasterSampleCount <= 4 ? 1
                                                  : 0;
      uint32_t MaxLogY = RasterSampleCount <= 2   ? 2
                         : RasterSampleCount == 4 ? 1
                                                  : 0;
      CoarseW = 1 << std::min(Draw.D3DShadingRate >> 2 & 3, MaxLogX);
      CoarseH = 1 << std::min(Draw.D3DShadingRate & 3, MaxLogY);
    }
    // Stock's coarse depth path passes every sample whatever the comparison
    // and stores 0, except that an SV_Depth shader under an ALWAYS test
    // stores its depth. (W4 slice 8) With the stencil test enabled it also
    // passes every sample and stores a stencil of 0, whatever the ops and
    // masks.
    DepthState CoarseDepth = PipelineDepth;
    CoarseDepth.Compare = CompareOp::Always;
    StencilState CoarseStencil = PipelineStencil;
    for (StencilFaceState *Face : {&CoarseStencil.Front, &CoarseStencil.Back})
      *Face = {CompareOp::Always,
               StencilOp::Zero,
               StencilOp::Zero,
               StencilOp::Zero,
               0xFF,
               0xFF,
               Face->Reference};
    const bool CoarseShaderDepth =
        FSDepthOut && PipelineDepth.Compare == CompareOp::Always;

    // Tiles may run concurrently, so each accumulates its query counters
    // and publishes them once, on every exit path.
    std::mutex CounterMutex;
    auto processTile = [&](int32_t TX, int32_t TY) -> Error {
      ArrayRef<uint32_t> Bin = Bins[tileIndex(TX, TY)];
      if (Bin.empty())
        return Error::success();
      uint64_t TileShaderInvocations = 0, TilePassedSamples = 0;
      scope_exit PublishCounters([&] {
        if (!TileShaderInvocations && !TilePassedSamples)
          return;
        std::lock_guard<std::mutex> Lock(CounterMutex);
        if (Draw.Stats)
          Draw.Stats->FragmentShaderInvocations += TileShaderInvocations;
        if (Draw.PassedSampleCounter)
          *Draw.PassedSampleCounter += TilePassedSamples;
      });
      int32_t TileMinX = MinX + TX * TileSize;
      int32_t TileMinY = MinY + TY * TileSize;
      int32_t TileMaxX = std::min(MaxX, TileMinX + TileSize);
      int32_t TileMaxY = std::min(MaxY, TileMinY + TileSize);

      struct PendingQuad {
        uint32_t Coverage = 0; // per-lane bit: any sample covered
        std::array<uint32_t, 4> SampleMask{}; // per-lane sample bitmask
        // Per-lane coverage at the rasterizer's sample count; differs from
        // SampleMask only under ForcedSampleCount, which collapses the
        // output-merger mask onto the targets' samples.
        std::array<uint32_t, 4> RasterMask{};
        std::array<int32_t, 4> PixelX;
        std::array<int32_t, 4> PixelY;
        uint32_t TriIdx = 0;
        uint32_t TargetLayer = 0;
        std::array<float, 4> Bary0, Bary1, Bary2;
        // (roadmap F5) Each lane's `RectangularSmooth` antialiasing
        // coverage (`1.0` for every non-line/non-smooth triangle,
        // computed from `ScreenTriangle::EdgeDistance` otherwise): an
        // extra alpha multiplier applied only when writing a line
        // primitive's color in `RectangularSmooth` mode (see the merge
        // loop below).
        std::array<float, 4> LineCoverage{1.0f, 1.0f, 1.0f, 1.0f};
        // Whether each lane is a CoarseW x CoarseH coarse pixel whose
        // origin is PixelX/PixelY; FineMask then holds bit
        // `(FineY * CoarseW + FineX) * RasterSampleCount + Sample` for each
        // covered sample, and SampleMask the union over its fine pixels.
        bool Coarse = false;
        std::array<uint32_t, 4> FineMask{};
      };
      std::vector<PendingQuad> Quads;
      std::vector<cpu::FemeFragmentInvocation> QuadInvocations;
      const RasterState &Raster = Pipeline.getRasterState();
      // Direct3D interpolates depth at each sample of a multisampled
      // target; otherwise every sample tests the pixel-center depth.
      const bool PerSampleDepth = D3DMultisample && SampleCount > 1;
      auto sampleDepth = [&](const ScreenTriangle &Tri, int32_t PX, int32_t PY,
                             uint32_t S) {
        if (Tri.Depth[0] == Tri.Depth[1] && Tri.Depth[1] == Tri.Depth[2])
          return std::clamp(Tri.Depth[0] + Tri.DepthBiasOffset,
                            Tri.DepthClampLo, Tri.DepthClampHi);
        const std::array<float, 2> &Offset = samplePosition(S, PX, PY);
        std::array<float, 2> P{PX + Offset[0], PY + Offset[1]};
        float Area = edgeFn(Tri.Pos[0], Tri.Pos[1], Tri.Pos[2]);
        float B0 = edgeFn(Tri.Pos[1], Tri.Pos[2], P) / Area;
        float B1 = edgeFn(Tri.Pos[2], Tri.Pos[0], P) / Area;
        float B2 = edgeFn(Tri.Pos[0], Tri.Pos[1], P) / Area;
        if (Tri.ConstantAttributes) {
          B0 = 1.0f;
          B1 = B2 = 0.0f;
        }
        float Depth = B0 * Tri.Depth[0] + B1 * Tri.Depth[1] +
                      B2 * Tri.Depth[2] + Tri.DepthBiasOffset;
        return std::clamp(Depth, Tri.DepthClampLo, Tri.DepthClampHi);
      };

      for (uint32_t TriIdx : Bin) {
        const ScreenTriangle &Tri = ScreenTris[TriIdx];
        AttachmentView DepthAttachment =
            sliceAttachmentLayer(Draw.DepthStencil.Depth, Tri.TargetLayer);
        AttachmentView StencilAttachment =
            sliceAttachmentLayer(Draw.DepthStencil.Stencil, Tri.TargetLayer);
        float BBMinXf = std::min({Tri.Pos[0][0], Tri.Pos[1][0], Tri.Pos[2][0]});
        float BBMaxXf = std::max({Tri.Pos[0][0], Tri.Pos[1][0], Tri.Pos[2][0]});
        float BBMinYf = std::min({Tri.Pos[0][1], Tri.Pos[1][1], Tri.Pos[2][1]});
        float BBMaxYf = std::max({Tri.Pos[0][1], Tri.Pos[1][1], Tri.Pos[2][1]});
        int32_t QMinX = std::max(std::max(TileMinX, Tri.ScissorMinX),
                                 static_cast<int32_t>(std::floor(BBMinXf)));
        int32_t QMaxX = std::min(std::min(TileMaxX, Tri.ScissorMaxX),
                                 static_cast<int32_t>(std::ceil(BBMaxXf)));
        int32_t QMinY = std::max(std::max(TileMinY, Tri.ScissorMinY),
                                 static_cast<int32_t>(std::floor(BBMinYf)));
        int32_t QMaxY = std::min(std::min(TileMaxY, Tri.ScissorMaxY),
                                 static_cast<int32_t>(std::ceil(BBMaxYf)));
        if (Tri.Conservative) {
          QMinX = std::max(TileMinX, Tri.CoverBounds.Left);
          QMaxX = std::min(TileMaxX, Tri.CoverBounds.Right);
          QMinY = std::max(TileMinY, Tri.CoverBounds.Top);
          QMaxY = std::min(TileMaxY, Tri.CoverBounds.Bottom);
        }
        if (QMinX >= QMaxX || QMinY >= QMaxY)
          continue;
        // Align the 2x2 quad grid globally so adjacent tiles/primitives
        // share quad boundaries. A coarse quad is 2x2 coarse pixels; tiles
        // are a multiple of the largest one.
        const bool TriCoarse = CoarseDraw && !Tri.IsLine;
        const int32_t LaneW = TriCoarse ? CoarseW : 1;
        const int32_t LaneH = TriCoarse ? CoarseH : 1;
        int32_t QStartX = QMinX - QMinX % (2 * LaneW);
        int32_t QStartY = QMinY - QMinY % (2 * LaneH);

        float Area = edgeFn(Tri.Pos[0], Tri.Pos[1], Tri.Pos[2]);
        // (roadmap F5) Whether a covered sample of this triangle also
        // needs to pass the stipple pattern test: only a line
        // primitive's synthetic triangle carries a meaningful
        // `ArcLength`, and only when the pipeline actually stipples.
        bool NeedsStippleTest = Tri.IsLine && Raster.StippledLineEnable;
        // (roadmap L406) The stipple test's own barycentric weights
        // must divide a fixed-point `E0`/`E1`/`E2` (below) by a
        // denominator in that *same* fixed-point scale, not the plain
        // float `Area` above: `fixedPointEdgeFn`'s quantized coordinates
        // make every one of its results `(1 << Bits)^2` times larger
        // than the equivalent unquantized `edgeFn` value, so dividing by
        // `Area` directly silently returned weights off by that same
        // `(1 << Bits)^2` factor -- harmless for the coverage test
        // itself (a sign-only comparison against zero, scale-invariant),
        // but not for the stipple test, which needs this quotient's
        // actual magnitude to recover a meaningful interpolated
        // `ArcLength`.
        int64_t FixedArea = NeedsStippleTest
                                 ? fixedPointEdgeFn(Tri.Pos[0], Tri.Pos[1],
                                                     Tri.Pos[2],
                                                     LineSubPixelPrecisionBits)
                                 : 0;
        // (roadmap L418(a)) Precomputed once per triangle, not per
        // lane/sample below: gdb-sampled profiling of a large MSAA
        // `Draw` (see `L418(a)`'s own roadmap entry) found this per-
        // sample coverage test's repeated `fixedPointEdgeFn` calls --
        // each re-quantizing both of an edge's own endpoints on every
        // lane and every sample, even though those endpoints never
        // change for the life of this triangle -- to be its dominant
        // cost. See `FixedPointEdge`'s own comment for why this is
        // bit-for-bit identical to the old per-call quantization.
        FixedPointEdge Edge0 = makeFixedPointEdge(Tri.Pos[1], Tri.Pos[2],
                                                  LineSubPixelPrecisionBits);
        FixedPointEdge Edge1 = makeFixedPointEdge(Tri.Pos[2], Tri.Pos[0],
                                                  LineSubPixelPrecisionBits);
        FixedPointEdge Edge2 = makeFixedPointEdge(Tri.Pos[0], Tri.Pos[1],
                                                  LineSubPixelPrecisionBits);
        // Stock WARP's single-sample polygon rasterizer walks each pixel
        // row of a primitive as a [left, right) span and marks the quads
        // from left / 2 to (right - 1) / 2 for its pixel-shader invocation
        // count. A row whose span is exactly empty at an odd left pixel
        // therefore still marks that pixel's quad, though nothing in it is
        // covered. Returns whether quad (QX, QY) is marked that way.
        auto countsEmptySpanQuad = [&](int32_t QX, int32_t QY) {
          if (!D3DRaster || Tri.Conservative || Tri.IsLine || TriCoarse ||
              RasterSampleCount != 1)
            return false;
          const int32_t Left = QX + 1;
          if (Left < Tri.ScissorMinX || Left >= Tri.ScissorMaxX)
            return false;
          const FixedPointEdge *Edges[3] = {&Edge0, &Edge1, &Edge2};
          const std::array<float, 2> *Ends[3][2] = {{&Tri.Pos[1], &Tri.Pos[2]},
                                                    {&Tri.Pos[2], &Tri.Pos[0]},
                                                    {&Tri.Pos[0], &Tri.Pos[1]}};
          int64_t Px[2] = {
              toSubpixelCoord(QX + 0.5f, LineSubPixelPrecisionBits),
              toSubpixelCoord(Left + 0.5f, LineSubPixelPrecisionBits)};
          for (int32_t PY = QY; PY != QY + 2; ++PY) {
            float CenterY = PY + 0.5f;
            if (CenterY < BBMinYf || CenterY >= BBMaxYf ||
                PY < Tri.ScissorMinY || PY >= Tri.ScissorMaxY)
              continue;
            int64_t Py = toSubpixelCoord(CenterY, LineSubPixelPrecisionBits);
            // The span starts at Left when a left-facing edge excludes QX
            // and ends there when a right-facing edge excludes Left.
            bool Valid = true, StartsAtLeft = false, EndsAtLeft = false;
            for (unsigned E = 0; E != 3 && Valid; ++E) {
              int64_t Value[2] = {evaluateFixedPointEdge(*Edges[E], Px[0], Py),
                                  evaluateFixedPointEdge(*Edges[E], Px[1], Py)};
              bool TopLeft = isTopLeftEdge(*Ends[E][0], *Ends[E][1]);
              bool In[2] = {Value[0] > 0 || (Value[0] == 0 && TopLeft),
                            Value[1] > 0 || (Value[1] == 0 && TopLeft)};
              if (Value[1] > Value[0]) {
                Valid = In[1];
                StartsAtLeft |= !In[0];
              } else if (Value[1] < Value[0]) {
                Valid = In[0];
                EndsAtLeft |= !In[1];
              } else {
                Valid = In[0];
              }
            }
            if (Valid && StartsAtLeft && EndsAtLeft)
              return true;
          }
          return false;
        };
        for (int32_t QY = QStartY; QY < QMaxY; QY += 2 * LaneH) {
          for (int32_t QX = QStartX; QX < QMaxX; QX += 2 * LaneW) {
            PendingQuad Quad;
            Quad.Coarse = TriCoarse;
            Quad.TriIdx = TriIdx;
            Quad.TargetLayer = Tri.TargetLayer;
            cpu::FemeFragmentInvocation Inv{};
            bool AnyCovered = false;
            static constexpr int32_t Dx[4] = {0, 1, 0, 1};
            static constexpr int32_t Dy[4] = {0, 0, 1, 1};
            for (unsigned Lane = 0; Lane != 4; ++Lane) {
              int32_t PX = QX + Dx[Lane] * LaneW;
              int32_t PY = QY + Dy[Lane] * LaneH;
              Quad.PixelX[Lane] = PX;
              Quad.PixelY[Lane] = PY;
              uint32_t SampleMask = 0;
              for (int32_t Fine = 0; Fine != LaneW * LaneH; ++Fine) {
                int32_t FinePX = PX + Fine % LaneW, FinePY = PY + Fine / LaneW;
                bool InBounds =
                    FinePX >= Tri.ScissorMinX && FinePX < Tri.ScissorMaxX &&
                    FinePY >= Tri.ScissorMinY && FinePY < Tri.ScissorMaxY;
                // Coverage is tested once per sample position (a fixed
                // offset within the pixel, "Fixed per-pixel sample
                // offsets" above); with one sample this is exactly the
                // pixel-center test the single-sample path always used.
                uint32_t FineSamples = 0;
                if (Tri.Conservative) {
                  if (Tri.covers(FinePX, FinePY))
                    FineSamples = (1u << RasterSampleCount) - 1;
                } else if (InBounds) {
                  for (uint32_t S = 0; S != RasterSampleCount; ++S) {
                    const std::array<float, 2> &Offset =
                        samplePosition(S, FinePX, FinePY);
                    std::array<float, 2> P{FinePX + Offset[0],
                                           FinePY + Offset[1]};
                    // (roadmap L406) The inside test itself is evaluated in
                    // fixed-point, on the device's own advertised
                    // `subPixelPrecisionBits` (`fixedPointEdgeFn`, see its
                    // own comment) rather than unlimited precision: VK-GL-
                    // CTS's reference rasterizer snaps every vertex to that
                    // same coarser grid before its own edge test, so a
                    // sample within a few thousandths of a pixel of a true
                    // geometric edge must agree with *that* grid's answer,
                    // not a mathematically "more correct" unlimited-
                    // precision one (roadmap L402). This also keeps two
                    // triangles sharing an exact edge from both rounding a
                    // shared-edge sample to a (spuriously) negative value
                    // and leaving a crack -- the barycentric weights
                    // derived from this same sample below stay in `float`
                    // (this is a coverage decision, not an interpolated
                    // value).
                    int64_t Px =
                        toSubpixelCoord(P[0], LineSubPixelPrecisionBits);
                    int64_t Py =
                        toSubpixelCoord(P[1], LineSubPixelPrecisionBits);
                    int64_t E0 = evaluateFixedPointEdge(Edge0, Px, Py);
                    int64_t E1 = evaluateFixedPointEdge(Edge1, Px, Py);
                    int64_t E2 = evaluateFixedPointEdge(Edge2, Px, Py);
                    bool In0 = E0 > 0 || (E0 == 0 && isTopLeftEdge(Tri.Pos[1],
                                                                   Tri.Pos[2]));
                    bool In1 = E1 > 0 || (E1 == 0 && isTopLeftEdge(Tri.Pos[2],
                                                                   Tri.Pos[0]));
                    bool In2 = E2 > 0 || (E2 == 0 && isTopLeftEdge(Tri.Pos[0],
                                                                   Tri.Pos[1]));
                    if (!(In0 && In1 && In2))
                      continue;
                    // (roadmap F5) The stipple test rejects an otherwise-
                    // covered sample whose position along the line
                    // (`ArcLength`, interpolated the same way as the
                    // coverage test's own barycentric weights) falls in
                    // one of `StipplePattern`'s "off" bits: bit `floor(
                    // Arc / StippleFactor) % 16` gates this exact sample,
                    // matching a real stipple's per-sample granularity.
                    // (roadmap L406) `E0`/`E1`/`E2` are fixed-point
                    // `int64_t` coverage values; dividing by the
                    // same-scale `FixedArea` (not the plain float `Area`,
                    // see its own comment above) recovers the same
                    // (approximate, interpolation-only) barycentric
                    // weights this stipple test has always used.
                    if (NeedsStippleTest) {
                      float FA = static_cast<float>(FixedArea);
                      float B0 = static_cast<float>(E0) / FA,
                            B1 = static_cast<float>(E1) / FA,
                            B2 = static_cast<float>(E2) / FA;
                      float Arc = B0 * Tri.ArcLength[0] +
                                  B1 * Tri.ArcLength[1] + B2 * Tri.ArcLength[2];
                      uint32_t Bit = static_cast<uint32_t>(
                                         Arc / float(Raster.StippleFactor)) %
                                     16;
                      if (((Raster.StipplePattern >> Bit) & 1u) == 0)
                        continue;
                    }
                    FineSamples |= (1u << S);
                  }
                }
                if (!TriCoarse) {
                  SampleMask = FineSamples;
                  break;
                }
                FineSamples &= Pipeline.getSampleMask();
                Quad.FineMask[Lane] |= FineSamples
                                       << (Fine * RasterSampleCount);
                SampleMask |= FineSamples;
              }
              // (roadmap L113) A static `VkSampleMask`
              // (`VkPipelineMultisampleStateCreateInfo::pSampleMask`)
              // narrows coverage unconditionally, applied here (the
              // earliest point at which a per-sample coverage mask
              // exists) rather than only ahead of the depth/stencil test
              // like `alphaToCoverageEnable`/the shader's own
              // `gl_SampleMask` output (roadmap L111(b)) below -- unlike
              // those two, this mask is known at pipeline-creation time,
              // so it can and should also gate early depth/stencil
              // testing and whether a lane counts as covered at all.
              Quad.RasterMask[Lane] = SampleMask;
              if (ForcedSampleCount)
                SampleMask = SampleMask ? TargetSampleBits : 0;
              else
                SampleMask &= Pipeline.getSampleMask();
              if (SampleMask) {
                Quad.Coverage |= (1u << Lane);
                AnyCovered = true;
              }
              Quad.SampleMask[Lane] = SampleMask;
              // Barycentric coordinates for shading/depth interpolation
              // are still evaluated once, at the pixel center: only the
              // coverage test itself is per-sample (see the file
              // comment above's precision scope note).
              std::array<float, 2> Center{PX + 0.5f * LaneW, PY + 0.5f * LaneH};
              Quad.Bary0[Lane] = edgeFn(Tri.Pos[1], Tri.Pos[2], Center) / Area;
              Quad.Bary1[Lane] = edgeFn(Tri.Pos[2], Tri.Pos[0], Center) / Area;
              Quad.Bary2[Lane] = edgeFn(Tri.Pos[0], Tri.Pos[1], Center) / Area;
              if (Tri.ConstantAttributes) {
                Quad.Bary0[Lane] = 1.0f;
                Quad.Bary1[Lane] = Quad.Bary2[Lane] = 0.0f;
              }
              // (roadmap F5) `RectangularSmooth`'s antialiasing coverage:
              // the pixel-center perpendicular distance from the line's
              // centerline (interpolated the same way `Depth` is), turned
              // into a 0..1 falloff across the 1-pixel feather region
              // `Rectangular`'s exact-half-width quad does not have.
              // Every other triangle (points, real polygons, and lines in
              // `Rectangular`/`Bresenham` mode) keeps the default `1.0`.
              if (Tri.IsLine &&
                  Raster.LineMode == LineRasterizationMode::RectangularSmooth) {
                float B0 = Quad.Bary0[Lane], B1 = Quad.Bary1[Lane],
                      B2 = Quad.Bary2[Lane];
                float EdgeDist = B0 * Tri.EdgeDistance[0] +
                                 B1 * Tri.EdgeDistance[1] +
                                 B2 * Tri.EdgeDistance[2];
                float HalfWidth = Raster.LineWidth * 0.5f;
                Quad.LineCoverage[Lane] = std::clamp(
                    HalfWidth + 0.5f - std::abs(EdgeDist), 0.0f, 1.0f);
              } else if (Tri.IsLine &&
                         Raster.LineMode ==
                             LineRasterizationMode::D3DAntialiased) {
                float EdgeDist = Quad.Bary0[Lane] * Tri.EdgeDistance[0] +
                                 Quad.Bary1[Lane] * Tri.EdgeDistance[1] +
                                 Quad.Bary2[Lane] * Tri.EdgeDistance[2];
                Quad.LineCoverage[Lane] =
                    std::clamp((1.5f - std::abs(EdgeDist)) * 0.45f, 0.0f, 1.0f);
              }
            }
            if (!AnyCovered) {
              if (D3DRaster && Draw.Stats && Pipeline.hasFragmentStage() &&
                  !FSExplicitEarlyFragmentTests && countsEmptySpanQuad(QX, QY))
                TileShaderInvocations += 4;
              continue;
            }
            // D3D counts pixel shader invocations over each primitive's
            // covered quads before depth, stencil or discard, and per pixel
            // even when the shader runs per sample. Only an explicit
            // [earlydepthstencil] shader counts after the early test, below.
            if (D3DRaster && Draw.Stats && Pipeline.hasFragmentStage() &&
                !FSExplicitEarlyFragmentTests)
              TileShaderInvocations += 4;

            for (unsigned Lane = 0; Lane != 4; ++Lane) {
              float B0 = Quad.Bary0[Lane], B1 = Quad.Bary1[Lane],
                    B2 = Quad.Bary2[Lane];
              float InvW =
                  B0 * Tri.InvW[0] + B1 * Tri.InvW[1] + B2 * Tri.InvW[2];
              // (Roadmap L134(f)) Same fix as L132's varying-interpolation
              // short-circuit: a triangle with an identical depth at all
              // 3 vertices (e.g. a full-viewport quad clipped from two
              // coplanar triangles) must interpolate to exactly that
              // depth, but `B0*Z0+B1*Z1+B2*Z2` isn't provably exact when
              // `B0+B1+B2` isn't provably `== 1.0f` (three independently
              // rounded divisions). `dEQP-VK.draw.*.depth_clamp.*`
              // compares against a near-zero (`float epsilon`) tolerance
              // that a several-ULP drift can exceed.
              float Depth = (Tri.Depth[0] == Tri.Depth[1] &&
                             Tri.Depth[1] == Tri.Depth[2])
                                ? Tri.Depth[0]
                                : B0 * Tri.Depth[0] + B1 * Tri.Depth[1] +
                                      B2 * Tri.Depth[2];
              // (roadmap L331) `depthBiasEnable`'s offset, applied once
              // to this single already-interpolated scalar -- see
              // `ScreenTriangle::DepthBiasOffset`'s own comment.
              Depth += Tri.DepthBiasOffset;
              // (roadmap H7d) `depthClampEnable`'s single choke point:
              // clamps the *interpolated* per-fragment depth, not any
              // per-vertex value -- see `projectVertex`'s comment.
              float UnclampedDepth = Depth;
              if (Pipeline.getRasterState().DepthClampEnable)
                Depth = std::clamp(Depth, Tri.DepthClampLo, Tri.DepthClampHi);
              // (roadmap L378(a)) `gl_FragCoord`'s quad-filling helper
              // lanes (every lane in this 2x2 quad that isn't actually
              // covered -- including one entirely outside the
              // attachment's own extent, as is unavoidable for a quad
              // straddling the last row/column of an odd-sized, or the
              // whole of a 1x1, render target) must report a position a
              // real conformant implementation would agree on well
              // enough for `dFdx`/`dFdy` built from it to come out
              // sane. `Quad.PixelX`/`PixelY` alone can run one step
              // past `ExtentWidth`/`ExtentHeight`, extrapolating a
              // `gl_FragCoord` for a pixel that is not part of the
              // image at all (no fragment could ever genuinely be
              // shaded there) -- confirmed via a `lavapipe` A/B
              // (`dEQP-VK.pipeline.monolithic.sampler.
              // max_sampler_lod_bias.shader_bias`'s 1x1-framebuffer
              // `texture(sampler, gl_FragCoord.xy / fbExtent, bias)`)
              // that a real driver instead clamps such a lane's
              // position to the nearest in-image pixel, zeroing the
              // derivative the extrapolated value would otherwise
              // manufacture. Every genuinely covered lane's own
              // `PixelX`/`PixelY` is already inside the image (coverage
              // requires it), so this clamp is a no-op there.
              float PosX =
                  std::clamp(Quad.PixelX[Lane], 0,
                             static_cast<int32_t>(ExtentWidth) - 1) +
                  0.5f;
              float PosY =
                  std::clamp(Quad.PixelY[Lane], 0,
                             static_cast<int32_t>(ExtentHeight) - 1) +
                  0.5f;
              if (Quad.Coarse) {
                PosX = Quad.PixelX[Lane] + 0.5f * LaneW;
                PosY = Quad.PixelY[Lane] + 0.5f * LaneH;
              }
              Inv.Position[Lane][0] = PosX;
              Inv.Position[Lane][1] = PosY;
              // Stock WARP hands a conservative triangle's shader its
              // extrapolated, unclamped depth; only the test clamps it.
              Inv.Position[Lane][2] = Tri.Conservative ? UnclampedDepth : Depth;
              Inv.Position[Lane][3] = D3DRaster ? 1.0f / InvW : InvW;
              Inv.PrimitiveID[Lane] = Tri.PrimitiveID;
              Inv.SampleIndex[Lane] = 0;
              Inv.Coverage[Lane] = ForcedSampleCount ? Quad.RasterMask[Lane]
                                                     : Quad.SampleMask[Lane];
              // Stock's coarse SV_Coverage holds only sample 0 of the first
              // fine pixel and sample 1 of the second.
              if (Quad.Coarse)
                Inv.Coverage[Lane] =
                    (Quad.FineMask[Lane] & 1u) |
                    (RasterSampleCount >= 2 && LaneW >= 2
                         ? Quad.FineMask[Lane] >> RasterSampleCount & 2u
                         : 0u);
              // (Roadmap ENV6(b)(2)(a)) `FullCoverage` always starts
              // identical to `Coverage` above; unlike `Coverage`, it is
              // never subsequently narrowed to a single bit by the
              // per-sample-shading pass loop below (see
              // `PassInv.Coverage[Lane] &= SampleBit;` and this field's
              // own doc comment in `RuntimeABI.h`).
              Inv.FullCoverage[Lane] = Inv.Coverage[Lane];
              // (roadmap L114) Default (non-per-sample-shaded) pass:
              // sample 0's own real offset, matching `SampleIndex`'s own
              // default of 0 above -- overwritten with the real
              // per-`PassSample` offset below whenever `PerSampleShading`
              // is true, exactly like `Position.xy`'s own pixel-center
              // default is overwritten there too.
              Inv.SamplePosition[Lane][0] =
                  samplePosition(0, Quad.PixelX[Lane], Quad.PixelY[Lane])[0];
              Inv.SamplePosition[Lane][1] =
                  samplePosition(0, Quad.PixelX[Lane], Quad.PixelY[Lane])[1];
              // (Roadmap L280) `gl_PointCoord`: barycentric-interpolate
              // this triangle's own per-corner `(s, t)` values at this
              // lane's fixed pixel-center weights, exactly like `Depth`
              // above -- meaningless (always `(0, 0)`) for a non-point
              // synthetic triangle, whose `PointCoordS`/`PointCoordT`
              // stay at their all-zero default.
              Inv.PointCoord[Lane][0] = B0 * Tri.PointCoordS[0] +
                                        B1 * Tri.PointCoordS[1] +
                                        B2 * Tri.PointCoordS[2];
              Inv.PointCoord[Lane][1] = B0 * Tri.PointCoordT[0] +
                                        B1 * Tri.PointCoordT[1] +
                                        B2 * Tri.PointCoordT[2];
              Inv.IsFrontFace[Lane] = Tri.FrontFacing ? 1 : 0;
              Inv.ViewportIndex[Lane] = Tri.ViewportIndex;
              // (Roadmap H73) `gl_Layer`/`SV_RenderTargetArrayIndex` read
              // back as a fragment-shader input: carry the same resolved
              // per-primitive attachment layer already used to slice the
              // depth/stencil/color attachments above through to the
              // invocation record, mirroring `ViewportIndex` immediately
              // above.
              Inv.RenderTargetArrayIndex[Lane] = Tri.ShaderLayer;
              // (roadmap L110) `VK_PIPELINE_CREATE_VIEW_INDEX_FROM_DEVICE_
              // INDEX_BIT`, when set on this pipeline's own fragment-
              // shader stage group, substitutes the physical device index
              // (always 0 -- this ICD never reports more than one
              // physical device in a group) for the real multiview
              // per-view index the fragment stage would otherwise read.
              Inv.ViewIndex = Pipeline.getFragmentViewIndexIsDeviceIndex()
                                  ? 0
                                  : Draw.ViewIndex;

              if (UseEarlyDepthStencil && Quad.Coarse &&
                  Quad.SampleMask[Lane]) {
                uint32_t Survived = 0, Union = 0;
                for (int32_t Fine = 0; Fine != LaneW * LaneH; ++Fine) {
                  for (uint32_t S = 0; S != SampleCount; ++S) {
                    uint32_t Bit = Fine * SampleCount + S;
                    if (!((Quad.FineMask[Lane] >> Bit) & 1u))
                      continue;
                    Expected<bool> Pass = testDepthStencil(
                        CoarseDepth, CoarseStencil, DepthAttachment,
                        StencilAttachment, SampleCount, Tri.FrontFacing,
                        Quad.PixelX[Lane] + Fine % LaneW,
                        Quad.PixelY[Lane] + Fine / LaneW, S, 0.0f);
                    if (!Pass)
                      return Pass.takeError();
                    if (*Pass) {
                      Survived |= 1u << Bit;
                      Union |= 1u << S;
                    }
                  }
                }
                Quad.FineMask[Lane] = Survived;
                Quad.SampleMask[Lane] = Union;
                if (Survived == 0)
                  Quad.Coverage &= ~(1u << Lane);
              } else if (UseEarlyDepthStencil && Quad.SampleMask[Lane]) {
                int32_t PX = Quad.PixelX[Lane], PY = Quad.PixelY[Lane];
                uint32_t Survived = 0;
                for (uint32_t S = 0; S != SampleCount; ++S) {
                  if (!((Quad.SampleMask[Lane] >> S) & 1u))
                    continue;
                  Expected<bool> Pass = testDepthStencil(
                      PipelineDepth, PipelineStencil, DepthAttachment,
                      StencilAttachment, SampleCount, Tri.FrontFacing, PX, PY,
                      S, PerSampleDepth ? sampleDepth(Tri, PX, PY, S) : Depth);
                  if (!Pass)
                    return Pass.takeError();
                  if (*Pass)
                    Survived |= (1u << S);
                }
                Quad.SampleMask[Lane] = Survived;
                Inv.Coverage[Lane] = Survived;
                // (Roadmap ENV6(b)(2)(a)) Early depth/stencil narrows
                // real sample coverage (a sample that failed the test is
                // genuinely not covered by a visible primitive at this
                // fragment at all), unlike per-sample-shading's pass-by-
                // pass narrowing below -- so `FullCoverage` must track
                // this reduction too, keeping `interpolateAtCentroid()`
                // consistent with `Executor.cpp`'s own push-model
                // `centroid`-qualified varying path, which reads
                // `Quad.SampleMask[Lane]` (also reduced to `Survived`
                // above) directly.
                Inv.FullCoverage[Lane] = Survived;
                if (Survived == 0)
                  Quad.Coverage &= ~(1u << Lane);
              }
            }
            Inv.LiveMask = 0xF;
            Inv.SideEffectMask = Quad.Coverage;
            if (Tri.HasInner)
              for (unsigned Lane = 0; Lane != 4; ++Lane)
                if (conservativeInnerCovers(Tri.InnerPlanes, Quad.PixelX[Lane],
                                            Quad.PixelY[Lane]))
                  Inv.InnerCoverageMask |= 1u << Lane;
            if (Quad.Coverage == 0)
              continue;
            if (D3DRaster && Draw.Stats && Pipeline.hasFragmentStage() &&
                FSExplicitEarlyFragmentTests)
              TileShaderInvocations += 4;

            QuadInvocations.push_back(Inv);
            Quads.push_back(Quad);
          }
        }
      }

      if (Quads.empty())
        return Error::success();

      if (!Pipeline.hasFragmentStage()) {
        // (roadmap H2j) No fragment stage runs at all: the early
        // depth/stencil test above (unconditionally used whenever depth or
        // stencil testing is needed, since there is no fragment stage that
        // could override it, see `UseEarlyDepthStencil`) already resolved
        // final per-sample pass/fail and performed any depth/stencil
        // writes; only per-sample occlusion-query bookkeeping remains. A
        // fragment-less pipeline may legally have a nonempty color
        // attachment list too (roadmap H9a, loosening this comment's own
        // prior assumption): simply leaving every color attachment
        // untouched below is a valid realization of the spec's own
        // "fragment color outputs have undefined values" wording for that
        // case.
        if (Draw.PassedSampleCounter)
          for (uint32_t Q = 0, E = static_cast<uint32_t>(Quads.size()); Q != E;
               ++Q)
            for (unsigned Lane = 0; Lane != 4; ++Lane)
              if ((Quads[Q].Coverage >> Lane) & 1u)
                TilePassedSamples +=
                    llvm::popcount(QuadInvocations[Q].Coverage[Lane]);
        return Error::success();
      }

      uint32_t QuadCount = static_cast<uint32_t>(Quads.size());
      // Fragment shaders reading `gl_SampleID`/`SV_SampleIndex` execute at
      // sample frequency even when `sampleShadingEnable` is false. Explicit
      // sample shading also executes every fragment invocation per sample.
      // (Roadmap L114) `gl_SamplePosition` carries the identical
      // per-spec requirement -- a shader statically reading it must also
      // execute at least once per covered sample, exactly like
      // `SampleIndex`.
      //
      // (Roadmap L134(d)) An ordinary varying decorated `Sample` (GLSL's
      // `sample in`/SPIR-V's `Sample` decoration, distinct from the
      // `SampleIndex`/`SamplePosition` *builtins* above) carries the
      // identical spec requirement ("If a fragment shader entry point
      // statically uses an input variable decorated with Sample, sample
      // shading may be enabled and a value of 1.0 will be used instead of
      // minSampleShading if it is" -- this implementation always enables
      // it, matching its own choice to always shade at the full sample
      // rate whenever any of these three triggers apply, rather than
      // track `minSampleShading`'s fractional rate). Checked by
      // `Interpolation` (`getInterpolationMode`'s `*Sample` pairing),
      // since a `Sample`-decorated varying is an ordinary user-defined
      // input element, not a `SignatureSystemValue` `findElement` can
      // look up directly.
      // This project always shades at the full sample rate rather than
      // tracking `minSampleShading`'s fractional value (see
      // `GraphicsPipeline::getSampleShadingEnable`'s comment in
      // Pipeline.h). `gl_FragCoord`/`SV_Position` is re-evaluated at each
      // pass's real sample position below; (roadmap L114(a)) every
      // ordinary varying is too, whenever `PerSampleShading` is true (see
      // the varying-interpolation loop's own comment below) -- matching
      // the spec's "evaluated at the location of the sample" requirement
      // for a `sample`-qualified input, and this implementation's own
      // choice to apply that same per-sample evaluation to every input
      // rather than track `minSampleShading`'s fractional rate.
      uint32_t PassCount = PerSampleShading ? SampleCount : 1;
      for (uint32_t PassSample = 0; PassSample != PassCount; ++PassSample) {
        // Direct3D shades only the samples its sample mask enables.
        if (PerSampleShading && D3DMultisample && !ForcedSampleCount &&
            !((Pipeline.getSampleMask() >> PassSample) & 1u))
          continue;
        // `PassInvocations` is `QuadInvocations` narrowed to this one
        // pass: every lane's `SampleIndex` becomes `PassSample`, its
        // `Coverage` becomes at most that one sample's bit, and (roadmap
        // H7p) its `Position.xy` is shifted from the pixel center to
        // `PassSample`'s own real sample offset, so the late
        // depth/stencil test and color-merge code below -- unchanged from
        // the single-pass (`PerSampleShading == false`) case -- naturally
        // test/write only that one sample per pass, and any
        // `gl_FragCoord`-dependent shader output actually varies across
        // passes. When neither explicit sample shading nor a sample-index
        // input requires it, `PassCount == 1` and this is an identity copy:
        // `QuadInvocations` already carries every covered sample's bit,
        // `SampleIndex[Lane] == 0`, and `Position.xy` is pixel-center.
        std::vector<cpu::FemeFragmentInvocation> PassInvocations =
            QuadInvocations;
        if (PerSampleShading) {
          uint32_t SampleBit = 1u << PassSample;
          for (uint32_t Q = 0; Q != QuadCount; ++Q) {
            cpu::FemeFragmentInvocation &PassInv = PassInvocations[Q];
            const PendingQuad &Quad = Quads[Q];
            // (roadmap L310) `PassInv.SideEffectMask` gates the shader's
            // own resource stores/atomics (e.g. an `imageStore`), and
            // must be narrowed to exactly this pass's own sample, just
            // like `PassInv.Coverage` immediately below -- not left at
            // `QuadInvocations`' original whole-quad `Quad.Coverage`
            // (true whenever *any* sample of the lane was covered, by
            // *any* pass). Before this fix, a lane with one covered and
            // one uncovered sample ran its side effects for *every*
            // pass, including the pass for its genuinely-uncovered
            // sample -- while the late depth/stencil test (correctly
            // gated by the narrowed `PassInv.Coverage` below) still
            // skipped writing depth for that uncovered sample, leaving a
            // real shader side effect (e.g. a marker write) falsely
            // indicating a sample was shaded when no actual
            // depth/color-writing invocation for it ever ran.
            uint32_t PassSideEffectMask = 0;
            for (unsigned Lane = 0; Lane != 4; ++Lane) {
              const std::array<float, 2> &Offset = samplePosition(
                  PassSample, Quad.PixelX[Lane], Quad.PixelY[Lane]);
              PassInv.SampleIndex[Lane] = PassSample;
              PassInv.Coverage[Lane] &= SampleBit;
              if (Quad.SampleMask[Lane] & SampleBit)
                PassSideEffectMask |= (1u << Lane);
              // (roadmap L378(a)) Same out-of-image helper-lane clamp as
              // the pixel-center `Inv.Position` above -- a no-op for any
              // genuinely covered lane.
              PassInv.Position[Lane][0] =
                  std::clamp(Quad.PixelX[Lane], 0,
                             static_cast<int32_t>(ExtentWidth) - 1) +
                  Offset[0];
              PassInv.Position[Lane][1] =
                  std::clamp(Quad.PixelY[Lane], 0,
                             static_cast<int32_t>(ExtentHeight) - 1) +
                  Offset[1];
              // (roadmap L114) `gl_SamplePosition` reads back this same
              // `Offset`, unmixed with `Quad.PixelX`/`PixelY` (unlike
              // `Position.xy` above): it is the sample's own offset
              // *within* its pixel, not an absolute screen position.
              PassInv.SamplePosition[Lane][0] = Offset[0];
              PassInv.SamplePosition[Lane][1] = Offset[1];
            }
            PassInv.SideEffectMask = PassSideEffectMask;
          }
        }

        Expected<StageStorage> FSInput =
            buildStageStorage(FSSig, SignatureDirection::Input, QuadCount * 4);
        if (!FSInput)
          return FSInput.takeError();
        for (uint32_t Q = 0; Q != QuadCount; ++Q) {
          const PendingQuad &Quad = Quads[Q];
          const ScreenTriangle &Tri = ScreenTris[Quad.TriIdx];
          // (Roadmap L114(a)) When this pass is per-sample-shaded, every
          // ordinary varying below must be re-evaluated at this pass's
          // own real sample offset, not the fixed pixel center
          // `Quad.Bary0/1/2` were computed against -- per the spec, a
          // `sample`-qualified input (or, per this implementation's own
          // choice not to track `minSampleShading`'s fractional rate,
          // any input at all whenever sample shading is active) is
          // "evaluated at the location of the sample". Before this fix,
          // a fragment shader comparing a `sample`-qualified varying
          // directly against `gl_SamplePosition` (e.g. `dEQP-VK.pipeline.
          // monolithic.multisample_shader_builtin.sample_position.
          // correctness.*`) saw the two permanently disagree: `gl_
          // SamplePosition` genuinely varied per pass (roadmap L114
          // above) while every ordinary varying stayed frozen at its
          // pixel-center value. Recomputed once per quad (not per lane)
          // since `Area`/`Tri.Pos` are lane-independent; the per-lane
          // barycentric weights below still vary by each lane's own
          // pixel coordinate, exactly like the pixel-center path.
          // (Roadmap ENV6(b)(2)(a) follow-up) `Area` is now needed
          // unconditionally, not just under `PerSampleShading`: the true
          // coverage-weighted centroid computed per lane below needs it
          // too, and it is quad- (not sample-) dependent, so hoisting it
          // here costs nothing extra on the already-dominant
          // `PerSampleShading` path and is simply unused otherwise.
          float Area = edgeFn(Tri.Pos[0], Tri.Pos[1], Tri.Pos[2]);
          for (unsigned Lane = 0; Lane != 4; ++Lane) {
            std::array<float, 2> SampleOffset{0.5f, 0.5f};
            if (PerSampleShading)
              SampleOffset = samplePosition(PassSample, Quad.PixelX[Lane],
                                            Quad.PixelY[Lane]);
            // (Roadmap L138) `SampleB0`/`SampleB1`/`SampleB2` are this
            // pass's own real per-sample-location weights (identical to
            // what the single, undifferentiated `B0`/`B1`/`B2` used to
            // be, pre-L138); `Quad.Bary0`/`Bary1`/`Bary2` remain this
            // lane's fixed pixel-center weights regardless of pass. Per
            // the GLSL/SPIR-V spec, a `centroid`-qualified input's value
            // must stay fixed across every sample within one pixel even
            // under per-sample shading -- only a *non*-`centroid`
            // varying (the L114(a) "any input at all" per-sample
            // evaluation this implementation already applies) is meant
            // to vary per pass. Before this fix, every varying
            // (`centroid`-qualified or not) used the identical
            // per-sample weights whenever `PerSampleShading` was active,
            // so a `centroid in vec2 v[2];`-qualified varying's value
            // changed from pass to pass -- directly observed via
            // `dEQP-VK.pipeline.*.multisample_interpolation.
            // centroid_interpolation_consistency.*`'s own 100%-of-pixels
            // failure (comparing a per-sample-shaded direct `centroid`
            // read, which should stay fixed, against
            // `interpolateAtCentroid`'s own always-pixel-center-fixed
            // result, `L115(b)`'s documented simplification -- the two
            // never agreed since one silently tracked the sample offset
            // and the other didn't).
            float SampleB0 = Quad.Bary0[Lane];
            float SampleB1 = Quad.Bary1[Lane];
            float SampleB2 = Quad.Bary2[Lane];
            if (PerSampleShading) {
              std::array<float, 2> P{Quad.PixelX[Lane] + SampleOffset[0],
                                     Quad.PixelY[Lane] + SampleOffset[1]};
              SampleB0 = edgeFn(Tri.Pos[1], Tri.Pos[2], P) / Area;
              SampleB1 = edgeFn(Tri.Pos[2], Tri.Pos[0], P) / Area;
              SampleB2 = edgeFn(Tri.Pos[0], Tri.Pos[1], P) / Area;
            }
            // (Roadmap ENV6(b)(2)(a)) A `centroid`-qualified varying must
            // be evaluated at a point guaranteed to lie within both the
            // primitive and this pixel's actual sample coverage -- a true
            // coverage-weighted centroid (the average of every *actually
            // covered* sample's own offset, falling back to the plain
            // pixel-center weights when nothing is covered, e.g. a
            // degenerate lane), not the plain pixel center
            // `Quad.Bary0/1/2` this used to fall back to unconditionally
            // (that was `dEQP-VK...centroid_qualifier_inside_primitive`'s
            // own root cause: the pixel center can sit outside the
            // primitive along a partially-covered edge, which is exactly
            // what that case checks for). Mirrors
            // `FragmentWrapper.cpp`'s `lowerFragmentInterpolateAt`'s own
            // `AtCentroid` case -- that function's own comment explains
            // why the two must compute the identical point, which
            // `centroid_interpolation_consistency` checks for directly.
            float CentroidB0 = Quad.Bary0[Lane];
            float CentroidB1 = Quad.Bary1[Lane];
            float CentroidB2 = Quad.Bary2[Lane];
            if (D3DMultisample && RasterSampleCount > 1) {
              // Direct3D: the pixel center when every sample-mask sample
              // is covered, else the first covered sample (or, with none
              // covered, the first sample-mask sample).
              uint32_t Enabled = ForcedSampleCount
                                     ? (1u << RasterSampleCount) - 1
                                     : Pipeline.getSampleMask() &
                                           ((1u << RasterSampleCount) - 1);
              uint32_t Mask = (ForcedSampleCount ? Quad.RasterMask[Lane]
                                                 : Quad.SampleMask[Lane]) &
                              Enabled;
              if (Enabled && Mask != Enabled) {
                uint32_t S = llvm::countr_zero(Mask ? Mask : Enabled);
                const std::array<float, 2> &Offset =
                    samplePosition(S, Quad.PixelX[Lane], Quad.PixelY[Lane]);
                std::array<float, 2> P{Quad.PixelX[Lane] + Offset[0],
                                       Quad.PixelY[Lane] + Offset[1]};
                CentroidB0 = edgeFn(Tri.Pos[1], Tri.Pos[2], P) / Area;
                CentroidB1 = edgeFn(Tri.Pos[2], Tri.Pos[0], P) / Area;
                CentroidB2 = edgeFn(Tri.Pos[0], Tri.Pos[1], P) / Area;
              }
            } else if (SampleCount > 1) {
              uint32_t Mask = Quad.SampleMask[Lane];
              float SumX = 0.0f, SumY = 0.0f;
              uint32_t CoveredCount = 0;
              for (uint32_t S = 0; S != SampleCount; ++S) {
                if (!((Mask >> S) & 1u))
                  continue;
                SumX +=
                    samplePosition(S, Quad.PixelX[Lane], Quad.PixelY[Lane])[0];
                SumY +=
                    samplePosition(S, Quad.PixelX[Lane], Quad.PixelY[Lane])[1];
                ++CoveredCount;
              }
              if (CoveredCount != 0) {
                std::array<float, 2> P{
                    Quad.PixelX[Lane] + SumX / CoveredCount,
                    Quad.PixelY[Lane] + SumY / CoveredCount};
                CentroidB0 = edgeFn(Tri.Pos[1], Tri.Pos[2], P) / Area;
                CentroidB1 = edgeFn(Tri.Pos[2], Tri.Pos[0], P) / Area;
                CentroidB2 = edgeFn(Tri.Pos[0], Tri.Pos[1], P) / Area;
              }
            }
            if (Tri.ConstantAttributes) {
              SampleB0 = CentroidB0 = 1.0f;
              SampleB1 = SampleB2 = CentroidB1 = CentroidB2 = 0.0f;
            }
            uint32_t Invocation = Q * 4 + Lane;
            size_t Idx = 0;
            for (const LinkedVarying &LV : Varyings) {
              // A `centroid`-qualified varying uses this lane's true
              // coverage-weighted centroid weights (`CentroidB0/1/2`
              // above); every other interpolation mode keeps using
              // `SampleB0/1/2` (identical to pixel-center when
              // `!PerSampleShading`).
              bool IsCentroid =
                  LV.Interpolation ==
                      SignatureInterpolationMode::PerspectiveCentroid ||
                  LV.Interpolation ==
                      SignatureInterpolationMode::NoPerspectiveCentroid;
              // Direct3D evaluates only sample attributes per sample.
              bool AtCenter =
                  D3DMultisample &&
                  LV.Interpolation !=
                      SignatureInterpolationMode::PerspectiveSample &&
                  LV.Interpolation !=
                      SignatureInterpolationMode::NoPerspectiveSample;
              float B0 = IsCentroid ? CentroidB0
                         : AtCenter ? Quad.Bary0[Lane]
                                    : SampleB0;
              float B1 = IsCentroid ? CentroidB1
                         : AtCenter ? Quad.Bary1[Lane]
                                    : SampleB1;
              float B2 = IsCentroid ? CentroidB2
                         : AtCenter ? Quad.Bary2[Lane]
                                    : SampleB2;
              for (uint32_t Row = 0; Row != LV.RowCount; ++Row) {
                for (uint32_t C = 0; C != LV.ComponentCount; ++C, ++Idx) {
                  uint32_t Bits;
                  if (LV.ComponentType == SignatureComponentType::Float) {
                    float V0, V1, V2;
                    memcpy(&V0, &Tri.Varyings[0][Idx], 4);
                    memcpy(&V1, &Tri.Varyings[1][Idx], 4);
                    memcpy(&V2, &Tri.Varyings[2][Idx], 4);
                    float Value;
                    bool Perspective =
                        LV.Interpolation !=
                            SignatureInterpolationMode::NoPerspective &&
                        LV.Interpolation !=
                            SignatureInterpolationMode::NoPerspectiveCentroid &&
                        LV.Interpolation !=
                            SignatureInterpolationMode::NoPerspectiveSample;
                    if (LV.Interpolation == SignatureInterpolationMode::Flat) {
                      Value = V0;
                    } else if (V0 == V1 && V1 == V2) {
                      // (Roadmap L132) A genuinely constant varying (e.g.
                      // every vertex of this primitive shares one
                      // instance-rate-fetched attribute value) must
                      // interpolate to exactly that same constant --
                      // linear interpolation of a constant is that
                      // constant, for *any* convex combination of
                      // weights, exact rounding included. The general
                      // perspective/non-perspective paths below don't
                      // guarantee this bit-for-bit: `B0+B1+B2` (and, for
                      // the perspective case, the analogous `InvW`-
                      // weighted sum) is a *separately rounded* floating-
                      // point sum, not provably `== 1.0f`/cancelling
                      // exactly against the numerator's own rounding, so
                      // a `Numerator / InvW` (or `B0*V+B1*V+B2*V`) can
                      // land a few ULPs off `V` even though every input
                      // vertex agrees exactly. That epsilon was invisible
                      // to any CTS case using a fuzzy/thresholded pixel
                      // comparison, but broke every one of
                      // `dEQP-VK.pipeline.monolithic.bind_buffers_2.*`'s
                      // exact (`!=`) per-pixel color checks, which this
                      // shortcut fixes without changing any genuinely
                      // varying (non-constant) attribute's own
                      // interpolation at all.
                      Value = V0;
                    } else if (Perspective) {
                      // Accumulate in double: float rounding here shows up
                      // as multi-ULP derivative error on large-magnitude
                      // varyings (`glsl.derivate.fwidth.fbo_float`).
                      double InvW = (double)B0 * Tri.InvW[0] +
                                    (double)B1 * Tri.InvW[1] +
                                    (double)B2 * Tri.InvW[2];
                      double Numerator = (double)B0 * Tri.InvW[0] * V0 +
                                         (double)B1 * Tri.InvW[1] * V1 +
                                         (double)B2 * Tri.InvW[2] * V2;
                      Value = (float)(Numerator / InvW);
                    } else {
                      Value = (float)((double)B0 * V0 + (double)B1 * V1 +
                                      (double)B2 * V2);
                    }
                    // A covered sample's barycentrics are a convex
                    // combination, so only rounding can push `Value`
                    // outside its vertices' range (e.g. 20.000002 for
                    // vertex values <= 20.0); snap such noise back. Helper
                    // lanes (no coverage) legitimately extrapolate outside
                    // the primitive, and snapping them would corrupt the
                    // quad's derivatives (`glsl.derivate.*.vec4_highp`).
                    float Lo = std::min({V0, V1, V2});
                    float Hi = std::max({V0, V1, V2});
                    float Tol = 1e-5f * std::max(std::fabs(Lo), std::fabs(Hi));
                    if (Quad.SampleMask[Lane] != 0 && B0 >= 0.0f && B1 >= 0.0f &&
                        B2 >= 0.0f) {
                      if (Value < Lo && Value >= Lo - Tol)
                        Value = Lo;
                      else if (Value > Hi && Value <= Hi + Tol)
                        Value = Hi;
                    }
                    memcpy(&Bits, &Value, 4);
                  } else {
                    Bits = Tri.Varyings[0][Idx];
                  }
                  FSInput->writeRaw(LV.FSElementID, LV.DestFirstComponent + C,
                                    Invocation, Bits, Row);
                }
              }
            }
          }
        }

        // (Roadmap L115(b)) Pull-model interpolation
        // (`InterpolateAt{Centroid,Sample,Offset}`) needs each covered
        // primitive's own raw (pre-interpolation) per-vertex varying
        // values and screen-space geometry to recompute barycentric
        // weights at a caller-chosen point, rather than reading back the
        // single value `FSInput` above already interpolated at this
        // quad's fixed shading location. Built unconditionally (rather
        // than only when the fragment stage statically uses one of those
        // ops) for simplicity -- the cost is the same order as the
        // `FSInput` loop just above, and this is a reference, correctness-
        // focused CPU implementation, not a performance-tuned one; see
        // `FragmentWrapper.cpp`'s own consumer of these fields for the
        // actual interpolation math.
        Expected<StageStorage> FSVertexInputs =
            buildStageStorage(FSSig, SignatureDirection::Input,
                              QuadCount * cpu::FragmentVertexSlotsPerQuad);
        if (!FSVertexInputs)
          return FSVertexInputs.takeError();
        std::vector<cpu::FemeFragmentPrimitive> Primitives(QuadCount);
        for (uint32_t Q = 0; Q != QuadCount; ++Q) {
          const PendingQuad &Quad = Quads[Q];
          const ScreenTriangle &Tri = ScreenTris[Quad.TriIdx];
          cpu::FemeFragmentPrimitive &Prim = Primitives[Q];
          for (unsigned V = 0; V != 3; ++V) {
            Prim.VertexPositionXY[V][0] = Tri.Pos[V][0];
            Prim.VertexPositionXY[V][1] = Tri.Pos[V][1];
            Prim.VertexInvW[V] = Tri.InvW[V];
            uint32_t Invocation = Q * cpu::FragmentVertexSlotsPerQuad + V;
            uint32_t OrigInvocation = Q * cpu::FragmentVertexSlotsPerQuad +
                                      cpu::FragmentOriginalVertexSlot + V;
            const uint32_t *Orig =
                Tri.OrigVaryings[V] ? Tri.OrigVaryings[V] : Tri.Varyings[V];
            size_t Idx = 0;
            for (const LinkedVarying &LV : Varyings) {
              for (uint32_t Row = 0; Row != LV.RowCount; ++Row) {
                for (uint32_t C = 0; C != LV.ComponentCount; ++C, ++Idx) {
                  FSVertexInputs->writeRaw(LV.FSElementID,
                                           LV.DestFirstComponent + C,
                                           Invocation, Tri.Varyings[V][Idx],
                                           Row);
                  FSVertexInputs->writeRaw(LV.FSElementID,
                                           LV.DestFirstComponent + C,
                                           OrigInvocation, Orig[Idx], Row);
                }
              }
            }
          }
        }

        Expected<StageStorage> FSOutput =
            buildStageStorage(FSSig, SignatureDirection::Output, QuadCount * 4);
        if (!FSOutput)
          return FSOutput.takeError();

        cpu::FemeStageLayout FSInLayout = FSInput->layout();
        cpu::FemeStageLayout FSOutLayout = FSOutput->layout();
        // (Roadmap L115(b) follow-up) `FSVertexInputs` above was built
        // with `QuadCount * 6` invocations, not `FSInput`'s own
        // `QuadCount * 4` -- its own `FemeStageElement::ComponentStride`/
        // `RowStride` (baked from that invocation count by
        // `buildStageStorage`) are therefore genuinely different from
        // `FSInLayout`'s, even though both describe the very same
        // `FSSig` elements. A distinct layout, addressing this distinct
        // storage block, is required -- see `FemeFragmentArgs::
        // VertexInputLayout`'s own comment for the bug this fixes.
        cpu::FemeStageLayout FSVertexInLayout = FSVertexInputs->layout();
        std::vector<cpu::FemeFragmentResult> Results(QuadCount);

        cpu::FragmentResources FRes;
        const cpu::DispatchResources &FragmentBindings =
            Draw.FragmentResources ? *Draw.FragmentResources : Draw.Resources;
        FRes.ResourceHeap = FragmentBindings.ResourceHeap;
        FRes.BoundResources = FragmentBindings.BoundResources;
        FRes.BoundImages = FragmentBindings.BoundImages;
        FRes.BoundSamplers = FragmentBindings.BoundSamplers;
        FRes.ImageHeap = FragmentBindings.ImageHeap;
        FRes.SamplerHeap = FragmentBindings.SamplerHeap;
        FRes.RootConstants = FragmentBindings.RootConstants;
        FRes.RayContext = FragmentBindings.RayContext;
        FRes.Materialized = FragmentBindings.Materialized;
        FRes.SubpassInputHeap = Draw.SubpassInputHeap;
        FRes.InputLayout = &FSInLayout;
        FRes.Inputs = FSInput->Data.data();
        FRes.OutputLayout = &FSOutLayout;
        FRes.Outputs = FSOutput->Data.data();
        FRes.Invocations = PassInvocations;
        FRes.Results = Results;
        FRes.Primitives = Primitives;
        FRes.VertexInputs = FSVertexInputs->Data.data();
        FRes.VertexInputLayout = &FSVertexInLayout;
        // (Roadmap L115(b) follow-up) Padded to the architecture's fixed
        // 8-sample cap (`PhysicalDeviceInfo.cpp`'s own
        // `framebufferColorSampleCounts`), not just `*SamplePositions`'s
        // real (possibly smaller) size: a coverage-weighted
        // `InterpolateAtCentroid` (`FragmentWrapper.cpp`) needs to read
        // every slot up to index 7 unconditionally (no per-sample-count
        // value is threaded through the compiled ABI, see
        // `FemeFragmentArgs::SamplePositions`'s own comment), gating each
        // sample's actual contribution on its own live `Coverage` bit
        // instead -- those bits are already guaranteed never set above
        // the real sample count (see this pass's own per-sample coverage
        // loop above), so the padding values below are never read as
        // live data; zero is simply a safe, well-defined placeholder.
        // The table holds every pixel of the 2x2 sample grid, 16 samples
        // each, followed by one entry selecting Direct3D's centroid rule
        // (x nonzero) and carrying the enabled-sample mask's bits (y), then
        // one carrying the targets' sample count (x).
        std::array<std::array<float, 2>, cpu::FemeFragmentSampleTableSize>
            PaddedSamplePositions{};
        for (uint32_t Pixel = 0; Pixel != 4; ++Pixel)
          llvm::copy(SampleGrid[Pixel],
                     PaddedSamplePositions.begin() + Pixel * 16);
        uint32_t CentroidSamples =
            ForcedSampleCount
                ? (1u << RasterSampleCount) - 1
                : Pipeline.getSampleMask() & ((1u << RasterSampleCount) - 1);
        PaddedSamplePositions[cpu::FemeFragmentSampleRuleEntry][0] =
            D3DMultisample && RasterSampleCount > 1 ? 1.0f : 0.0f;
        PaddedSamplePositions[cpu::FemeFragmentSampleRuleEntry][1] =
            llvm::bit_cast<float>(CentroidSamples);
        PaddedSamplePositions[cpu::FemeFragmentSampleCountEntry][0] =
            float(SampleCount);
        FRes.SamplePositions = PaddedSamplePositions;
        const cpu::ExecutableStage &FS = Pipeline.getFragmentStage();
        cpu::PreparedFragmentBatch PFB =
            cpu::PreparedFragmentBatch::create(FS.getResourceInfo(), FRes);
        if (Error E = FS.invokeFragments(PFB))
          return E;
        // (roadmap H9) `FRAGMENT_SHADER_INVOCATIONS`: every quad launches
        // 4 lanes regardless of exact per-lane coverage (real quad-based
        // GPUs count helper-invocation lanes too -- the Vulkan spec
        // explicitly permits this), once per `PassSample` when sample
        // shading re-invokes the shader per covered sample.
        if (Draw.Stats && !D3DRaster)
          TileShaderInvocations += static_cast<uint64_t>(QuadCount) * 4;

        for (uint32_t Q = 0; Q != QuadCount; ++Q) {
          const cpu::FemeFragmentResult &Result = Results[Q];
          const PendingQuad &Quad = Quads[Q];
          AttachmentView DepthAttachment =
              sliceAttachmentLayer(Draw.DepthStencil.Depth, Quad.TargetLayer);
          AttachmentView StencilAttachment =
              sliceAttachmentLayer(Draw.DepthStencil.Stencil, Quad.TargetLayer);
          for (unsigned Lane = 0; Lane != 4; ++Lane) {
            if (!((Result.SideEffectMask >> Lane) & 1u))
              continue;
            // A coarse lane merges its one result into each of its fine
            // pixels.
            const int32_t MergeW = Quad.Coarse ? CoarseW : 1;
            const int32_t MergeH = Quad.Coarse ? CoarseH : 1;
            for (int32_t Fine = 0; Fine != MergeW * MergeH; ++Fine) {
              int32_t PX = Quad.PixelX[Lane] + Fine % MergeW;
              int32_t PY = Quad.PixelY[Lane] + Fine / MergeW;

              // A late depth/stencil test/write happens here, after the
              // fragment stage ran, using its `SV_Depth`/`SV_StencilRef`
              // outputs when it wrote them (an early test already handled
              // the alternative above, per sample, and is not repeated here
              // -- see "Depth/stencil test/write setup"). Every sample this
              // lane covers is tested independently: they share the
              // fragment's one shaded color/depth candidate, but each has
              // its own stored depth/stencil value and therefore its own
              // pass/fail result.
              uint32_t BaseCoverage =
                  Quad.Coarse ? Quad.FineMask[Lane] >> (Fine * SampleCount) &
                                    ((1u << SampleCount) - 1)
                              : PassInvocations[Q].Coverage[Lane];
              // (roadmap H7n) `alphaToCoverageEnable` clears a sample's
              // coverage bit before either the depth/stencil test or the
              // color merge below when the fragment stage's own output at
              // location 0's alpha component falls below that sample's own
              // per-sample threshold `(S + 0.5) / SampleCount` -- an evenly
              // spaced per-sample dither, so `round(alpha * SampleCount)`
              // samples end up covered for any alpha in `[0, 1]` (e.g. an
              // `alpha == 0.25` quad covers 1 of 4 samples, not 0 or all 4),
              // matching "Alpha to Coverage" (`fragops.adoc`)'s own "a
              // temporary coverage value... derived from the alpha
              // component of the fragment shader's output at location 0
              // ... ANDed with the fragment's coverage" without over- or
              // under-covering at either extreme. Computed once per lane,
              // ahead of the depth/stencil test below, since a
              // coverage-culled sample must not be depth/stencil-tested or
              // -written either -- consistent with `UseEarlyDepthStencil`
              // being forced off above whenever this is enabled.
              if (Pipeline.getAlphaToCoverageEnable() && D3DMultisample) {
                // WARP keeps sample i when alpha exceeds
                // (dither + 2i + 1) / 2N, dithered over an 8x8 pixel tile,
                // and skips alpha-to-coverage when the shader writes
                // SV_Coverage.
                if (!FSSampleMaskOut) {
                  double Alpha =
                      FSAlphaToCoverage->ComponentCount == 4
                          ? FSOutput->readFloat(FSAlphaToCoverage->ElementID, 3,
                                                Q * 4 + Lane)
                          : 1.0;
                  float Dither =
                      AlphaToCoverageDither[(PY >> 1) & 3][(PX >> 1) & 3]
                                           [(PY & 1) * 2 + (PX & 1)];
                  uint32_t AlphaCoverage = 0;
                  for (uint32_t S = 0; S != SampleCount; ++S)
                    if (static_cast<float>(Alpha) >
                        (Dither + 2.0f * S + 1.0f) / (2.0f * SampleCount))
                      AlphaCoverage |= (1u << S);
                  BaseCoverage &= AlphaCoverage;
                }
              } else if (Pipeline.getAlphaToCoverageEnable()) {
                // (roadmap H7t) A location-0 output narrower than 4
                // components (e.g. a `vec3` writing only RGB) has no alpha
                // of its own to read -- defaults to `1.0` (fully covered),
                // the same identity value `readFragmentColor` synthesizes
                // for a missing alpha component elsewhere.
                double Alpha =
                    FSAlphaToCoverage->ComponentCount == 4
                        ? FSOutput->readFloat(FSAlphaToCoverage->ElementID, 3,
                                              Q * 4 + Lane)
                        : 1.0;
                uint32_t AlphaCoverage = 0;
                for (uint32_t S = 0; S != SampleCount; ++S)
                  if (Alpha >= (static_cast<double>(S) + 0.5) / SampleCount)
                    AlphaCoverage |= (1u << S);
                BaseCoverage &= AlphaCoverage;
              }
              // (Roadmap L111(b)) An explicit `gl_SampleMask`/`SV_Coverage`
              // output narrows coverage unconditionally, the same "AND with
              // the fragment's coverage" rule `alphaToCoverageEnable`'s own
              // derived mask above follows -- computed here too, ahead of
              // the depth/stencil test below, for the identical reason (a
              // coverage-culled sample must not be depth/stencil-tested or
              // -written either). Only the first (`Row` 0) word is read:
              // this executor's own per-lane coverage representation
              // (`FemeFragmentInvocation::Coverage`, `PendingQuad::
              // SampleMask` above) is already a single `uint32_t`, so a
              // pipeline needing more than 32 samples' worth of mask bits is
              // already outside what this executor supports, independent of
              // this row.
              if (FSSampleMaskOut)
                BaseCoverage &= FSOutput->readRaw(FSSampleMaskOut->ElementID, 0,
                                                  Q * 4 + Lane);
              uint32_t PassMask = BaseCoverage;
              if (!UseEarlyDepthStencil && NeedsDepthStencil) {
                float FragDepth = PassInvocations[Q].Position[Lane][2];
                if (FSDepthOut) {
                  FragDepth = FSOutput->readFloat(FSDepthOut->ElementID, 0,
                                                  Q * 4 + Lane);
                  // (roadmap L281) `depthClampEnable`'s clamp choke point
                  // above (`Depth = std::clamp(Depth, Tri.DepthClampLo,
                  // Tri.DepthClampHi)`, before the fragment stage even runs)
                  // only ever covers the rasterizer-interpolated depth --
                  // when the fragment shader itself writes `gl_FragDepth`
                  // (`FSDepthOut` set, this whole late path's *raison
                  // d'etre*), that shader-supplied value fully replaces the
                  // interpolated one above and must be clamped again here,
                  // identically: per the spec's fixed-function ordering,
                  // depth clamping applies to whichever depth value is
                  // actually used for the test/write -- shader-written or
                  // interpolated, it makes no difference -- not only to the
                  // interpolated one that happens to be computed earlier.
                  // `dEQP-VK.glsl.builtin_var.fragdepth.*` (the non-multisample
                  // `*_d32_sfloat`/`*_d24_unorm_s8_uint`-style cases, not
                  // their `_no_depth_clamp` siblings) writes deliberately
                  // out-of-`[0,1]`-range depths specifically to probe this:
                  // without this second clamp, an out-of-range shader depth
                  // was stored as-is instead of clamped, meaning a pixel the
                  // shader legitimately executed at (and marked as executed
                  // via its own separate marker-image write) ended up with a
                  // stored depth the CTS's own reference never matched.
                }
                const ScreenTriangle &ClampTri = ScreenTris[Quad.TriIdx];
                if ((FSDepthOut || ClampTri.Conservative) &&
                    Pipeline.getRasterState().DepthClampEnable)
                  FragDepth = std::clamp(FragDepth, ClampTri.DepthClampLo,
                                         ClampTri.DepthClampHi);
                std::optional<uint8_t> RefOverride;
                if (FSStencilRefOut)
                  RefOverride = static_cast<uint8_t>(FSOutput->readRaw(
                      FSStencilRefOut->ElementID, 0, Q * 4 + Lane));
                PassMask = 0;
                for (uint32_t S = 0; S != SampleCount; ++S) {
                  if (!((BaseCoverage >> S) & 1u))
                    continue;
                  Expected<bool> Pass = testDepthStencil(
                      Quad.Coarse ? CoarseDepth : PipelineDepth,
                      Quad.Coarse ? CoarseStencil : PipelineStencil,
                      DepthAttachment, StencilAttachment, SampleCount,
                      PassInvocations[Q].IsFrontFace[Lane] != 0, PX, PY, S,
                      Quad.Coarse ? (CoarseShaderDepth ? FragDepth : 0.0f)
                      : PerSampleDepth && !FSDepthOut
                          ? sampleDepth(ScreenTris[Quad.TriIdx], PX, PY, S)
                          : FragDepth,
                      RefOverride);
                  if (!Pass)
                    return Pass.takeError();
                  if (*Pass)
                    PassMask |= (1u << S);
                }
              }
              if (PassMask == 0)
                continue;
              if (Draw.PassedSampleCounter)
                TilePassedSamples += llvm::popcount(PassMask);

              for (uint32_t AttIdx = 0; AttIdx != Draw.Attachments.size();
                   ++AttIdx) {
                AttachmentView Att = sliceAttachmentLayer(
                    Draw.Attachments[AttIdx], Quad.TargetLayer);
                if (Att.Data.empty())
                  // (Roadmap E5) An unused (`VK_NULL_HANDLE`) color slot: the
                  // write is discarded rather than performed.
                  continue;
                if (FSColors[AttIdx].empty())
                  // (roadmap F8) `vkCmdSetRenderingAttachmentLocations` mapped
                  // no fragment output location onto this attachment: it is
                  // left exactly as it was, the same "nothing to write" case
                  // as an unused slot above.
                  continue;
                std::array<double, 4> RGBA;
                // (Roadmap H8p) An integer color attachment reads its
                // fragment output's raw `UInt`/`SInt` value (`FSColors[
                // AttIdx]`'s own elements' `ComponentType`, validated to
                // match the attachment's own format above) rather than
                // `readFloat`'s IEEE-754 interpretation, and skips every one
                // of the float-only adjustments below (antialiasing
                // coverage, `alphaToOneEnable`): neither is defined for an
                // integer numeric format per spec, matching why blending and
                // a logic op are restricted the same way elsewhere.
                if (FSColors[AttIdx].front()->ComponentType !=
                    SignatureComponentType::Float) {
                  readFragmentColorInt(
                      *FSOutput, FSColors[AttIdx], Q * 4 + Lane,
                      cpu::isUnsignedIntegerColorAttachmentFormat(Att.Format),
                      RGBA, FSColorRows[AttIdx]);
                } else {
                  readFragmentColor(*FSOutput, FSColors[AttIdx], Q * 4 + Lane,
                                    RGBA, FSColorRows[AttIdx]);
                  // (roadmap F5) `RectangularSmooth`'s antialiasing coverage
                  // (`Quad.LineCoverage`, `1.0` for every non-line/non-smooth
                  // triangle) multiplies into the written alpha so a
                  // partially-covered edge fragment blends proportionally
                  // rather than writing fully opaque or not at all.
                  // Direct3D scales the first target's alpha only.
                  if (AttIdx == 0 ||
                      Raster.LineMode != LineRasterizationMode::D3DAntialiased)
                    RGBA[3] *= Quad.LineCoverage[Lane];
                  // (roadmap H7f) `alphaToOneEnable` forces every color
                  // attachment's own output alpha to the maximum
                  // representable value -- always `1.0` here, since `RGBA`
                  // is this pipeline's uniform float `[0, 1]` representation
                  // regardless of `Att.Format`'s own bit layout (packed to
                  // that format's representation later, in `mergeColor`).
                  // Applied after the line-coverage multiply above, matching
                  // the real spec's own "Multisample Coverage" ordering
                  // (`fragops.adoc`).
                  if (Pipeline.getAlphaToOneEnable())
                    RGBA[3] = 1.0;
                }
                // Only attachment 0 ever has a second source color to read:
                // Vulkan requires exactly one color attachment for a pipeline
                // using a dual-source blend factor (see `FSColor1`'s own
                // comment above).
                std::array<double, 4> RGBA1{};
                if (AttIdx == 0 && FSColor1)
                  readFragmentColor(*FSOutput, *FSColor1, Q * 4 + Lane, RGBA1);
                const BlendState &AttBlend = Pipeline.getColorBlends()[AttIdx];
                for (uint32_t S = 0; S != SampleCount; ++S) {
                  if (!((PassMask >> S) & 1u))
                    continue;
                  size_t Off =
                      (((size_t)PY * Att.Width + PX) * SampleCount + S) *
                      ColorElemSizes[AttIdx];
                  if (Error E = mergeColor(
                          AttBlend, Pipeline.getLogicOpEnable(),
                          Pipeline.getLogicOp(), Pipeline.getBlendConstants(),
                          Att.Format, RGBA, RGBA1,
                          MutableArrayRef(Att.Data.data() + Off,
                                          ColorElemSizes[AttIdx]),
                          Pipeline.getTruncateSmallFloats(),
                          Pipeline.getSinglePrecisionUnorm()))
                    return E;
                }
              }
            }
          }
        }
      }
      return Error::success();
    };

    // "The conservative implementation completes vertex work, joins, then
    // processes tiles" ("Tiling and scheduling"): vertex work above is
    // already complete and joined by this point, so every tile below may
    // run on any worker in any order. `WorkerCount == 1` uses the plain
    // sequential row-major order every earlier roadmap step's tests
    // already assume; a higher count partitions the flat tile index space
    // across a small thread pool, each worker claiming the next
    // unprocessed tile from a shared atomic cursor. Because tiles own
    // disjoint attachment regions (no two tiles ever read or write the
    // same pixel), the result is identical regardless of which worker
    // processes which tile or in what order -- the deterministic
    // parallel schedule this milestone adds.
    int32_t TotalTiles = TilesX * TilesY;
    unsigned Workers = Pool ? Pool->getMaxConcurrency() : WorkerCount;
    if (Workers <= 1 || TotalTiles <= 1) {
      for (int32_t TY = 0; TY != TilesY; ++TY)
        for (int32_t TX = 0; TX != TilesX; ++TX)
          if (Error E = processTile(TX, TY))
            return E;
    } else {
      std::atomic<int32_t> Cursor{0};
      unsigned NumThreads = std::min<unsigned>(Workers, TotalTiles);
      std::mutex ErrorMutex;
      std::vector<std::string> ErrorMessages;
      auto Work = [&]() {
        for (;;) {
          int32_t Idx = Cursor.fetch_add(1);
          if (Idx >= TotalTiles)
            return;
          int32_t TX = Idx % TilesX, TY = Idx / TilesX;
          if (Error E = processTile(TX, TY)) {
            std::lock_guard<std::mutex> Lock(ErrorMutex);
            ErrorMessages.push_back(toString(std::move(E)));
          }
        }
      };
      if (Pool) {
        ThreadPoolTaskGroup Group(*Pool);
        for (unsigned T = 0; T != NumThreads; ++T)
          Group.async(Work);
        Group.wait();
      } else {
        std::vector<std::thread> Threads;
        Threads.reserve(NumThreads);
        for (unsigned T = 0; T != NumThreads; ++T)
          Threads.emplace_back(Work);
        for (std::thread &Th : Threads)
          Th.join();
      }
      if (!ErrorMessages.empty())
        return createStringError(inconvertibleErrorCode(), "%s",
                                 ErrorMessages.front().c_str());
    }

    return Error::success();
  };

  // (roadmap H6e) The mesh path: a task entry point's own dispatch (if
  // bound) drives which mesh workgroups actually run, mirroring this
  // milestone's own "a task entry point's dispatch driving which mesh
  // workgroups run when one is bound" charter; with no task stage, each
  // `PreparedDraw::MeshDraws` entry's own group count is the mesh stage's
  // direct dispatch instead (`vkCmdDrawMeshTasksEXT`'s own shape). Every
  // dispatched workgroup's completed output is assembled into a
  // `feme::Meshlet` (roadmap H6d) and every meshlet from every
  // dispatched workgroup of one `MeshDrawCommand`, in dispatch order, is
  // merged into one flat `StageStorage` plus absolute triangle/line index
  // lists -- exactly the same "concatenate each sub-unit's own vertex
  // output into one flat rasterizable block" shape tessellation's own
  // per-patch domain output (H4) and a geometry stream's own strips (H5d)
  // already use -- then fed through `RasterizePrimitives` above, the same
  // clipping/rasterization path a vertex/tessellation/geometry primitive
  // already uses.
  if (Pipeline.hasMeshStages()) {
    // (roadmap H6f) `Pipeline.getMeshDispatchLimits()` is the pipeline's
    // own real bound, sourced from `VkPhysicalDeviceMeshShaderProperties
    // EXT::maxMeshWorkGroupCount`/`maxMeshWorkGroupTotalCount`
    // (`feme::vulkan::GraphicsPipeline::buildExecutorPipeline`) -- the
    // hardcoded placeholder this line used before H6f advertised those
    // properties for real is gone.
    const AmplificationDispatchLimits &MeshLimits =
        Pipeline.getMeshDispatchLimits();

    const cpu::ExecutableStage &MSStage = Pipeline.getMeshStage();
    const MeshState &Mesh = Pipeline.getMeshState();
    uint32_t VerticesPerPrim = getVerticesPerPrimitive(Mesh.OutputTopology);

    // Runs one mesh workgroup at \p GroupID (of a dispatch whose full
    // extent is \p DispatchGroupCount, `FemeMeshArgs::GroupCount`'s own
    // meaning), with \p Payload bound if a task stage requested it, and
    // returns its assembled meshlet. \p DrawID (roadmap H6p) is this
    // workgroup's own enclosing `MeshDrawCommand::DrawID`, the source of
    // SPIR-V's `DrawIndex` builtin -- the same value for every workgroup
    // one `MeshDrawCommand` dispatches, exactly like `DispatchGroupCount`.
    auto runMeshWorkgroup =
        [&](std::array<uint32_t, 3> GroupID,
            std::array<uint32_t, 3> DispatchGroupCount,
            llvm::ArrayRef<uint8_t> Payload,
            uint32_t DrawID) -> Expected<Meshlet> {
      Expected<StageStorage> VertexOut = buildStageStorage(
          *MeshSig, SignatureDirection::Output, Mesh.MaxOutputVertices);
      if (!VertexOut)
        return VertexOut.takeError();
      cpu::FemeStageLayout VertexOutLayout = VertexOut->layout();

      // (roadmap H6c-a-a-ii) A `PerPrimitive`-frequency `Output` element
      // (e.g. a user-defined `perprimitiveEXT` varying, or
      // `gl_PrimitiveID`) is a distinct structure-of-arrays block from a
      // `PerVertex` one, sized by the workgroup's own declared primitive
      // count rather than its vertex count -- `MeshOutputWrapperPass`
      // (`MeshOutputWrapper.cpp`) already routes such a store's lowering
      // into `MRes.PrimitiveOutputLayout`/`PrimitiveOutputs` by
      // `SignatureElement::Frequency`; this is that storage's host side.
      Expected<StageStorage> PrimitiveOut = buildStageStorage(
          *MeshSig, SignatureDirection::Output, Mesh.MaxOutputPrimitives);
      if (!PrimitiveOut)
        return PrimitiveOut.takeError();
      cpu::FemeStageLayout PrimitiveOutLayout = PrimitiveOut->layout();

      uint32_t PrimitiveIndexWidth = Mesh.MaxOutputPrimitives * VerticesPerPrim;
      std::vector<uint32_t> PrimitiveIndices(PrimitiveIndexWidth, 0);
      std::vector<uint8_t> GroupShared(
          MSStage.getArtifactInfo().GroupSharedSize);
      uint32_t ActualVertexCount = 0;
      uint32_t ActualPrimitiveCount = 0;

      cpu::MeshResources MRes;
      MRes.ResourceHeap = Draw.Resources.ResourceHeap;
      MRes.BoundResources = Draw.Resources.BoundResources;
      MRes.BoundImages = Draw.Resources.BoundImages;
      MRes.BoundSamplers = Draw.Resources.BoundSamplers;
      MRes.ImageHeap = Draw.Resources.ImageHeap;
      MRes.SamplerHeap = Draw.Resources.SamplerHeap;
      MRes.RootConstants = Draw.Resources.RootConstants;
      MRes.RayContext = Draw.Resources.RayContext;
      MRes.Materialized = Draw.Resources.Materialized;
      MRes.GroupID = GroupID;
      MRes.GroupCount = DispatchGroupCount;
      MRes.DrawID = DrawID;
      MRes.GroupShared = GroupShared;
      MRes.MaxOutputVertices = Mesh.MaxOutputVertices;
      MRes.MaxOutputPrimitives = Mesh.MaxOutputPrimitives;
      MRes.OutputTopology = static_cast<uint32_t>(Mesh.OutputTopology);
      MRes.VertexOutputLayout = &VertexOutLayout;
      MRes.VertexOutputs = VertexOut->Data;
      MRes.PrimitiveOutputLayout = &PrimitiveOutLayout;
      MRes.PrimitiveOutputs = PrimitiveOut->Data;
      MRes.PrimitiveIndices = PrimitiveIndices;
      MRes.ActualVertexCount = &ActualVertexCount;
      MRes.ActualPrimitiveCount = &ActualPrimitiveCount;
      MRes.Payload = Payload;
      cpu::PreparedMeshBatch PMB =
          cpu::PreparedMeshBatch::create(MSStage.getResourceInfo(), MRes);
      if (Error E = MSStage.invokeMesh(PMB))
        return std::move(E);

      // Flattens/reconstructs one vertex or primitive row's scalars in
      // `MeshSig`'s own Output-element declaration order (row-major, then
      // component), reading only \p Freq-frequency elements out of
      // \p Storage -- this milestone's own choice of `MeshOutputRow`'s
      // "implementation-defined until a real compiled mesh entry point's
      // own layout fixes it" flattening (`MeshOutput.h`'s own comment),
      // consistently reversed by `unflattenMeshRow` below. (roadmap
      // H6c-a-a-ii) A `PerVertex`/`PerPrimitive` element is read out of
      // \p Storage (`VertexOut`/`PrimitiveOut` respectively), mirroring
      // `MeshOutputWrapperPass`'s own store-side frequency routing -- a
      // mixed signature no longer has every element misread as per-vertex.
      auto flattenMeshRow = [&](const StageStorage &Storage,
                                SignatureFrequency Freq, uint32_t Invocation) {
        MeshOutputRow Row;
        for (const SignatureElement &Elt : MeshSig->Elements) {
          if (Elt.Direction != SignatureDirection::Output ||
              Elt.Frequency != Freq)
            continue;
          for (uint32_t R = 0; R != Elt.RowCount; ++R)
            for (uint32_t C = 0; C != Elt.ComponentCount; ++C)
              Row.push_back(Storage.readFloat(
                  Elt.ElementID, Elt.FirstComponent + C, Invocation, R));
        }
        return Row;
      };

      MeshOutputBuilder Builder(Mesh.OutputTopology, Mesh.MaxOutputVertices,
                                Mesh.MaxOutputPrimitives);
      bool ValidCounts =
          Builder.setOutputCounts(ActualVertexCount, ActualPrimitiveCount);
      if (Draw.Stats) {
        ++Draw.Stats->MeshShaderWorkgroups;
        if (ValidCounts)
          for (uint32_t P = 0; P != ActualPrimitiveCount; ++P)
            if (!VSCullPrimitiveOut ||
                !PrimitiveOut->readRaw(VSCullPrimitiveOut->ElementID,
                                       VSCullPrimitiveOut->FirstComponent, P))
              ++Draw.Stats->MeshShaderPrimitives;
      }
      if (ValidCounts) {
        for (uint32_t V = 0; V != ActualVertexCount; ++V) {
          auto Row = flattenMeshRow(*VertexOut, SignatureFrequency::PerVertex, V);
          Builder.setVertex(V, Row);
        }
        for (uint32_t P = 0; P != ActualPrimitiveCount; ++P) {
          auto Row = flattenMeshRow(*PrimitiveOut, SignatureFrequency::PerPrimitive, P);
          Builder.setPrimitive(P, Row);
          Builder.setPrimitiveIndices(
              P, llvm::ArrayRef(PrimitiveIndices)
                     .slice((size_t)P * VerticesPerPrim, VerticesPerPrim));
        }
      }
      // An out-of-range `setOutputCounts` (a workgroup that never called
      // `SetMeshOutputsEXT`, or requested more than its declared maxima)
      // leaves `Builder` with its default zero counts -- `assembleMeshlet`
      // below then legitimately assembles an empty meshlet, mirroring how
      // a geometry invocation that never emits produces an empty stream.
      return assembleMeshlet(Builder);
    };

    for (const MeshDrawCommand &MDC : Draw.MeshDraws) {
      SmallVector<Meshlet, 4> Meshlets;

      if (Pipeline.hasTaskStage()) {
        const cpu::ExecutableStage &TS = Pipeline.getTaskStage();
        // (roadmap H6f) The task stage's own dispatch (`MDC.GroupCount`,
        // mirroring `vkCmdDrawMeshTasksEXT`'s shape when a task stage is
        // bound) is validated against `Pipeline.getTaskDispatchLimits()`
        // exactly like the mesh stage's own dispatch below --
        // `VkPhysicalDeviceMeshShaderPropertiesEXT::maxTaskWorkGroupCount`/
        // `maxTaskWorkGroupTotalCount` -- rather than enumerated
        // unconditionally; `AmplificationDispatchQueue::getGroupID` also
        // gives the same X-fastest/Z-slowest order the replaced manual
        // triple loop used.
        Expected<AmplificationDispatchQueue> TaskQueue =
            AmplificationDispatchQueue::create(
                MDC.GroupCount, Pipeline.getTaskDispatchLimits());
        if (!TaskQueue)
          return TaskQueue.takeError();
        for (uint64_t TaskI = 0; TaskI != TaskQueue->size(); ++TaskI) {
          std::array<uint32_t, 3> GroupID = TaskQueue->getGroupID(TaskI);
          std::vector<uint8_t> GroupShared(
              TS.getArtifactInfo().GroupSharedSize);
          uint32_t RequestedMeshGroupCount[3] = {0, 0, 0};
          // (roadmap H6c-a-b) `Payload` backs `FemeTaskArgs::Payload` below
          // with somewhere real for a canonicalized `feme.stage.task.
          // payload.store` (`feme::cpu::TaskPayloadWrapperPass`) to write
          // into, and is read back verbatim by every mesh workgroup this
          // task workgroup's own `EmitMeshTasksEXT` request dispatches,
          // through `runMeshWorkgroup`'s own \p Payload parameter below --
          // `TaskPayloadBuilder::getMutableBytes()`/`getBytes()` are the
          // same underlying storage, so no copy happens in between.
          feme::graphics::TaskPayloadBuilder Payload(
              Pipeline.getMaxTaskPayloadBytes());

          const cpu::DispatchResources &TaskRes =
              Draw.TaskResources ? *Draw.TaskResources : Draw.Resources;
          cpu::TaskResources TRes;
          TRes.ResourceHeap = TaskRes.ResourceHeap;
          TRes.BoundResources = TaskRes.BoundResources;
          TRes.BoundImages = TaskRes.BoundImages;
          TRes.BoundSamplers = TaskRes.BoundSamplers;
          TRes.ImageHeap = TaskRes.ImageHeap;
          TRes.SamplerHeap = TaskRes.SamplerHeap;
          TRes.RootConstants = TaskRes.RootConstants;
          TRes.RayContext = TaskRes.RayContext;
          TRes.Materialized = TaskRes.Materialized;
          TRes.GroupID = GroupID;
          TRes.GroupCount = MDC.GroupCount;
          // (roadmap H6t) SPIR-V's `DrawIndex` builtin (`gl_DrawID`),
          // mirroring the direct mesh-only path's own `MDC.DrawID`
          // threading below exactly -- a `with_task_shader` case's task
          // stage entry can read `gl_DrawID` too, not only its mesh stage.
          TRes.DrawID = MDC.DrawID;
          TRes.GroupShared = GroupShared;
          TRes.Payload = Payload.getMutableBytes();
          // `MeshGroupCount` addresses one contiguous 3-uint32 block;
          // `TaskResources`/`FemeTaskArgs` only need its address.
          TRes.MeshGroupCount = RequestedMeshGroupCount;
          cpu::PreparedTaskBatch PTB =
              cpu::PreparedTaskBatch::create(TS.getResourceInfo(), TRes);
          if (Error E = TS.invokeTask(PTB))
            return E;
          if (Draw.Stats)
            ++Draw.Stats->TaskShaderWorkgroups;

          std::array<uint32_t, 3> MeshGroupCount{RequestedMeshGroupCount[0],
                                                 RequestedMeshGroupCount[1],
                                                 RequestedMeshGroupCount[2]};
          Expected<AmplificationDispatchQueue> Queue =
              AmplificationDispatchQueue::create(MeshGroupCount, MeshLimits);
          if (!Queue)
            return Queue.takeError();
          for (uint64_t I = 0; I != Queue->size(); ++I) {
            Expected<Meshlet> MeshletOut =
                runMeshWorkgroup(Queue->getGroupID(I), Queue->getGroupCount(),
                                 Payload.getBytes(), MDC.DrawID);
            if (!MeshletOut)
              return MeshletOut.takeError();
            Meshlets.push_back(std::move(*MeshletOut));
          }
        }
      } else {
        Expected<AmplificationDispatchQueue> Queue =
            AmplificationDispatchQueue::create(MDC.GroupCount, MeshLimits);
        if (!Queue)
          return Queue.takeError();
        for (uint64_t I = 0; I != Queue->size(); ++I) {
          Expected<Meshlet> MeshletOut =
              runMeshWorkgroup(Queue->getGroupID(I), Queue->getGroupCount(),
                               /*Payload=*/{}, MDC.DrawID);
          if (!MeshletOut)
            return MeshletOut.takeError();
          Meshlets.push_back(std::move(*MeshletOut));
        }
      }

      uint32_t TotalVertices = 0;
      for (const Meshlet &M : Meshlets)
        TotalVertices += M.getVertexCount();

      // (roadmap H69) Whether this mesh entry has any `PerPrimitive`-
      // frequency Output at all -- if it does not, `unflattenMeshPrimitive
      // Row` below is a no-op for every element and the plain, shared
      // per-vertex storage below is unambiguous as-is.
      bool HasPrimitiveOutputs = llvm::any_of(
          MeshSig->Elements, [](const SignatureElement &Elt) {
            return Elt.Direction == SignatureDirection::Output &&
                   Elt.Frequency == SignatureFrequency::PerPrimitive;
          });

      // (roadmap H69) A triangle/line-topology meshlet's vertices are
      // routinely *shared* between neighboring primitives (e.g. a simple
      // quad emitted as two triangles reusing two of each other's
      // vertices) -- ordinary, legitimate vertex reuse for `PerVertex`
      // data, since every primitive touching a shared vertex agrees on
      // its value by construction. H31's own `PerPrimitive` merge scheme
      // does not: it stashes each primitive's own value into that same
      // shared per-vertex storage, so a later primitive sharing a vertex
      // with an earlier one silently clobbers the earlier primitive's own
      // `PerPrimitive` value at that vertex, corrupting whichever
      // primitive was processed first. Each triangle/line primitive is
      // instead given its own exclusive set of "corner" rows, appended
      // after the ordinary per-vertex ones, whenever the entry point
      // actually has `PerPrimitive` outputs to protect -- `RasterizePrimit
      // ives` below only ever sees row indices, so this is invisible to
      // it, and every other caller of `Merged` in this function already
      // only reads through those same row indices.
      // (roadmap H93) `Points` gets a real per-primitive width (1) too,
      // not 0: a mesh entry's `gl_PrimitivePointIndicesEXT` can legally
      // name the *same* vertex from more than one point primitive (e.g.
      // every primitive sharing a single, common vertex), so point
      // primitives need exactly the same clobber protection triangles/
      // lines already get below whenever `PerPrimitive` outputs exist.
      uint32_t VerticesPerRasterPrim =
          Mesh.OutputTopology == MeshOutputTopology::Triangles ? 3
          : Mesh.OutputTopology == MeshOutputTopology::Lines   ? 2
                                                               : 1;
      bool DuplicateCorners = HasPrimitiveOutputs && VerticesPerRasterPrim > 0;
      uint32_t TotalCorners = 0;
      if (DuplicateCorners)
        for (const Meshlet &M : Meshlets)
          TotalCorners += M.getPrimitiveCount() * VerticesPerRasterPrim;

      Expected<StageStorage> Merged = buildStageStorage(
          *MeshSig, SignatureDirection::Output, TotalVertices + TotalCorners);
      if (!Merged)
        return Merged.takeError();

      // (roadmap H6c-a-a-ii) Mirrors `flattenMeshRow`'s own `PerVertex`
      // filter above: `M.getVertices()` rows are already narrowed to only
      // that frequency's scalars, so this must walk the identical subset
      // in the identical order to stay aligned, rather than every Output
      // element.
      auto unflattenMeshRow = [&](llvm::ArrayRef<float> Row,
                                  uint32_t Invocation) {
        size_t Idx = 0;
        for (const SignatureElement &Elt : MeshSig->Elements) {
          if (Elt.Direction != SignatureDirection::Output ||
              Elt.Frequency != SignatureFrequency::PerVertex)
            continue;
          for (uint32_t R = 0; R != Elt.RowCount; ++R)
            for (uint32_t C = 0; C != Elt.ComponentCount; ++C)
              Merged->writeFloat(Elt.ElementID, Elt.FirstComponent + C,
                                 Invocation, Row[Idx++], R);
        }
      };

      // (roadmap H31) A `PerPrimitive`-frequency Output (e.g. a
      // `perprimitiveEXT` varying, or `gl_PrimitiveID`) has no vertex
      // storage slot of its own to interpolate from -- the fragment-input
      // linking below (`Varyings`, built once for every pre-rasterization
      // stage alike) reads every varying back out of `Merged` at a given
      // *vertex* invocation, with no separate per-primitive storage or
      // lookup path. Rather than teach that shared, heavily-reused
      // linking/interpolation code a second, mesh-only storage class, this
      // writes each primitive's own flattened row into `Merged` at every
      // one of that primitive's own vertex slots too (redundantly, since
      // every mesh topology's primitive touches a small, fixed set of
      // vertices) -- a primitive-frequency value is by definition uniform
      // across its own primitive, so `Merged` ends up with the identical
      // value at each of that primitive's vertices, and the existing
      // per-vertex interpolation (`Flat`, or an ordinary linear/
      // perspective blend of three identical corners, which is just that
      // same value again) reads it back correctly with no further change.
      // Previously this data was computed into every `Meshlet::
      // getPrimitives()` row and then silently dropped, never reaching
      // `Merged` at all -- every mesh fragment shader input sourced from a
      // `perprimitiveEXT` output (this project's *only* mesh-shader color
      // path so far) read back as zero, which is the root cause of
      // `dEQP-VK.mesh_shader.ext.api.draw.*`'s `no_task_shader`/
      // `no_task_shader_secondary_cmd` cases rendering nothing at all.
      auto unflattenMeshPrimitiveRow = [&](llvm::ArrayRef<float> Row,
                                          llvm::ArrayRef<uint32_t> VertexIdx) {
        size_t Idx = 0;
        for (const SignatureElement &Elt : MeshSig->Elements) {
          if (Elt.Direction != SignatureDirection::Output ||
              Elt.Frequency != SignatureFrequency::PerPrimitive)
            continue;
          for (uint32_t R = 0; R != Elt.RowCount; ++R)
            for (uint32_t C = 0; C != Elt.ComponentCount; ++C) {
              float V = Row[Idx++];
              for (uint32_t VI : VertexIdx)
                Merged->writeFloat(Elt.ElementID, Elt.FirstComponent + C, VI,
                                   V, R);
            }
        }
      };

      SmallVector<std::array<uint32_t, 3>, 8> AbsTriIndices;
      SmallVector<std::array<uint32_t, 2>, 8> AbsLineIndices;
      SmallVector<uint32_t, 8> AbsPointIndices;
      uint32_t VertexBase = 0;
      uint32_t CornerBase = TotalVertices;
      for (const Meshlet &M : Meshlets) {
        for (uint32_t V = 0; V != M.getVertexCount(); ++V)
          unflattenMeshRow(M.getVertices()[V], VertexBase + V);
        for (uint32_t P = 0; P != M.getPrimitiveCount(); ++P) {
          llvm::ArrayRef<uint32_t> Idx = M.getPrimitiveIndices(P);
          SmallVector<uint32_t, 3> AbsIdx;
          for (uint32_t I : Idx)
            AbsIdx.push_back(VertexBase + I);

          // (roadmap H69) `RasterIdx` is what actually gets rasterized:
          // the shared per-vertex rows normally, or -- whenever this
          // primitive's own value could otherwise clobber a neighboring
          // primitive's at a reused vertex -- this primitive's own
          // exclusive corner rows instead, reseeded from the same
          // per-vertex data those shared rows already hold.
          SmallVector<uint32_t, 3> RasterIdx;
          if (DuplicateCorners) {
            for (uint32_t I : Idx) {
              uint32_t Corner = CornerBase++;
              unflattenMeshRow(M.getVertices()[I], Corner);
              RasterIdx.push_back(Corner);
            }
          } else {
            RasterIdx = AbsIdx;
          }
          unflattenMeshPrimitiveRow(M.getPrimitives()[P], RasterIdx);
          switch (Mesh.OutputTopology) {
          case MeshOutputTopology::Triangles:
            AbsTriIndices.push_back(
                {RasterIdx[0], RasterIdx[1], RasterIdx[2]});
            break;
          case MeshOutputTopology::Lines:
            AbsLineIndices.push_back({RasterIdx[0], RasterIdx[1]});
            break;
          case MeshOutputTopology::Points:
            // (roadmap H93) Unlike triangles/lines, a mesh entry's point
            // primitives don't share `RasterIdx`'s corner-duplication
            // decision with any neighboring primitive's *shape* -- each
            // point is exactly one row wide either way -- but they can
            // still share the same underlying vertex (via
            // `gl_PrimitivePointIndicesEXT`), so `RasterIdx[0]` (the
            // real, possibly-duplicated row) must be recorded explicitly
            // rather than assumed to equal this primitive's own ordinal
            // position, which `RasterizePrimitives`'s point path used to
            // assume before this fix.
            AbsPointIndices.push_back(RasterIdx[0]);
            break;
          }
        }
        VertexBase += M.getVertexCount();
      }

      if (Error E = RasterizePrimitives(*Merged, AbsTriIndices, AbsLineIndices,
                                        RasterClass, AbsPointIndices))
        return E;
    }
    return Error::success();
  }

  for (const DrawCommand &Cmd : Draw.Draws) {
    if (Cmd.VertexCount == 0 || Cmd.InstanceCount == 0)
      continue;

    uint32_t PerInstance = Cmd.VertexCount;
    uint32_t Total = PerInstance * Cmd.InstanceCount;

    // (roadmap H9) Every fetched invocation is exactly one input-assembly
    // vertex and one vertex-shader invocation, tessellated or not (a
    // tessellated draw's own patches -- not `Total` -- are its
    // `InputAssemblyPrimitives`, added separately below once
    // `PatchesPerInstance` is known).
    if (Draw.Stats) {
      Draw.Stats->InputAssemblyVertices += Total;
      Draw.Stats->VertexShaderInvocations += Total;
    }

    // Primitive restart (`primitiveRestartEnable`) only applies to an
    // indexed strip/fan draw: a special index value ends the current
    // strip/fan and starts a new one, exactly as an unindexed strip/fan
    // would begin fresh. `topologySupportsPrimitiveRestart` is the single
    // source of truth for which topologies that covers, shared with
    // `GraphicsPipeline.cpp`'s own creation-time acceptance check.
    // Direct3D's strip cut (`PreparedDraw::CutIndex`) instead applies to
    // every topology of an indexed draw at its own configured value.
    bool D3DCut = Cmd.Indexed && Draw.CutIndex.has_value();
    bool RestartEnabled =
        D3DCut || (Cmd.Indexed && Pipeline.getPrimitiveRestartEnable() &&
                   topologySupportsPrimitiveRestart(Pipeline.getTopology()));
    // The primitive-restart marker is the index type's own all-1-bits value
    // (`0xFF`/`0xFFFF`/`0xFFFFFFFF`), matching the raw index's own width.
    uint32_t RestartValue = D3DCut ? *Draw.CutIndex
                            : Draw.IndexBuffer.Type == IndexType::UInt8 ? 0xFFu
                            : Draw.IndexBuffer.Type == IndexType::UInt16
                                ? 0xFFFFu
                                : 0xFFFFFFFFu;
    std::vector<bool> IsRestart(PerInstance, false);

    // --- Vertex/index fetch: assemble invocation keys. ---
    std::vector<cpu::FemeVertexInvocation> Invocations(Total);
    std::vector<uint32_t> VertexIndices(Total);
    for (uint32_t Inst = 0; Inst != Cmd.InstanceCount; ++Inst) {
      for (uint32_t J = 0; J != PerInstance; ++J) {
        uint32_t Flat = Inst * PerInstance + J;
        uint32_t VertexIndex;
        uint32_t VertexID;
        if (Cmd.Indexed) {
          uint32_t IndexPos = Cmd.FirstIndex + J;
          size_t ElemSize = Draw.IndexBuffer.Type == IndexType::UInt8    ? 1
                            : Draw.IndexBuffer.Type == IndexType::UInt16 ? 2
                                                                         : 4;
          size_t Off = (size_t)IndexPos * ElemSize;
          // (roadmap L396) An index-buffer read reaching past the bound
          // buffer's end is a buffer read like any other `robustBufferAccess`
          // covers (unconditionally on for this ICD, see
          // `PhysicalDeviceInfo.cpp`'s own comment): it reads as index value
          // zero rather than failing the whole draw, mirroring this same
          // loop's own vertex-attribute fetch below, which already zero-fills
          // rather than rejects (roadmap F10). `dEQP-VK.robustness.
          // index_access.*_pipeline_robustness_*` deliberately binds a
          // `firstIndex` past the index buffer's end to exercise exactly
          // this path.
          uint32_t RawIndex = 0;
          if (Off + ElemSize <= Draw.IndexBuffer.Data.size()) {
            if (ElemSize == 1) {
              RawIndex = Draw.IndexBuffer.Data[Off];
            } else if (ElemSize == 2) {
              uint16_t V;
              memcpy(&V, Draw.IndexBuffer.Data.data() + Off, 2);
              RawIndex = V;
            } else {
              memcpy(&RawIndex, Draw.IndexBuffer.Data.data() + Off, 4);
            }
          }
          if (RestartEnabled && RawIndex == RestartValue)
            IsRestart[J] = true;
          VertexIndex = static_cast<uint32_t>(static_cast<int64_t>(RawIndex) +
                                              Cmd.VertexOffset);
          VertexID = Cmd.VertexIDExcludesVertexOffset ? RawIndex : VertexIndex;
        } else {
          VertexIndex = Cmd.FirstVertex + J;
          VertexID = VertexIndex;
        }
        VertexIndices[Flat] = VertexIndex;
        cpu::FemeVertexInvocation &Inv = Invocations[Flat];
        Inv.VertexID = VertexID;
        Inv.InstanceID = Cmd.FirstInstance + Inst;
        Inv.BaseVertex = Cmd.ShaderBaseVertex.value_or(
            Cmd.Indexed ? Cmd.VertexOffset
                        : static_cast<int32_t>(Cmd.FirstVertex));
        Inv.BaseInstance = Cmd.ShaderBaseInstance.value_or(Cmd.FirstInstance);
        Inv.DrawID = Cmd.DrawID;
        // (roadmap L110) Same device-index substitution as the fragment
        // site above, for the vertex stage's own pre-rasterization group.
        Inv.ViewIndex = Pipeline.getPreRasterViewIndexIsDeviceIndex()
                            ? 0
                            : Draw.ViewIndex;
      }
    }

    // --- Assemble primitives (moved ahead of vertex-attribute fetch so
    // the transform-feedback capture below, which needs the same
    // per-instance primitive assembly, can reuse it). ---

    // Assembles one strip segment [Start, End)'s triangles, alternating
    // winding order starting fresh at each segment -- exactly what a
    // restart does to an unindexed strip, and what a strip with no restart
    // markers does over its one whole segment. (Roadmap L334) Per the spec's
    // own equation ("Triangle Strips": `p_i = {v_i, v_{i+(1+i%2)},
    // v_{i+(2-i%2)}}`), the *first* emitted vertex is always `v_i` --
    // *only* the second/third positions swap on odd `i`, so `TriIndices[0]`
    // (and thus `Tri.Varyings[0]`, this project's flat-shading/default-
    // provoking-vertex source, see the `Flat`-interpolation consumer below)
    // is always `T` regardless of parity; swapping `T+1` and `T+2` (not `T`
    // and `T+1`) still flips the triangle's orientation every other
    // triangle (an odd permutation either way), so the winding-alternation
    // this project relies on for consistent front-facing is unaffected.
    auto emitStripSegment = [](uint32_t Start, uint32_t End,
                               SmallVectorImpl<std::array<uint32_t, 3>> &Out) {
      uint32_t Local = 0;
      for (uint32_t T = Start; T + 3 <= End; ++T, ++Local)
        Out.push_back(Local % 2 == 0
                          ? std::array<uint32_t, 3>{T, T + 1, T + 2}
                          : std::array<uint32_t, 3>{T, T + 2, T + 1});
    };

    // Assembles one fan segment [Start, End)'s triangles: `Start` (the
    // segment's first vertex) is every triangle's shared pivot, exactly
    // as an unindexed fan pivots on its first vertex and a restart begins
    // a fresh fan (with a fresh pivot) at the next segment. (Roadmap L334)
    // Per the spec's own equation ("Triangle Fans": `p_i = {v_{i+1}, v_{i+2},
    // v_0}`), the pivot is the *last* emitted vertex, not the first -- the
    // provoking vertex for `p_i` is `v_{i+1}` (`T` below), so `TriIndices[0]`
    // must be `T`, not the pivot, for this project's flat-shading/default-
    // provoking-vertex source (`Tri.Varyings[0]`) to match the spec. This is
    // a cyclic rotation of the prior `{Start, T, T+1}` ordering (an even
    // permutation), so the triangle's actual geometry/orientation is
    // unchanged -- only which vertex lands in position 0 changes.
    auto emitFanSegment = [](uint32_t Start, uint32_t End,
                             SmallVectorImpl<std::array<uint32_t, 3>> &Out) {
      for (uint32_t T = Start + 1; T + 2 <= End; ++T)
        Out.push_back({T, T + 1, Start});
    };

    // Visits each restart-delimited segment [Start, End) of the draw's own
    // per-instance vertex positions (the whole range without restart).
    auto forEachSegment = [&](auto Emit) {
      uint32_t SegStart = 0;
      if (RestartEnabled)
        for (uint32_t J = 0; J != PerInstance; ++J)
          if (IsRestart[J]) {
            Emit(SegStart, J);
            SegStart = J + 1;
          }
      Emit(SegStart, PerInstance);
    };

    SmallVector<std::array<uint32_t, 3>, 8> TriIndices;
    if (Pipeline.getTopology() == PrimitiveTopology::TriangleList) {
      // Only a Direct3D cut restarts a list (see `D3DCut`).
      forEachSegment([&](uint32_t Start, uint32_t End) {
        for (uint32_t T = Start; T + 3 <= End; T += 3)
          TriIndices.push_back({T, T + 1, T + 2});
      });
    } else if (Pipeline.getTopology() == PrimitiveTopology::TriangleFan) {
      if (RestartEnabled) {
        uint32_t SegStart = 0;
        for (uint32_t J = 0; J != PerInstance; ++J) {
          if (!IsRestart[J])
            continue;
          emitFanSegment(SegStart, J, TriIndices);
          SegStart = J + 1;
        }
        emitFanSegment(SegStart, PerInstance, TriIndices);
      } else {
        emitFanSegment(0, PerInstance, TriIndices);
      }
    } else if (Pipeline.getTopology() == PrimitiveTopology::TriangleStrip) {
      if (RestartEnabled) {
        uint32_t SegStart = 0;
        for (uint32_t J = 0; J != PerInstance; ++J) {
          if (!IsRestart[J])
            continue;
          emitStripSegment(SegStart, J, TriIndices);
          SegStart = J + 1;
        }
        emitStripSegment(SegStart, PerInstance, TriIndices);
      } else {
        emitStripSegment(0, PerInstance, TriIndices);
      }
    } else if (Pipeline.getTopology() ==
                   PrimitiveTopology::TriangleListWithAdjacency &&
              !GSSig) {
      // (roadmap H7l) No geometry stage is bound to consume the adjacency
      // vertices, so only each primitive's own 3 core vertices --
      // `SplitPrimitiveAdjacency::Primitive`, the same ones a bound
      // geometry stage's own `Primitives` assembly below reorders
      // adjacency around -- are rasterized, exactly as
      // `TriangleList`/`stripAdjacency(Topology)` would be.
      uint32_t VertsPerPrim = getListPrimitiveVertexCount(
          PrimitiveTopology::TriangleListWithAdjacency);
      forEachSegment([&](uint32_t Start, uint32_t End) {
        for (uint32_t P = Start; P + VertsPerPrim <= End; P += VertsPerPrim) {
          SmallVector<uint32_t, 6> Window;
          for (uint32_t K = 0; K != VertsPerPrim; ++K)
            Window.push_back(P + K);
          SplitPrimitiveAdjacency Split = splitListPrimitiveAdjacency(
              PrimitiveTopology::TriangleListWithAdjacency, Window);
          TriIndices.push_back(
              {Split.Primitive[0], Split.Primitive[1], Split.Primitive[2]});
        }
      });
    } else if (Pipeline.getTopology() ==
                   PrimitiveTopology::TriangleStripWithAdjacency &&
              !GSSig) {
      // As above, but windowed like every other strip topology
      // (`splitStripPrimitiveAdjacency`), honoring restart exactly as
      // `TriangleStrip` does.
      auto emitCoreStripSegment =
          [D3DRaster](uint32_t Start, uint32_t End,
                      SmallVectorImpl<std::array<uint32_t, 3>> &Out) {
            SmallVector<uint32_t, 16> Window;
            for (uint32_t T = Start; T != End; ++T)
              Window.push_back(T);
            uint32_t Count = getStripPrimitiveCount(
                PrimitiveTopology::TriangleStripWithAdjacency,
                static_cast<uint32_t>(Window.size()));
            for (uint32_t P = 0; P != Count; ++P) {
              SplitPrimitiveAdjacency Split = splitStripPrimitiveAdjacency(
                  PrimitiveTopology::TriangleStripWithAdjacency, Window, P);
              // Direct3D provokes odd triangles from their second vertex;
              // rotating keeps the winding.
              if (D3DRaster && (P & 1))
                Out.push_back({Split.Primitive[1], Split.Primitive[2],
                               Split.Primitive[0]});
              else
                Out.push_back({Split.Primitive[0], Split.Primitive[1],
                               Split.Primitive[2]});
            }
          };
      if (RestartEnabled) {
        uint32_t SegStart = 0;
        for (uint32_t J = 0; J != PerInstance; ++J) {
          if (!IsRestart[J])
            continue;
          emitCoreStripSegment(SegStart, J, TriIndices);
          SegStart = J + 1;
        }
        emitCoreStripSegment(SegStart, PerInstance, TriIndices);
      } else {
        emitCoreStripSegment(0, PerInstance, TriIndices);
      }
    }

    // Assembles a line-list/line-strip topology's line segments (as
    // vertex-index pairs), honoring restart on a strip exactly as the
    // triangle assembly above does.
    SmallVector<std::array<uint32_t, 2>, 8> LineIndices;
    if (Pipeline.getTopology() == PrimitiveTopology::LineList) {
      forEachSegment([&](uint32_t Start, uint32_t End) {
        for (uint32_t T = Start; T + 2 <= End; T += 2)
          LineIndices.push_back({T, T + 1});
      });
    } else if (Pipeline.getTopology() == PrimitiveTopology::LineStrip) {
      auto emitLineStripSegment =
          [](uint32_t Start, uint32_t End,
             SmallVectorImpl<std::array<uint32_t, 2>> &Out) {
            for (uint32_t T = Start; T + 2 <= End; ++T)
              Out.push_back({T, T + 1});
          };
      if (RestartEnabled) {
        uint32_t SegStart = 0;
        for (uint32_t J = 0; J != PerInstance; ++J) {
          if (!IsRestart[J])
            continue;
          emitLineStripSegment(SegStart, J, LineIndices);
          SegStart = J + 1;
        }
        emitLineStripSegment(SegStart, PerInstance, LineIndices);
      } else {
        emitLineStripSegment(0, PerInstance, LineIndices);
      }
    } else if (Pipeline.getTopology() ==
                   PrimitiveTopology::LineListWithAdjacency &&
              !GSSig) {
      // (roadmap H7l) As the triangle-list-with-adjacency case above, but
      // for `LineList`'s own 2 core vertices out of each 4-vertex window.
      uint32_t VertsPerPrim = getListPrimitiveVertexCount(
          PrimitiveTopology::LineListWithAdjacency);
      forEachSegment([&](uint32_t Start, uint32_t End) {
        for (uint32_t P = Start; P + VertsPerPrim <= End; P += VertsPerPrim) {
          SmallVector<uint32_t, 4> Window;
          for (uint32_t K = 0; K != VertsPerPrim; ++K)
            Window.push_back(P + K);
          SplitPrimitiveAdjacency Split = splitListPrimitiveAdjacency(
              PrimitiveTopology::LineListWithAdjacency, Window);
          LineIndices.push_back({Split.Primitive[0], Split.Primitive[1]});
        }
      });
    } else if (Pipeline.getTopology() ==
                   PrimitiveTopology::LineStripWithAdjacency &&
              !GSSig) {
      auto emitCoreLineStripSegment =
          [](uint32_t Start, uint32_t End,
             SmallVectorImpl<std::array<uint32_t, 2>> &Out) {
            SmallVector<uint32_t, 16> Window;
            for (uint32_t T = Start; T != End; ++T)
              Window.push_back(T);
            uint32_t Count = getStripPrimitiveCount(
                PrimitiveTopology::LineStripWithAdjacency,
                static_cast<uint32_t>(Window.size()));
            for (uint32_t P = 0; P != Count; ++P) {
              SplitPrimitiveAdjacency Split = splitStripPrimitiveAdjacency(
                  PrimitiveTopology::LineStripWithAdjacency, Window, P);
              Out.push_back({Split.Primitive[0], Split.Primitive[1]});
            }
          };
      if (RestartEnabled) {
        uint32_t SegStart = 0;
        for (uint32_t J = 0; J != PerInstance; ++J) {
          if (!IsRestart[J])
            continue;
          emitCoreLineStripSegment(SegStart, J, LineIndices);
          SegStart = J + 1;
        }
        emitCoreLineStripSegment(SegStart, PerInstance, LineIndices);
      } else {
        emitCoreLineStripSegment(0, PerInstance, LineIndices);
      }
    }

    // --- Fetch/convert vertex attributes into the vertex-input block. ---
    Expected<StageStorage> VSInput =
        buildStageStorage(VSSigValue, SignatureDirection::Input, Total);
    if (!VSInput)
      return VSInput.takeError();
    for (const SignatureElement &Elt : VSSigValue.Elements) {
      if (Elt.Direction != SignatureDirection::Input ||
          Elt.SystemValue != SignatureSystemValue::None)
        continue;
      if (!Elt.Location)
        return createStringError(inconvertibleErrorCode(),
                                 "vertex input element %u has no location "
                                 "to bind a vertex buffer attribute",
                                 Elt.ElementID);
      // A matrix vertex *attribute* is bound as one
      // `VkVertexInputAttributeDescription` per row/column, at
      // consecutive locations starting at `*Elt.Location` (Vulkan's own
      // convention for a mat*-typed vertex input, mirrored by every
      // upstream frontend that splits a matrix input parameter into
      // per-row/per-column signature elements) -- unlike a matrix
      // varying/`Output`, which this executor's `StageStorage`/
      // `readRaw`/`writeRaw` already supported directly via `Row` before
      // this fix. Look up and fetch each row's own bound attribute
      // separately below, writing each into its own `Row` slot of the
      // same `Elt.ElementID`.
      for (uint32_t Row = 0; Row != Elt.RowCount; ++Row) {
        uint32_t RowLocation = *Elt.Location + Row;
        const VertexBufferBinding *Binding = nullptr;
        const VertexAttribute *Attr = nullptr;
        for (const VertexBufferBinding &VB : Draw.VertexBuffers)
          for (const VertexAttribute &A : VB.Attributes)
            if (A.Location == RowLocation) {
              Binding = &VB;
              Attr = &A;
            }
        if (!Binding)
          return createStringError(inconvertibleErrorCode(),
                                   "vertex input location %u has no bound "
                                   "vertex buffer attribute",
                                   RowLocation);

        for (uint32_t Flat = 0; Flat != Total; ++Flat) {
          // A restart-marker index fetches no vertex at all (its lane never
          // appears in an assembled primitive below), and the raw index
          // arithmetic above is not a valid array index for it.
          if (RestartEnabled && IsRestart[Flat % PerInstance])
            continue;
          // A per-instance binding advances once per instance rather than
          // once per vertex (`VkVertexInputRate::VK_VERTEX_INPUT_RATE_
          // INSTANCE`): it is indexed by the invocation's instance index, not
          // its vertex index. (roadmap F6) `VK_KHR_vertex_attribute_divisor`
          // generalizes that one-fetch-per-instance step to one fetch every
          // `Divisor` instances (`Divisor == 1`, the default, is exactly the
          // plain per-instance case above), and `Divisor == 0`
          // (`vertexAttributeInstanceRateZeroDivisor`) is the one further
          // case where every instance reads the same vertex, at
          // `firstInstance` -- not a new fetch mechanism, just this same
          // formula's own degenerate divide-by-zero case spelled out
          // explicitly.
          uint32_t FetchIndex;
          if (!Binding->PerInstance) {
            FetchIndex = VertexIndices[Flat];
          } else if (Binding->Divisor == 0) {
            FetchIndex = Cmd.FirstInstance;
          } else {
            uint32_t FirstInstance = Cmd.FirstInstance;
            FetchIndex =
                FirstInstance + (Invocations[Flat].InstanceID - FirstInstance) /
                                    Binding->Divisor;
          }
          uint64_t SrcOff =
              (uint64_t)Binding->Stride * FetchIndex + Attr->Offset;
          Expected<AttributeFetchLayout> FetchLayout =
              Attr->MaxChannels ? attributeFetchLayout(Attr->Format)
                                : Expected<AttributeFetchLayout>(
                                      AttributeFetchLayout{1, 1, 0});
          if (!FetchLayout)
            return FetchLayout.takeError();
          FetchLayout->ChannelCount =
              std::min(FetchLayout->ChannelCount, Attr->MaxChannels);
          // (roadmap F10) `VkPipelineRobustnessCreateInfo::vertexInputs` /
          // `robustBufferAccess` (unconditionally on, see
          // `PhysicalDeviceInfo.cpp`'s own comment): an out-of-bounds vertex
          // attribute read must return zero per component -- like the
          // descriptor-bound helper path's own "For a vector access the check
          // is per-component" convention ("Bounds checking" in
          // FeMeCPUDesign.md) -- rather than fail the whole draw. Only the
          // components that actually fit within `Binding->Data` are decoded;
          // `Bits` is already zero-initialized for the rest. `AvailableFetches`
          // counts whole `FetchByteSize`-byte reads available (roadmap H8h: a
          // packed format's single fetch is available in full or not at all,
          // never partially per component -- this generalizes the pre-H8h
          // one-fetch-per-component arithmetic, since `ComponentsPerFetch == 1`
          // there makes `AvailableFetches * ComponentsPerFetch` identical to
          // the old `AvailableBytes / CompByteSize` formula).
          //
          // (roadmap L79) `FormatComponents` additionally caps how many
          // components are ever decoded *from memory* by the bound attribute
          // format's own real channel count, distinct from the buffer-bounds
          // cap below: a shader declaring more components than the format
          // itself supplies (e.g. `float4 position` bound to an
          // `R32G32_FLOAT` attribute) must not read the next fetch's worth of
          // bytes as if they belonged to this component -- that would read
          // into the *next* vertex's own data whenever the format's real
          // width is narrower than the shader's declared width, which was
          // this row's own reported bug. Any shader-declared component
          // beyond `FormatComponents` is defaulted below instead, per the
          // standard HLSL/Vulkan convention (0 for a missing X/Y/Z, 1 for a
          // missing W) -- distinct from, and applied after, the
          // buffer-bounds robustness zero-fill above, which still applies
          // unchanged to any component within the format's own channel count
          // that the actual bound buffer's real length happens to cut short.
          //
          // (roadmap L278) `Elt.FirstComponent` shifts which of the bound
          // attribute's own channels this element's `WantComponents` values
          // start at -- nonzero for a `component`-decorated shader input
          // that only covers a sub-range of a wider attribute (see
          // `decodeAttribute`'s own comment). Both the format's real
          // channel-count cap and the buffer-bounds availability cap below
          // are therefore computed relative to `Elt.FirstComponent`, not
          // from channel 0.
          uint32_t FormatComponents =
              Elt.FirstComponent >= FetchLayout->ChannelCount
                  ? 0
                  : std::min(Elt.ComponentCount,
                             FetchLayout->ChannelCount - Elt.FirstComponent);
          uint64_t AvailableBytes =
              SrcOff < Binding->Data.size() ? Binding->Data.size() - SrcOff : 0;
          uint64_t AvailableFetches =
              AvailableBytes / FetchLayout->FetchByteSize;
          uint64_t AvailableComponentsFromZero =
              AvailableFetches * FetchLayout->ComponentsPerFetch;
          uint64_t AvailableComponentsFromStart =
              AvailableComponentsFromZero > Elt.FirstComponent
                  ? AvailableComponentsFromZero - Elt.FirstComponent
                  : 0;
          uint32_t InBoundsComponents = static_cast<uint32_t>(
              std::min<uint64_t>(FormatComponents,
                                 AvailableComponentsFromStart));
          std::array<uint32_t, 4> Bits{};
          if (InBoundsComponents != 0) {
            if (Error E = decodeAttribute(
                    Attr->Format, Binding->Data.data() + SrcOff,
                    Elt.FirstComponent, InBoundsComponents, Elt.ComponentType,
                    Bits))
              return E;
          }
          // A component the bound format never supplies at all (as opposed
          // to one merely truncated by the robustness check above, which
          // correctly stays zero) defaults per the standard convention: 0 for
          // a missing X/Y/Z (already zero-initialized above, nothing to do)
          // and 1 for a missing W -- i.e. *absolute* component index 3.
          //
          // (roadmap L279) This must trigger whenever this element's own
          // absolute range covers component 3 but the bound format doesn't
          // reach that far -- not only when the element itself is a whole
          // vec4 read starting at component 0. A GLSL `component`-decorated
          // shader input can split a wider attribute across several
          // separately-typed variables (e.g. `440.linkage.varying`'s own
          // `..._unused` cases: a lone scalar `in0_3` declared at
          // `layout(location=L, component=3)`, landing at absolute component
          // 3 with `Elt.FirstComponent == 3`, `Elt.ComponentCount == 1`), and
          // that scalar still needs the same "format doesn't supply
          // component 3" -> "defaults to 1" treatment a whole missing-W
          // vec4 would get. The stale `Elt.ComponentCount == 4` condition
          // this replaces missed exactly this narrower-element case,
          // leaving `in0_3` incorrectly defaulted to 0 (its correct
          // zero-initialized-and-never-written value for any *other*
          // missing component) instead of the spec's 1 -- CTS's own
          // expected constants for these cases are only satisfiable with
          // `in0_3 == 1`.
          //
          // This check is intentionally keyed off `FormatComponents` (how
          // many components the bound *format* actually has), not
          // `InBoundsComponents` (how many are available given buffer
          // bounds): a component the format truly lacks defaults to 1, but
          // one merely truncated by a short buffer (format has it, the
          // buffer just doesn't reach that far) must stay 0 per the
          // existing robustness zero-fill above, unchanged.
          bool ElementCoversComponent3 =
              Elt.FirstComponent + Elt.ComponentCount > 3;
          bool FormatMissesComponent3 = Elt.FirstComponent + FormatComponents <= 3;
          if (ElementCoversComponent3 && FormatMissesComponent3) {
            if (Elt.ComponentType == SignatureComponentType::Float) {
              float One = 1.0f;
              memcpy(&Bits[3], &One, sizeof(float));
            } else {
              Bits[3] = 1u;
            }
          }
          for (uint32_t C = 0; C != Elt.ComponentCount; ++C)
            VSInput->writeRaw(Elt.ElementID, Elt.FirstComponent + C, Flat,
                              Bits[Elt.FirstComponent + C], Row);
        }
      }
    }

    Expected<StageStorage> VSOutput =
        buildStageStorage(VSSigValue, SignatureDirection::Output, Total);
    if (!VSOutput)
      return VSOutput.takeError();

    cpu::FemeStageLayout VSInLayout = VSInput->layout();
    cpu::FemeStageLayout VSOutLayout = VSOutput->layout();
    cpu::VertexResources VRes;
    VRes.ResourceHeap = Draw.Resources.ResourceHeap;
    VRes.BoundResources = Draw.Resources.BoundResources;
    VRes.BoundImages = Draw.Resources.BoundImages;
    VRes.BoundSamplers = Draw.Resources.BoundSamplers;
    VRes.ImageHeap = Draw.Resources.ImageHeap;
    VRes.SamplerHeap = Draw.Resources.SamplerHeap;
    VRes.RootConstants = Draw.Resources.RootConstants;
    VRes.RayContext = Draw.Resources.RayContext;
    VRes.Materialized = Draw.Resources.Materialized;
    VRes.InputLayout = &VSInLayout;
    VRes.Inputs = VSInput->Data.data();
    VRes.OutputLayout = &VSOutLayout;
    VRes.Outputs = VSOutput->Data.data();
    VRes.Invocations = Invocations;
    cpu::PreparedVertexBatch PVB = cpu::PreparedVertexBatch::create(
        Pipeline.getVertexStage().getResourceInfo(), VRes);
    if (Error E = Pipeline.getVertexStage().invokeVertices(PVB))
      return E;

    // --- Transform feedback capture (roadmap H21c/H21e). ---
    //
    // `VK_EXT_transform_feedback` captures the output of the last vertex-
    // processing stage before rasterization; scoped here to a
    // tessellation-free pipeline's own direct `VSOutput` when it has no
    // geometry stage either (a geometry stage's own merged stream output
    // is captured separately below, once it exists -- roadmap H21e).
    // `Draw.XfbBuffers` is empty unless a `vkCmdBeginTransformFeedbackEXT`
    // scope is currently active (`CommandBuffer.cpp`'s `runDraw`), so this
    // is a no-op for every draw before this row, and any non-XFB draw
    // after it.
    if (!Draw.XfbBuffers.empty() && !Pipeline.hasTessellationStages() &&
        !Pipeline.hasGeometryStages()) {
      llvm::SmallVector<const SignatureElement *, 8> VSOutputElements;
      for (const SignatureElement &Elt : VSSigValue.Elements)
        VSOutputElements.push_back(&Elt);
      // (Roadmap L419(n)) `VK_EXT_transform_feedback` captures one record
      // per *assembled input-assembly primitive's* vertex, not one per
      // raw vertex-shader invocation: for `PointList` (every invocation
      // is its own primitive) and every `List`-style topology (raw
      // invocation order already matches primitive-vertex order, 1:1,
      // with no duplication or filtering), the plain sequential range
      // below is already correct and identical to the prior behavior.
      // For `Strip`/`Fan` topologies, a shared vertex is duplicated once
      // per primitive it belongs to, and for a `*WithAdjacency` topology
      // with no bound geometry stage to consume them, the adjacency-only
      // vertices are dropped entirely -- both exactly what flattening
      // this same draw's own `TriIndices`/`LineIndices` primitive
      // assembly (built above, before this draw's vertex-attribute
      // fetch, for exactly this reuse) produces, biased the same way
      // `AbsTriIndices`/`AbsLineIndices` below bias them per instance.
      llvm::SmallVector<uint32_t, 16> XfbFlatIndices;
      if (TriIndices.empty() && LineIndices.empty()) {
        XfbFlatIndices.reserve(Total);
        for (uint32_t Flat = 0; Flat != Total; ++Flat)
          XfbFlatIndices.push_back(Flat);
      } else {
        XfbFlatIndices.reserve((TriIndices.size() * 3 + LineIndices.size() * 2) *
                               Cmd.InstanceCount);
        for (uint32_t Inst = 0; Inst != Cmd.InstanceCount; ++Inst) {
          uint32_t Base = Inst * PerInstance;
          for (std::array<uint32_t, 3> T : TriIndices) {
            XfbFlatIndices.push_back(Base + T[0]);
            XfbFlatIndices.push_back(Base + T[1]);
            XfbFlatIndices.push_back(Base + T[2]);
          }
          for (std::array<uint32_t, 2> L : LineIndices) {
            XfbFlatIndices.push_back(Base + L[0]);
            XfbFlatIndices.push_back(Base + L[1]);
          }
        }
      }
      captureTransformFeedback(VSOutputElements, *VSOutput, XfbFlatIndices,
                               Draw);
    }
    // Direct3D stream output without a geometry stage captures stream 0
    // from the vertex stage's assembled primitives, instance by instance.
    if (Draw.D3DStreamOutput && !Pipeline.hasTessellationStages() &&
        !Pipeline.hasGeometryStages()) {
      llvm::SmallVector<uint32_t, 16> SOVertices;
      uint32_t SOVerticesPerPrimitive = 1;
      for (uint32_t Inst = 0; Inst != Cmd.InstanceCount; ++Inst) {
        uint32_t Base = Inst * PerInstance;
        if (RasterClass == RasterPrimitiveClass::Triangle) {
          SOVerticesPerPrimitive = 3;
          for (std::array<uint32_t, 3> T : TriIndices)
            SOVertices.append({Base + T[0], Base + T[1], Base + T[2]});
        } else if (RasterClass == RasterPrimitiveClass::Line) {
          SOVerticesPerPrimitive = 2;
          for (std::array<uint32_t, 2> L : LineIndices)
            SOVertices.append({Base + L[0], Base + L[1]});
        } else {
          for (uint32_t J = 0; J != PerInstance; ++J)
            if (!D3DCut || !IsRestart[J])
              SOVertices.push_back(Base + J);
        }
      }
      captureD3DStreamOutput(Draw, 0, *VSOutput, SOVertices,
                             SOVerticesPerPrimitive);
    }

    // --- Tessellation (roadmap H4). ---
    //
    // Each patch of the patch-list draw is run through its own
    // hull/patch-constant/tessellator/domain chain
    // (`feme::runPatchPipeline`), and every patch's domain-stage
    // output is concatenated into one flat block whose invocation indices
    // the assembled `TessTris`/`TessLines` below already refer to
    // absolutely -- instancing folded in, since a patch's tessellation
    // factors are computed from its own instance's control points and so
    // two instances of the same patch need not produce the same number of
    // domain points at all.
    //
    // `RasterOut` is what everything downstream (clipping, the viewport
    // transform, the interpolator) reads: the domain stage's own outputs
    // when tessellating, the vertex stage's otherwise.
    const StageStorage *RasterOut = &*VSOutput;
    StageStorage TessOutput;
    SmallVector<std::array<uint32_t, 3>, 8> TessTris;
    SmallVector<std::array<uint32_t, 2>, 8> TessLines;
    // (Roadmap L419(j)) Parallel to `TessTris`/`TessLines`: the source
    // patch's own `SV_PrimitiveID` (see `PatchPrimitiveIDs` above) for
    // each tessellator-emitted triangle/line, so a geometry stage
    // downstream of tessellation can give its `gl_PrimitiveIDIn` the
    // same value for every primitive one patch generates -- per the
    // Vulkan/GLSL spec, when geometry shading follows tessellation the
    // primitive ID is the *patch* ordinal, not a running count of
    // emitted primitives (contrast the ordinary non-tessellated
    // geometry-input case below, which *is* numbered by running count).
    SmallVector<uint32_t, 8> TessTriPatchIDs;
    SmallVector<uint32_t, 8> TessLinePatchIDs;
    // The pixel-stage SV_PrimitiveID of each tessellated primitive, in
    // rasterization order; only populated under `D3DReference`.
    SmallVector<uint32_t, 8> TessRasterPrimitiveIDs;
    if (TessLink) {
      const TessellationState &Tess = Pipeline.getTessellationState();
      if (Tess.InputControlPointCount == 0)
        return createStringError(
            inconvertibleErrorCode(),
            "a patch-list draw requires a non-zero patch control point "
            "count, got 0");
      // (Roadmap L332) The spec permits a patch-list draw's vertex count
      // to not be an exact multiple of the pipeline's control point
      // count: any trailing incomplete patch is simply discarded, not an
      // error. Integer division below already drops that remainder.
      PatchPipelineStages Stages{Pipeline.getHullStage(),
                                 Pipeline.getPatchConstantStage(),
                                 Pipeline.getDomainStage()};
      PatchStageResources PatchResources{Draw.HullResources,
                                         Draw.PatchConstantResources,
                                         Draw.DomainResources};
      uint32_t PatchesPerInstance = PerInstance / Tess.InputControlPointCount;
      std::vector<PatchPipelineResult> Patches;
      SmallVector<uint32_t, 8> PatchBases;
      // (Roadmap L419(j)) Parallel to `Patches`/`PatchBases`: the exact
      // `P` passed to `runPatchPipeline` below for each patch, i.e. the
      // same value the TCS/TES saw as their own `SV_PrimitiveID`/
      // `gl_PrimitiveID`. A geometry stage downstream of tessellation
      // needs this same per-*patch* value for its own `gl_PrimitiveIDIn`
      // (every primitive the tessellator emits from one patch shares that
      // patch's ID -- see the comment where `TessTriPatchIDs`/
      // `TessLinePatchIDs` are populated below), not a running count of
      // emitted primitives the way an ordinary (non-tessellated)
      // geometry-shader input is numbered.
      SmallVector<uint32_t, 8> PatchPrimitiveIDs;
      SmallVector<uint32_t, 8> ControlPointInvocations;
      uint32_t TotalPoints = 0;
      for (uint32_t Inst = 0; Inst != Cmd.InstanceCount; ++Inst) {
        for (uint32_t P = 0; P != PatchesPerInstance; ++P) {
          ControlPointInvocations.clear();
          for (uint32_t C = 0; C != Tess.InputControlPointCount; ++C)
            ControlPointInvocations.push_back(
                Inst * PerInstance + P * Tess.InputControlPointCount + C);
          // (Roadmap L82) `P` is this patch's own index within the
          // instance -- its `SV_PrimitiveID`/`gl_PrimitiveID` -- passed
          // through so the hull/patch-constant phases can source that
          // system value from the invocation record rather than from
          // (nonexistent) per-control-point storage. (Roadmap H51/L109)
          // `Draw.ViewIndex` is passed the same way for `gl_ViewIndex`,
          // substituted for the device index (roadmap L110) when this
          // pipeline's own pre-rasterization stage group requested it.
          Expected<PatchPipelineResult> Patch = runPatchPipeline(
              Stages, *TessLink, Tess, *VSOutput, ControlPointInvocations,
              &Draw.Resources, P,
              Pipeline.getPreRasterViewIndexIsDeviceIndex() ? 0
                                                            : Draw.ViewIndex,
              &PatchResources);
          if (!Patch)
            return Patch.takeError();
          PatchBases.push_back(TotalPoints);
          PatchPrimitiveIDs.push_back(P);
          TotalPoints +=
              static_cast<uint32_t>(Patch->Tessellated.Points.size());
          Patches.push_back(std::move(*Patch));
        }
      }
      // (roadmap H9) Every patch is one input-assembly primitive (the
      // patch list is what IA hands the tessellator) and one
      // tessellation-control-shader patch; `TotalPoints` (every patch's
      // own domain-stage output point count, already summed across every
      // instance above) is exactly the tessellation-evaluation-shader
      // invocation count.
      if (Draw.Stats) {
        uint64_t TotalPatches =
            static_cast<uint64_t>(PatchesPerInstance) * Cmd.InstanceCount;
        // D3D shades every vertex of every tessellated primitive, without
        // reuse between primitives sharing a domain point.
        uint64_t DomainInvocations = TotalPoints;
        if (Pipeline.getDirect3DRasterization()) {
          DomainInvocations = 0;
          for (const PatchPipelineResult &Patch : Patches)
            DomainInvocations += Patch.Tessellated.Indices.empty()
                                     ? Patch.Tessellated.Points.size()
                                     : Patch.Tessellated.Indices.size();
        }
        Draw.Stats->InputAssemblyPrimitives += TotalPatches;
        Draw.Stats->TessControlShaderPatches += TotalPatches;
        Draw.Stats->TessEvalShaderInvocations += DomainInvocations;
      }

      Expected<StageStorage> Flat = buildStageStorage(
          TessLink->DomainSig, SignatureDirection::Output, TotalPoints);
      if (!Flat)
        return Flat.takeError();
      TessOutput = std::move(*Flat);
      for (size_t I = 0; I != Patches.size(); ++I) {
        // A patch the tessellator culled entirely still carries a
        // minimally-sized (one-invocation) output block rather than an
        // empty one, so guard on its own point count rather than on that
        // block's invocation count.
        if (Patches[I].Tessellated.Points.empty())
          continue;
        appendStageInvocations(Patches[I].DomainOutputs, TessOutput,
                               PatchBases[I]);
        uint32_t Base = PatchBases[I];
        ArrayRef<uint32_t> Indices = Patches[I].Tessellated.Indices;
        // Direct3D numbers a geometry stage's tessellated input primitives
        // by patch ID plus the primitive's index within its patch, while a
        // pixel stage without a geometry stage sees the patch ID itself.
        uint32_t PatchID = PatchPrimitiveIDs[I];
        if (Tess.OutputPrimitive == TessOutputPrimitive::Line) {
          for (size_t K = 0; K + 2 <= Indices.size(); K += 2) {
            TessLines.push_back({Base + Indices[K], Base + Indices[K + 1]});
            TessLinePatchIDs.push_back(
                Tess.D3DReference ? PatchID + static_cast<uint32_t>(K / 2)
                                  : PatchID);
            if (Tess.D3DReference)
              TessRasterPrimitiveIDs.push_back(PatchID);
          }
        } else if (Tess.OutputPrimitive != TessOutputPrimitive::Point) {
          for (size_t K = 0; K + 3 <= Indices.size(); K += 3) {
            TessTris.push_back({Base + Indices[K], Base + Indices[K + 1],
                                Base + Indices[K + 2]});
            TessTriPatchIDs.push_back(
                Tess.D3DReference ? PatchID + static_cast<uint32_t>(K / 3)
                                  : PatchID);
            if (Tess.D3DReference)
              TessRasterPrimitiveIDs.push_back(PatchID);
          }
        } else if (Tess.D3DReference) {
          TessRasterPrimitiveIDs.append(Patches[I].Tessellated.Points.size(),
                                        PatchID);
        }
      }
      RasterOut = &TessOutput;

      // (Roadmap L419(o)) A tessellating pipeline's own last pre-
      // rasterization-stage output -- the domain stage's `TessOutput`
      // just built above -- is also eligible for XFB capture, exactly
      // like `VSOutput` is for a non-tessellating, non-geometry
      // pipeline's own capture call above this whole tessellation block
      // (gated off via `!Pipeline.hasTessellationStages()` specifically
      // to defer to here instead). `TessTris`/`TessLines` already give
      // the tessellator's own assembled-primitive source-row sequence,
      // already absolute across every instance/patch (unlike the
      // non-tessellated `TriIndices`/`LineIndices` above, which are
      // per-instance templates `AbsTriIndices`/`AbsLineIndices` below
      // bias by `Inst * PerInstance`), so this capture reads them
      // directly instead of re-deriving `AbsTriIndices`/`AbsLineIndices`
      // itself. Unlike the IA-level `Strip`/`Fan` topologies the
      // non-tessellated capture above must de-duplicate, the
      // tessellator's own connectivity is always already a flat
      // triangle/line list (no shared-vertex primitive assembly), so
      // each `TessTris`/`TessLines` entry's indices are used directly,
      // with no per-instance bias needed. A `Point`-output-primitive
      // domain stage populates neither list at all (mirroring a
      // `PointList`-topology draw's own `TriIndices`/`LineIndices`),
      // so that case falls back to the same trivial sequential range
      // the non-tessellated capture above uses for the same reason.
      if (!Draw.XfbBuffers.empty() && !Pipeline.hasGeometryStages()) {
        llvm::SmallVector<const SignatureElement *, 8> DomainOutputElements;
        for (const SignatureElement &Elt : TessLink->DomainSig.Elements)
          DomainOutputElements.push_back(&Elt);
        llvm::SmallVector<uint32_t, 16> XfbFlatIndices;
        if (TessTris.empty() && TessLines.empty()) {
          XfbFlatIndices = makeSequentialXfbIndices(TotalPoints);
        } else {
          XfbFlatIndices.reserve(TessTris.size() * 3 + TessLines.size() * 2);
          for (std::array<uint32_t, 3> T : TessTris) {
            XfbFlatIndices.push_back(T[0]);
            XfbFlatIndices.push_back(T[1]);
            XfbFlatIndices.push_back(T[2]);
          }
          for (std::array<uint32_t, 2> L : TessLines) {
            XfbFlatIndices.push_back(L[0]);
            XfbFlatIndices.push_back(L[1]);
          }
        }
        captureTransformFeedback(DomainOutputElements, TessOutput,
                                 XfbFlatIndices, Draw);
      }
      // Direct3D stream output without a geometry stage captures the
      // domain stage's tessellated primitives in tessellator order.
      if (Draw.D3DStreamOutput && !Pipeline.hasGeometryStages()) {
        llvm::SmallVector<uint32_t, 16> SOVertices;
        uint32_t SOVerticesPerPrimitive = 1;
        if (Tess.OutputPrimitive == TessOutputPrimitive::Line) {
          SOVerticesPerPrimitive = 2;
          for (std::array<uint32_t, 2> L : TessLines)
            SOVertices.append({L[0], L[1]});
        } else if (Tess.OutputPrimitive == TessOutputPrimitive::Point) {
          for (uint32_t J = 0; J != TotalPoints; ++J)
            SOVertices.push_back(J);
        } else {
          SOVerticesPerPrimitive = 3;
          for (std::array<uint32_t, 3> T : TessTris)
            SOVertices.append({T[0], T[1], T[2]});
        }
        captureD3DStreamOutput(Draw, 0, TessOutput, SOVertices,
                               SOVerticesPerPrimitive);
      }
    }

    // --- Clip, viewport-transform, cull. --- (TriIndices/LineIndices were
    // assembled earlier, before vertex-attribute fetch, so the
    // transform-feedback capture above could reuse them.)
    // (roadmap H4) The primitive index lists everything below actually
    // rasterizes, in absolute (already instance-offset) invocation
    // indices: the topology-assembled per-instance lists above biased by
    // each instance's own base invocation, or the tessellator's own
    // connectivity, which spans every instance already -- each patch
    // produced its own point count, so a tessellated draw has no single
    // per-instance stride to bias by.
    SmallVector<std::array<uint32_t, 3>, 8> AbsTriIndices;
    SmallVector<std::array<uint32_t, 2>, 8> AbsLineIndices;
    // (Roadmap L419(j)) Parallel to `AbsTriIndices`/`AbsLineIndices`, but
    // only ever populated in the `TessLink` branch below -- see
    // `TessTriPatchIDs`/`TessLinePatchIDs`'s own comment above for why a
    // tessellated draw's geometry-stage `gl_PrimitiveIDIn` needs this
    // instead of a running count.
    SmallVector<uint32_t, 8> AbsTriPatchIDs;
    SmallVector<uint32_t, 8> AbsLinePatchIDs;
    if (TessLink) {
      AbsTriIndices = std::move(TessTris);
      AbsLineIndices = std::move(TessLines);
      AbsTriPatchIDs = std::move(TessTriPatchIDs);
      AbsLinePatchIDs = std::move(TessLinePatchIDs);
    } else {
      for (uint32_t Inst = 0; Inst != Cmd.InstanceCount; ++Inst) {
        uint32_t Base = Inst * PerInstance;
        for (std::array<uint32_t, 3> T : TriIndices)
          AbsTriIndices.push_back({Base + T[0], Base + T[1], Base + T[2]});
        for (std::array<uint32_t, 2> L : LineIndices)
          AbsLineIndices.push_back({Base + L[0], Base + L[1]});
      }
      // (roadmap H9) A non-tessellated draw's own input-assembly
      // primitives are exactly its topology-assembled triangles/lines
      // (a `PointList` draw assembles no `TriIndices`/`LineIndices` at
      // all -- every fetched vertex is its own point primitive instead,
      // `Total` of them).
      if (Draw.Stats)
        Draw.Stats->InputAssemblyPrimitives +=
            AbsTriIndices.size() + AbsLineIndices.size() +
            (Pipeline.getTopology() == PrimitiveTopology::PointList ? Total
                                                                    : 0);
    }

    // --- Geometry stage (roadmap H5d). ---
    //
    // Assembles this draw's own input primitives (adjacency vertices
    // included, for one of the four `*WithAdjacency` topologies) out of
    // `RasterOut`'s already-instance-biased invocation positions, runs the
    // compiled geometry stage over the whole batch, and replays its flat
    // emitted-vertex/strip-boundary records back into one merged stream
    // whose own strips take over `AbsTriIndices`/`AbsLineIndices` and whose
    // own vertex storage takes over `RasterOut` -- the same "last
    // pre-rasterization stage" substitution `TessOutput`/`RasterOut` above
    // already established for tessellation.
    StageStorage GeomStreamOutput;
    if (GSSig) {
      const GeometryState &GState = Pipeline.getGeometryState();

      // Every input primitive's vertices, as absolute (already
      // instance-biased) invocation indices into `RasterOut`, in the
      // primitive's own declared `gl_in[]` vertex order -- adjacency
      // vertices interleaved back into that order, since
      // `splitListPrimitiveAdjacency`/`splitStripPrimitiveAdjacency`
      // instead return primitive/adjacent vertices grouped separately
      // (see their own comments in Pipeline.h).
      SmallVector<SmallVector<uint32_t, 6>, 8> Primitives;
      // (Roadmap L419(j)) Parallel to `Primitives`, giving each row's own
      // `gl_PrimitiveIDIn` value when it differs from that row's
      // sequential index (i.e. only when `TessLink` is set): the source
      // patch's own `SV_PrimitiveID`, copied from `AbsTriPatchIDs`/
      // `AbsLinePatchIDs` in the `Lines`/`Triangles` branches below. Left
      // empty for every other branch (point input, and the four
      // `*WithAdjacency` topologies, none of which combine with
      // tessellation), so the `PrimitiveIDs` loop further down falls back
      // to the sequential numbering those inputs actually use.
      SmallVector<uint32_t, 8> PrimitivePatchIDs;
      auto reorderAdjacency = [](const SplitPrimitiveAdjacency &Split) {
        SmallVector<uint32_t, 6> Order;
        if (Split.Adjacent.size() == 2) { // a *lines*-with-adjacency window
          Order = {Split.Adjacent[0], Split.Primitive[0], Split.Primitive[1],
                   Split.Adjacent[1]};
        } else { // a triangle-with-adjacency window
          Order = {Split.Primitive[0], Split.Adjacent[0],  Split.Primitive[1],
                   Split.Adjacent[1],  Split.Primitive[2], Split.Adjacent[2]};
        }
        return Order;
      };

      PrimitiveTopology Topology = Pipeline.getTopology();
      if (topologyHasAdjacency(Topology)) {
        bool IsStrip =
            Topology == PrimitiveTopology::LineStripWithAdjacency ||
            Topology == PrimitiveTopology::TriangleStripWithAdjacency;
        // Restart delimits an adjacency strip's own windows exactly as it
        // does every other strip topology above: each segment between
        // restart markers assembles its primitives independently, never
        // sliding an adjacency window across the boundary.
        SmallVector<std::pair<uint32_t, uint32_t>, 4> Segments;
        if (IsStrip && RestartEnabled) {
          uint32_t SegStart = 0;
          for (uint32_t J = 0; J != PerInstance; ++J) {
            if (!IsRestart[J])
              continue;
            Segments.push_back({SegStart, J});
            SegStart = J + 1;
          }
          Segments.push_back({SegStart, PerInstance});
        } else {
          Segments.push_back({0, PerInstance});
        }
        for (uint32_t Inst = 0; Inst != Cmd.InstanceCount; ++Inst) {
          uint32_t Base = Inst * PerInstance;
          if (IsStrip) {
            for (std::pair<uint32_t, uint32_t> Seg : Segments) {
              SmallVector<uint32_t, 16> Window;
              for (uint32_t J = Seg.first; J != Seg.second; ++J)
                Window.push_back(Base + J);
              uint32_t Count = getStripPrimitiveCount(
                  Topology, static_cast<uint32_t>(Window.size()));
              for (uint32_t P = 0; P != Count; ++P) {
                SmallVector<uint32_t, 6> Order = reorderAdjacency(
                    splitStripPrimitiveAdjacency(Topology, Window, P));
                // Direct3D leads odd triangles with their second vertex,
                // as it rasterizes them.
                if (D3DRaster && Order.size() == 6 && (P & 1))
                  std::rotate(Order.begin(), Order.begin() + 2, Order.end());
                Primitives.push_back(std::move(Order));
              }
            }
          } else {
            uint32_t VertsPerPrim = getListPrimitiveVertexCount(Topology);
            for (uint32_t P = 0; P + VertsPerPrim <= PerInstance;
                 P += VertsPerPrim) {
              SmallVector<uint32_t, 6> Window;
              for (uint32_t K = 0; K != VertsPerPrim; ++K)
                Window.push_back(Base + P + K);
              Primitives.push_back(reorderAdjacency(
                  splitListPrimitiveAdjacency(Topology, Window)));
            }
          }
        }
      } else if (GeomExpectedInput == GeometryInputPrimitive::Points) {
        for (uint32_t J = 0; J != RasterOut->InvocationCount; ++J)
          Primitives.push_back({J});
      } else if (GeomExpectedInput == GeometryInputPrimitive::Lines) {
        bool HavePatchIDs = TessLink && AbsLinePatchIDs.size() ==
                                            AbsLineIndices.size();
        for (size_t Idx = 0; Idx != AbsLineIndices.size(); ++Idx) {
          std::array<uint32_t, 2> Ln = AbsLineIndices[Idx];
          Primitives.push_back({Ln[0], Ln[1]});
          if (HavePatchIDs)
            PrimitivePatchIDs.push_back(AbsLinePatchIDs[Idx]);
        }
      } else { // Triangles
        bool HavePatchIDs = TessLink && AbsTriPatchIDs.size() ==
                                            AbsTriIndices.size();
        for (size_t Idx = 0; Idx != AbsTriIndices.size(); ++Idx) {
          std::array<uint32_t, 3> Tri = AbsTriIndices[Idx];
          Primitives.push_back({Tri[0], Tri[1], Tri[2]});
          if (HavePatchIDs)
            PrimitivePatchIDs.push_back(AbsTriPatchIDs[Idx]);
        }
      }

      // Every `Output`-direction element of the geometry stage's own
      // signature, split by `layout(stream=N)`: the exact flattening
      // order GeometryWrapper.cpp's `lowerGeometryStreamEmit` writes one
      // emitted vertex record's scalars in for that stream, which this
      // must mirror to read them back correctly. (Roadmap H21e) A real
      // multi-stream geometry shader may declare a different subset of
      // output elements per stream; `OutputScalarsPerVertex` -- the
      // shared per-vertex row width every stream's own `EmittedVertices`
      // records use -- is the *maximum* over every stream's own total
      // component count, exactly matching `lowerGeometryStreamEmit`'s own
      // per-stream `OutputElements` filtering.
      llvm::DenseMap<uint32_t, SmallVector<const SignatureElement *, 4>>
          GSOutputElementsByStream;
      llvm::DenseMap<uint32_t, uint32_t> ScalarsPerStream;
      // (L403) Start from whichever is larger: what the signature's own
      // output elements declare, or what `GState.StreamCount` found by
      // scanning the body's `EmitStreamVertex`/`EndStreamPrimitive` calls
      // (`ConvertSPIRVToLLVMPass.cpp`) -- a shader that emits to a stream
      // without ever writing a stream-decorated output variable (see
      // `GeometryState::StreamCount`'s own comment) would otherwise leave
      // `StreamCount` stuck below what it actually needs to be.
      uint32_t StreamCount = std::max(1u, GState.StreamCount);
      for (const SignatureElement &Elt : GSSig->Elements)
        if (Elt.Direction == SignatureDirection::Output) {
          GSOutputElementsByStream[Elt.Stream].push_back(&Elt);
          ScalarsPerStream[Elt.Stream] += Elt.ComponentCount * Elt.RowCount;
          StreamCount = std::max(StreamCount, Elt.Stream + 1);
        }
      uint32_t OutputScalarsPerVertex = 0;
      for (const auto &Entry : ScalarsPerStream)
        OutputScalarsPerVertex = std::max(OutputScalarsPerVertex, Entry.second);

      // (Roadmap H21e) Which stream rasterization/stream-output actually
      // consume: `VkPipelineRasterizationStateStreamCreateInfoEXT`'s own
      // selection (`RasterState::RasterizationStream`, `GraphicsPipeline.
      // cpp`), clamped to a stream this geometry stage's own signature
      // actually declares -- a pipeline naming a stream this shader never
      // writes rasterizes nothing from it (an empty stream) rather than
      // reading past `StreamCount`.
      uint32_t RasterizationStream =
          std::min(Pipeline.getRasterState().RasterizationStream,
                   StreamCount - 1);

      uint32_t PrimitiveCount = static_cast<uint32_t>(Primitives.size());
      // (Roadmap H5d-a) SPIR-V's `Invocations` execution mode: how many
      // times the geometry entry point runs per assembled input primitive
      // (`gl_InvocationID` ranges `[0, Invocations)`), defaulting to 1 the
      // same way `GeometryState::Invocations` itself does. Every one of a
      // primitive's `Invocations` rows below reuses that primitive's own
      // input vertex attributes (`Inputs` repeats them), but gets its own
      // `FemeGeometryInvocation` record so `gl_InvocationID` distinguishes
      // it from its siblings.
      uint32_t Invocations = std::max(GState.Invocations, 1u);
      uint32_t RowCount = PrimitiveCount * Invocations;
      // `Combined`'s own bound must be every row's own emitted-vertex
      // budget summed, not one row's alone (`GState.MaxOutputVertices` is
      // a *per-invocation* limit) -- otherwise
      // `mergeGeometryStreamsInLaneOrder`'s checked prefix sum truncates every
      // row after the first that reaches that single-row bound, silently
      // dropping every later primitive's (or, since H5d-a, later invocation's)
      // own emissions.
      GeometryStreamBuilder Combined(StreamCount,
                                     RowCount * GState.MaxOutputVertices);
      if (RowCount != 0) {
        // (roadmap H5h) Every system-value member of a geometry entry's
        // own `gl_in[]`-shaped input (except `PrimitiveID`/`InvocationID`,
        // still sourced from `FemeGeometryInvocation`) is addressed with a
        // genuinely dynamic per-vertex-in-primitive index by
        // `GeometryWrapper.cpp`'s `lowerGeometryInputLoad`, so it needs
        // real storage the same way an ordinary varying does.
        Expected<StageStorage> GSInput = buildStageStorage(
            *GSSig, SignatureDirection::Input,
            RowCount * GeomVerticesPerPrimitive,
            /*AllInputSystemValuesAreStorageBacked=*/true);
        if (!GSInput)
          return GSInput.takeError();
        SmallVector<uint32_t, 32> SourceInvocations;
        SourceInvocations.reserve(RowCount * GeomVerticesPerPrimitive);
        for (const SmallVector<uint32_t, 6> &Prim : Primitives)
          for (uint32_t Inv = 0; Inv != Invocations; ++Inv)
            for (uint32_t V : Prim)
              SourceInvocations.push_back(V);
        copyLinkedElements(*RasterOut, *GSInput, GeomInputLinks,
                           RowCount * GeomVerticesPerPrimitive,
                           SourceInvocations);

        Expected<StageStorage> GSScratch =
            buildStageStorage(*GSSig, SignatureDirection::Output, RowCount);
        if (!GSScratch)
          return GSScratch.takeError();

        std::vector<uint32_t> PrimitiveIDs(RowCount);
        std::vector<uint32_t> InvocationIDs(RowCount);
        // (Roadmap L419(j)) `PrimitivePatchIDs` is only populated (and
        // only ever the same size as `Primitives`) when this draw
        // tessellates and this stage's input came from the `Lines`/
        // `Triangles` branches above -- every other shape still gets the
        // ordinary running-count numbering `gl_PrimitiveIDIn` uses for a
        // geometry stage with no preceding tessellation.
        bool HavePatchIDs = PrimitivePatchIDs.size() == PrimitiveCount;
        // Direct3D restarts SV_PrimitiveID at each instance.
        uint32_t PrimitiveIDPeriod = PrimitiveCount;
        if (D3DRaster && !TessLink && Cmd.InstanceCount > 1 &&
            PrimitiveCount % Cmd.InstanceCount == 0)
          PrimitiveIDPeriod = PrimitiveCount / Cmd.InstanceCount;
        for (uint32_t P = 0; P != PrimitiveCount; ++P)
          for (uint32_t Inv = 0; Inv != Invocations; ++Inv) {
            uint32_t Row = P * Invocations + Inv;
            PrimitiveIDs[Row] =
                HavePatchIDs ? PrimitivePatchIDs[P] : P % PrimitiveIDPeriod;
            InvocationIDs[Row] = Inv;
          }
        std::vector<cpu::FemeGeometryInvocation> GeomInvocations =
            buildGeometryInvocations(
                PrimitiveIDs, InvocationIDs,
                // (roadmap L110) Same pre-rasterization-group device-index
                // substitution as the vertex/patch-pipeline sites above.
                Pipeline.getPreRasterViewIndexIsDeviceIndex() ? 0
                                                              : Draw.ViewIndex);

        std::vector<float> EmittedVertices((size_t)RowCount * StreamCount *
                                               GState.MaxOutputVertices *
                                               OutputScalarsPerVertex,
                                           0.0f);
        std::vector<uint32_t> EmittedVertexCounts(
            (size_t)RowCount * StreamCount, 0);
        std::vector<uint8_t> StripEndsAfter(
            (size_t)RowCount * StreamCount * GState.MaxOutputVertices, 0);

        cpu::FemeStageLayout GSInLayout = GSInput->layout();
        cpu::FemeStageLayout GSOutLayout = GSScratch->layout();
        cpu::GeometryResources GRes;
        const cpu::DispatchResources &GSResources =
            Draw.GeometryResources ? *Draw.GeometryResources : Draw.Resources;
        GRes.ResourceHeap = GSResources.ResourceHeap;
        GRes.BoundResources = GSResources.BoundResources;
        GRes.BoundImages = GSResources.BoundImages;
        GRes.BoundSamplers = GSResources.BoundSamplers;
        GRes.ImageHeap = GSResources.ImageHeap;
        GRes.SamplerHeap = GSResources.SamplerHeap;
        GRes.RootConstants = GSResources.RootConstants;
        GRes.RayContext = GSResources.RayContext;
        GRes.Materialized = GSResources.Materialized;
        GRes.InputLayout = &GSInLayout;
        GRes.Inputs = GSInput->Data.data();
        GRes.OutputLayout = &GSOutLayout;
        GRes.Outputs = GSScratch->Data.data();
        GRes.Invocations = GeomInvocations;
        GRes.VerticesPerPrimitive = GeomVerticesPerPrimitive;
        GRes.MaxVerticesPerStream = GState.MaxOutputVertices;
        GRes.OutputScalarsPerVertex = OutputScalarsPerVertex;
        GRes.StreamCount = StreamCount;
        GRes.EmittedVertices = EmittedVertices;
        GRes.EmittedVertexCounts = EmittedVertexCounts;
        GRes.StripEndsAfter = StripEndsAfter;
        cpu::PreparedGeometryBatch Prepared =
            cpu::PreparedGeometryBatch::create(
                Pipeline.getGeometryStage().getResourceInfo(), GRes);
        if (Error E = Pipeline.getGeometryStage().invokeGeometry(Prepared))
          return E;

        collectGeometryStreams(Prepared.args(), Combined);
      }

      // Rebuilds the merged stream's flat vertex records into a
      // `StageStorage` shaped like `GSSig`'s own outputs, so everything
      // downstream (clipping, the viewport transform, the interpolator)
      // reads it exactly as it already reads `RasterOut`. (Roadmap H21e)
      // Rasterization consumes whichever stream
      // `RasterizationStream` names, not always stream 0, and only that
      // stream's own output elements are meaningful in each record (see
      // `GSOutputElementsByStream`'s own comment above). (Roadmap H173(b))
      // Factored into a lambda since transform-feedback capture below
      // needs the exact same per-stream flattening for every stream that
      // captures to an XFB buffer, not only whichever one
      // `RasterizationStream` names.
      auto flattenStream =
          [&](uint32_t Stream) -> Expected<StageStorage> {
        llvm::ArrayRef<StreamVertex> Verts = Combined.getVertices(Stream);
        const SmallVector<const SignatureElement *, 4> &StreamElements =
            GSOutputElementsByStream[Stream];
        Expected<StageStorage> Flat = buildStageStorage(
            *GSSig, SignatureDirection::Output,
            static_cast<uint32_t>(Verts.size()));
        if (!Flat)
          return Flat.takeError();
        StageStorage Result = std::move(*Flat);
        for (uint32_t Slot = 0; Slot != Verts.size(); ++Slot) {
          const StreamVertex &Vtx = Verts[Slot];
          uint32_t Cursor = 0;
          for (const SignatureElement *Elt : StreamElements)
            for (uint32_t Row = 0; Row != Elt->RowCount; ++Row)
              for (uint32_t Comp = 0; Comp != Elt->ComponentCount; ++Comp)
                Result.writeFloat(Elt->ElementID, Elt->FirstComponent + Comp,
                                  Slot, Vtx[Cursor++], Row);
        }
        return std::move(Result);
      };
      llvm::ArrayRef<StreamVertex> MergedVerts =
          Combined.getVertices(RasterizationStream);
      const SmallVector<const SignatureElement *, 4> &RasterOutputElements =
          GSOutputElementsByStream[RasterizationStream];
      Expected<StageStorage> RasterFlat = flattenStream(RasterizationStream);
      if (!RasterFlat)
        return RasterFlat.takeError();
      GeomStreamOutput = std::move(*RasterFlat);

      // Rebuilds the primitive lists rasterization consumes from the
      // merged stream's own strips: `Points` needs none (the point
      // rasterization loop below already just iterates `RasterOut`'s
      // whole invocation range).
      AbsTriIndices.clear();
      AbsLineIndices.clear();
      switch (GState.OutputPrimitive) {
      case GeometryOutputPrimitive::Points:
        break;
      case GeometryOutputPrimitive::LineStrip:
        for (const StreamStrip &S : Combined.getStrips(RasterizationStream))
          for (uint32_t I = S.Begin; I + 2 <= S.End; ++I)
            AbsLineIndices.push_back({I, I + 1});
        break;
      case GeometryOutputPrimitive::TriangleStrip:
        for (const StreamStrip &S : Combined.getStrips(RasterizationStream)) {
          uint32_t Local = 0;
          for (uint32_t I = S.Begin; I + 3 <= S.End; ++I, ++Local)
            AbsTriIndices.push_back(
                Local % 2 == 0 ? std::array<uint32_t, 3>{I, I + 1, I + 2}
                               : std::array<uint32_t, 3>{I + 1, I, I + 2});
        }
        break;
      }
      // (roadmap H9) `RowCount` (declared above) is exactly how many
      // times the geometry entry point ran (once per assembled input
      // primitive per `Invocations`); its own emitted primitive count is
      // whatever the rebuilt `AbsTriIndices`/`AbsLineIndices` (or, for a
      // `Points`-output geometry stage, `MergedVerts` itself -- one point
      // primitive per emitted vertex) above just produced.
      if (Draw.Stats) {
        Draw.Stats->GeometryShaderInvocations += RowCount;
        Draw.Stats->GeometryShaderPrimitives +=
            GState.OutputPrimitive == GeometryOutputPrimitive::Points
                ? MergedVerts.size()
                : AbsTriIndices.size() + AbsLineIndices.size();
        // (roadmap H21d) Every other declared output stream's own
        // primitive count, for a `VK_QUERY_TYPE_PRIMITIVES_GENERATED_EXT`
        // query `vkCmdBeginQueryIndexedEXT` scoped to it (`PreparedDraw.h`'s
        // `PrimitivesGeneratedByStream` comment) -- the same per-topology
        // strip-to-primitive-count rule as `AbsTriIndices`/
        // `AbsLineIndices` above, just counted rather than materialized
        // (no rasterization ever consumes a non-`RasterizationStream`
        // stream's own indices), and keyed by stream since a query may be
        // scoped to any one of several simultaneously.
        // (L403) Every declared stream, not just ones with their own
        // output elements in the signature -- a stream used purely for a
        // `VK_EXT_primitives_generated_query` count, with no
        // stream-decorated output variable at all (see
        // `GeometryState::StreamCount`'s own comment), still has real
        // vertices/strips recorded in `Combined` by
        // `lowerGeometryStreamEmit`'s runtime `EmitStreamVertex` calls;
        // `GSOutputElementsByStream` would silently skip it.
        for (uint32_t Stream = 0; Stream < StreamCount; ++Stream) {
          if (Stream == RasterizationStream)
            continue;
          uint64_t Count = 0;
          switch (GState.OutputPrimitive) {
          case GeometryOutputPrimitive::Points:
            Count = Combined.getVertices(Stream).size();
            break;
          case GeometryOutputPrimitive::LineStrip:
            for (const StreamStrip &S : Combined.getStrips(Stream))
              Count += S.Begin + 2 <= S.End ? S.End - S.Begin - 1 : 0;
            break;
          case GeometryOutputPrimitive::TriangleStrip:
            for (const StreamStrip &S : Combined.getStrips(Stream))
              Count += S.Begin + 3 <= S.End ? S.End - S.Begin - 2 : 0;
            break;
          }
          Draw.Stats->PrimitivesGeneratedByStream[Stream] += Count;
        }
      }
      RasterOut = &GeomStreamOutput;

      // --- Transform feedback capture from the geometry stage (roadmap
      // H21e/H173(b)). ---
      //
      // Real `VK_EXT_transform_feedback`/`geometryStreams` semantics
      // capture *every* stream a shader emits to that carries an
      // `XfbBuffer`-tagged element, simultaneously and independently of
      // whichever single stream `RasterizationStream` selects for
      // rasterization (confirmed against VK-GL-CTS's own
      // `TEST_TYPE_MULTISTREAMS` geometry shader, which captures stream 0
      // to `xfb_buffer=0` and its own non-zero stream to `xfb_buffer=1`
      // in the same invocation) -- unlike the pre-H173(b) shape here,
      // which only ever captured the rasterized stream's own output,
      // silently dropping every other stream's own XFB-tagged elements.
      // `RasterizationStream`'s own already-flattened `GeomStreamOutput`
      // is reused rather than re-flattened a second time.
      if (!Draw.XfbBuffers.empty())
        for (const auto &Entry : GSOutputElementsByStream) {
          uint32_t Stream = Entry.first;
          const SmallVector<const SignatureElement *, 4> &StreamElements =
              Entry.second;
          if (!llvm::any_of(StreamElements, [](const SignatureElement *Elt) {
                return Elt->XfbBuffer.has_value();
              }))
            continue;
          if (Stream == RasterizationStream) {
            captureTransformFeedback(
                RasterOutputElements, GeomStreamOutput,
                makeSequentialXfbIndices(
                    static_cast<uint32_t>(MergedVerts.size())),
                Draw);
            continue;
          }
          Expected<StageStorage> StreamOutput = flattenStream(Stream);
          if (!StreamOutput)
            return StreamOutput.takeError();
          captureTransformFeedback(
              StreamElements, *StreamOutput,
              makeSequentialXfbIndices(
                  static_cast<uint32_t>(Combined.getVertices(Stream).size())),
              Draw);
        }

      // Direct3D stream output captures every stream's strips as lists, in
      // Direct3D's strip order: odd triangles are {n, n + 2, n + 1}.
      if (Draw.D3DStreamOutput)
        for (uint32_t Stream = 0; Stream != 4; ++Stream) {
          llvm::SmallVector<uint32_t, 16> SOVertices;
          uint32_t SOVerticesPerPrimitive = 1;
          if (Stream < StreamCount) {
            llvm::ArrayRef<StreamStrip> Strips = Combined.getStrips(Stream);
            switch (GState.OutputPrimitive) {
            case GeometryOutputPrimitive::Points:
              for (uint32_t I = 0, E = Combined.getVertices(Stream).size();
                   I != E; ++I)
                SOVertices.push_back(I);
              break;
            case GeometryOutputPrimitive::LineStrip:
              SOVerticesPerPrimitive = 2;
              for (const StreamStrip &S : Strips)
                for (uint32_t I = S.Begin; I + 2 <= S.End; ++I)
                  SOVertices.append({I, I + 1});
              break;
            case GeometryOutputPrimitive::TriangleStrip:
              SOVerticesPerPrimitive = 3;
              for (const StreamStrip &S : Strips)
                for (uint32_t I = S.Begin; I + 3 <= S.End; ++I) {
                  if ((I - S.Begin) % 2 == 0)
                    SOVertices.append({I, I + 1, I + 2});
                  else
                    SOVertices.append({I, I + 2, I + 1});
                }
              break;
            }
          }
          if (SOVertices.empty() || Stream == RasterizationStream) {
            captureD3DStreamOutput(Draw, Stream, GeomStreamOutput, SOVertices,
                                   SOVerticesPerPrimitive);
            continue;
          }
          Expected<StageStorage> StreamOutput = flattenStream(Stream);
          if (!StreamOutput)
            return StreamOutput.takeError();
          captureD3DStreamOutput(Draw, Stream, *StreamOutput, SOVertices,
                                 SOVerticesPerPrimitive);
        }
    }


    uint32_t FallbackPrimitiveIDPeriod = 0;
    if (!TessLink && !GSSig) {
      if (RasterClass == RasterPrimitiveClass::Point)
        FallbackPrimitiveIDPeriod = PerInstance;
      else if (RasterClass == RasterPrimitiveClass::Line)
        FallbackPrimitiveIDPeriod = static_cast<uint32_t>(LineIndices.size());
      else
        FallbackPrimitiveIDPeriod = static_cast<uint32_t>(TriIndices.size());
    }
    // A Direct3D cut index in a point list drops just that point.
    SmallVector<uint32_t, 8> CutPointIndices;
    if (D3DCut && !TessLink && !GSSig &&
        RasterClass == RasterPrimitiveClass::Point) {
      for (uint32_t Flat = 0; Flat != Total; ++Flat)
        if (!IsRestart[Flat % PerInstance])
          CutPointIndices.push_back(Flat);
      if (CutPointIndices.empty())
        continue;
    }
    if (Error E = RasterizePrimitives(
            *RasterOut, AbsTriIndices, AbsLineIndices, RasterClass,
            CutPointIndices, FallbackPrimitiveIDPeriod,
            GSSig ? llvm::ArrayRef<uint32_t>()
                  : llvm::ArrayRef<uint32_t>(TessRasterPrimitiveIDs)))
      return E;
  }

  // --- Multisample resolve (roadmap R33, mode plumbing roadmap L379(a)):
  // resolve every sample of each color attachment into its resolve
  // attachment, once every draw above has run. A single-sample pipeline
  // has nothing to resolve (`ResolveAttachments` is required to be empty
  // in that case by convention -- see PreparedDraw.h). Per
  // `VkRenderingAttachmentInfo`'s own spec, `resolveMode` is set
  // independently for each color attachment: `ColorResolveMode::Average`
  // (the box-filter mean this executor has always computed) is correct
  // only for non-integer formats; `ColorResolveMode::SampleZero` instead
  // copies sample 0's raw bytes verbatim, required for an integer color
  // format (where "averaging" raw integer bit patterns is not meaningful,
  // and the Vulkan spec requires SAMPLE_ZERO_BIT there), and legal for any
  // format. `Draw.ColorResolveModes` defaults every index to `Average`
  // when absent (an empty `ArrayRef`, matching an older/narrower caller
  // that never set it), preserving this resolve's pre-L379(a) behavior.
  if (!Draw.ResolveAttachments.empty()) {
    for (uint32_t AttIdx = 0; AttIdx != Draw.Attachments.size(); ++AttIdx) {
      const AttachmentView &Src = Draw.Attachments[AttIdx];
      AttachmentView &Dst = Draw.ResolveAttachments[AttIdx];
      // (roadmap L379) Not every bound color attachment resolves --
      // `resolveDrawAttachments` (`CommandBuffer.cpp`) leaves `Dst` at its
      // default-constructed, empty-`Data` state for one that is unused or
      // opted out of resolving on its own, exactly like `Src` itself for
      // an unused attachment slot. Either side being unbound means there
      // is nothing to resolve for this index.
      if (Src.Data.empty() || Dst.Data.empty())
        continue;
      bool UseSampleZero = AttIdx < Draw.ColorResolveModes.size() &&
                           Draw.ColorResolveModes[AttIdx] ==
                               ColorResolveMode::SampleZero;
      for (uint32_t Layer = 0; Layer != Src.ArrayLayers; ++Layer) {
        AttachmentView SrcLayer = sliceAttachmentLayer(Src, Layer);
        AttachmentView DstLayer = sliceAttachmentLayer(Dst, Layer);
        for (uint32_t PY = 0; PY != Src.Height; ++PY) {
          for (uint32_t PX = 0; PX != Src.Width; ++PX) {
            size_t DstOff =
                ((size_t)PY * Dst.Width + PX) * ColorElemSizes[AttIdx];
            if (UseSampleZero) {
              size_t SrcOff =
                  (((size_t)PY * Src.Width + PX) * SampleCount + 0) *
                  ColorElemSizes[AttIdx];
              std::memcpy(DstLayer.Data.data() + DstOff,
                         SrcLayer.Data.data() + SrcOff,
                         ColorElemSizes[AttIdx]);
              continue;
            }
            std::array<double, 4> Sum{};
            for (uint32_t S = 0; S != SampleCount; ++S) {
              size_t Off = (((size_t)PY * Src.Width + PX) * SampleCount + S) *
                           ColorElemSizes[AttIdx];
              std::array<double, 4> Sample{};
              if (Error E = unpackColor(SrcLayer.Format,
                                        ArrayRef(SrcLayer.Data.data() + Off,
                                                 ColorElemSizes[AttIdx]),
                                        Sample))
                return E;
              for (unsigned C = 0; C != 4; ++C)
                Sum[C] += Sample[C];
            }
            std::array<double, 4> Avg{};
            for (unsigned C = 0; C != 4; ++C)
              Avg[C] = Sum[C] / SampleCount;
            if (Error E = packClearColor(
                    DstLayer.Format, Avg,
                    MutableArrayRef(DstLayer.Data.data() + DstOff,
                                    ColorElemSizes[AttIdx])))
              return E;
          }
        }
      }
    }
  }

  // --- Depth/stencil resolve (roadmap K6): `VK_KHR_depth_stencil_resolve`'s
  // `VK_RESOLVE_MODE_SAMPLE_ZERO_BIT`, the only mode this executor
  // implements (and the only one every implementation must support) --
  // sample 0's own stored value is copied directly into the single-sample
  // resolve attachment, once every draw above has run. Unlike color's box-
  // filter average above, this reuses `readDepth`/`writeDepth`/
  // `readStencil`/`writeStencil`'s existing per-sample addressing rather
  // than a new unpack/pack path, since "copy sample 0 verbatim" needs no
  // format-specific arithmetic. Depth and stencil resolve independently
  // (one may be bound without the other, matching
  // `VkSubpassDescriptionDepthStencilResolve`'s per-aspect modes).
  if (!Draw.DepthStencilResolve.Depth.Data.empty()) {
    if (Draw.DepthStencil.Depth.Data.empty())
      return createStringError(inconvertibleErrorCode(),
                               "the draw has a depth resolve attachment but "
                               "no depth attachment to resolve from");
    const AttachmentView &Src = Draw.DepthStencil.Depth;
    AttachmentView Dst = Draw.DepthStencilResolve.Depth;
    for (uint32_t Layer = 0; Layer != Src.ArrayLayers; ++Layer) {
      AttachmentView SrcLayer = sliceAttachmentLayer(Src, Layer);
      AttachmentView DstLayer = sliceAttachmentLayer(Dst, Layer);
      for (uint32_t PY = 0; PY != Src.Height; ++PY)
        for (uint32_t PX = 0; PX != Src.Width; ++PX) {
          Expected<float> Value =
              readDepth(SrcLayer, SampleCount, PX, PY, /*Sample=*/0);
          if (!Value)
            return Value.takeError();
          if (Error E = writeDepth(DstLayer, /*SampleCount=*/1, PX, PY,
                                   /*Sample=*/0, *Value))
            return E;
        }
    }
  }
  if (!Draw.DepthStencilResolve.Stencil.Data.empty()) {
    if (Draw.DepthStencil.Stencil.Data.empty())
      return createStringError(inconvertibleErrorCode(),
                               "the draw has a stencil resolve attachment "
                               "but no stencil attachment to resolve from");
    const AttachmentView &Src = Draw.DepthStencil.Stencil;
    AttachmentView Dst = Draw.DepthStencilResolve.Stencil;
    for (uint32_t Layer = 0; Layer != Src.ArrayLayers; ++Layer) {
      AttachmentView SrcLayer = sliceAttachmentLayer(Src, Layer);
      AttachmentView DstLayer = sliceAttachmentLayer(Dst, Layer);
      for (uint32_t PY = 0; PY != Src.Height; ++PY)
        for (uint32_t PX = 0; PX != Src.Width; ++PX) {
          Expected<uint8_t> Value =
              readStencil(SrcLayer, SampleCount, PX, PY, /*Sample=*/0);
          if (!Value)
            return Value.takeError();
          if (Error E = writeStencil(DstLayer, /*SampleCount=*/1, PX, PY,
                                     /*Sample=*/0, *Value))
            return E;
        }
    }
  }

  return Error::success();
}

Error executeDraws(const GraphicsPipeline &Pipeline, const PreparedDraw &Draw,
                   uint32_t WorkerCount) {
  return executeDrawsImpl(Pipeline, Draw, WorkerCount, nullptr);
}

Error executeDraws(const GraphicsPipeline &Pipeline, const PreparedDraw &Draw,
                   ThreadPoolInterface &Pool) {
  return executeDrawsImpl(Pipeline, Draw, 1, &Pool);
}

} // namespace feme::graphics
