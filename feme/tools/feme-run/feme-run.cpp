//===- feme-run.cpp - FeMe CPU target JIT/dispatch runner ----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// feme-run is the tool described in the "Command line" section of
// feme/docs/FeMeCPUDesign.md: it JITs a raised shader and dispatches it
// against a small, textual heap description, printing the resulting heap
// contents so `lit`/`FileCheck` can assert on what a shader actually
// computes rather than only on its IR shape. See "Roadmap milestone 4":
// this is the tool that makes that distinction possible for the first
// time.
//
// The input may already be idiomatic, raised LLVM IR (`.ll`/`.bc`), a DXIL
// bitcode file, a DXIL/legacy DXBC DXContainer, or (roadmap step R10, see
// feme/docs/Roadmap.md's §2.4.2) a SPIR-V binary module: `loadModule` below
// sniffs which, and for DXIL/SPIR-V, runs the same import
// (`feme::DXILImporter`/`feme::SPIRVImporter`) + translation/raising
// `feme::Driver` runs before any target-specific lowering (see the "DXIL"
// and "SPIR-V" sections of feme/docs/Design.md) -- letting a test compile
// real HLSL through `clang`/DXIL's own backend and run the result straight
// through this tool (see feme/test/Tools/feme-run/HLSL), or assemble a
// `spirv` dialect MLIR module into SPIR-V with `feme-translate
// --serialize-spirv` and do the same. A SPIR-V-sourced module's bound
// `spirv.VulkanBuffer` storage-buffer resources are normalized directly by
// `feme::cpu::SPIRVResourceLoweringPass`, the SPIR-V counterpart to the
// DXIL side's `BoundResourceNormalizationPass`/`ResourceLoweringPass` pair
// (see that pass's own header comment for current scope); every other
// builtin/intrinsic the CPU pipeline lowers already accepts both formats'
// raised vocabulary uniformly (see e.g. `feme::cpu::SIMDizePass`'s
// `dx_thread_id`/`spv_thread_id` cases). Legacy DXBC uses DXBCImporter and
// DXSAToLLVMIRTranslator before the same DXIL raising passes.
//
// Every resource-heap/binding entry defaults to an untyped raw buffer, the
// only kind milestone 11's heap file format described; roadmap step R8
// (feme/docs/Roadmap.md, "Heap YAML kind/format/stride") adds the optional
// `kind`/`format`/`stride` keys "Descriptor formats"/"Bound-resource
// normalization" in feme/docs/FeMeCPUDesign.md's richer schema sketches, so
// a test can describe a real `structured-buffer` or `typed-buffer` (with
// its storage format) instead of hand-encoding one as an untyped raw
// buffer.
//
// Roadmap milestone 5 adds `--reference` (see
// `feme::cpu::JITOptions::Reference`): the ground truth the CFG
// restructurization test suite diffs against.
//
// Roadmap milestone 11 adds the heap YAML file's `bindings` list (see
// `BindingFile`): a shader's traditionally-bound resources
// (`feme::cpu::BoundResourceNormalizationPass` normalizes them into a
// reserved heap prefix, see "Bound-resource normalization" in
// feme/docs/FeMeCPUDesign.md) are supplied there, matched by (space,
// register); `--heap`'s pre-existing `resource-heap` list now supplies only
// the shader's *logical* dynamic heap, which `feme::cpu::JITEngine::dispatch`
// places right after that reserved prefix. This replaces the
// milestone-10-era `--dxil-bind-register-resources` testing bridge (removed
// here): every HLSL test using a traditional binding now goes through this
// common path instead.
//
// Roadmap step R8 adds `--object` (see feme/docs/Roadmap.md's §2.4.5 "An
// AOT lit recipe"): treats the input as a real, already-compiled object
// file -- the output of `feme --target=<host-triple>` -- rather than IR to
// JIT-compile, loading it with `orc::LLJIT::addObjectFile` and calling its
// `feme_cpu_entry_<name>` symbol directly through `feme::cpu::runDispatch`,
// the same dispatch loop `feme::cpu::JITEngine::dispatch` uses. This is
// what lets AOT codegen (already covered by `feme --target=<host>` CLI
// tests like feme-cpu-loop.ll, which only check the compiled object
// exports the right symbol, and by `AOTDispatchTest.cpp` in `gtest`) be
// covered by `lit` too: a real object file, executed, `FileCheck`ed the
// same way the JIT path is. Unlike the JIT path, no `ResourceInfo`/IR
// metadata survives compilation for this mode to read back, so a shader
// using a traditional binding (heap YAML `bindings`) is rejected -- only
// the logical dynamic heap (`resource-heap`) is supported.
//
// Roadmap step R31 adds the heap YAML file's `images` list (see
// `ImageEntry`): a `feme::cpu::FemeImageDescriptor` per entry, placed in the
// separate image heap `feme::cpu::DispatchResources::ImageHeap` already
// threads through both `JITEngine::dispatch` and `runDispatch` (see roadmap
// step R29's ABI fold) -- needed by every test exercising a bindless
// `feme.cpu.image.*` access (see feme/docs/Roadmap.md's §2.6.1,
// "Infrastructure prerequisites"). Image storage is mip-major, with
// physical layers inside each mip; see `ImageEntry`'s own scope note.
//
// Roadmap step R14 adds `-O` (see feme/docs/Roadmap.md's §2.2.5
// "Optimization level"): `feme::cpu::JITEngine::create` has always run
// `feme::OptimizerPipeline` on the CPU-lowered module before JIT-ing it
// (see `JITEngine.cpp`'s `toOptimizationLevel`), but at a level this tool
// never let a test pick, so nothing checked that a shader's answer stays
// the same across optimization levels. This mirrors `llc`'s own `-O`
// spelling (a single digit, `cl::Prefix`) rather than inventing a new one;
// unlike `feme`'s own `-O0`/.../`-Od` (`feme::FrontendOptions`, which
// select the *front-end* pipeline's level before any CPU-specific
// lowering runs), this level only ever applies to `JITEngine`'s
// post-CPU-lowering optimization pass, so the two are independent knobs.
//
//===----------------------------------------------------------------------===//

#include "feme/Core/Context.h"
#include "feme/Core/Module.h"
#include "feme/Import/DXBC/DXBCImporter.h"
#include "feme/Import/DXIL/DXILImporter.h"
#include "feme/Import/SPIRV/SPIRVImporter.h"
#include "feme/Target/CPU/JITEngine.h"
#include "feme/Target/CPU/ResourceHeap.h"
#include "feme/Transforms/DXIL/MetadataRaising.h"
#include "feme/Transforms/DXIL/OpRaising.h"
#include "feme/Transforms/DXIL/RootBindingPlan.h"
#include "feme/Translate/DXSA/DXSATranslator.h"
#include "feme/Translate/SPIRV/SPIRVToLLVMTranslator.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/ExecutionEngine/Orc/Mangling.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/IntrinsicsDirectX.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IRReader/IRReader.h"
#include "llvm/Support/CheckedArithmetic.h"
#include "llvm/Support/CodeGen.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/InitLLVM.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/YAMLTraits.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Triple.h"

#include <cstdint>
#include <vector>

using namespace llvm;
using namespace feme::cpu;

#ifdef FEME_RUN_HAS_FP16_BUILTINS
// Only their addresses are used here; compiler-rt supplies the half ABI.
extern "C" void __extendhfsf2();
extern "C" void __truncsfhf2();
#endif

namespace {

/// One `resource-heap`/binding-range entry in the heap YAML file (see the
/// file comment above): an untyped byte buffer, `Size` bytes, optionally
/// pre-populated with `Data` (little-endian `uint32` words, zero-padding
/// any remaining bytes), plus the storage-kind/format/stride fields roadmap
/// step R8 adds (§2.4.3 in feme/docs/Roadmap.md): `Kind` (default
/// `raw-buffer`), `Format` (meaningful only for `typed-buffer`) and
/// `Stride` (meaningful only for `structured-buffer`) -- see
/// `parseResourceKind`/`parseResourceFormat` below for the accepted
/// spellings.
struct HeapEntry {
  uint32_t Index = 0;
  uint32_t Size = 0;
  std::vector<uint32_t> Data;
  std::string Kind;
  std::string Format;
  uint32_t Stride = 0;
};

/// One `bindings` entry: the host's descriptors for a shader's
/// traditionally-bound resource, matched to a
/// `feme::cpu::ResourceInfo::BoundRanges` entry by (`Space`, `Register`) --
/// see "Bound-resource normalization" in feme/docs/FeMeCPUDesign.md.
/// `Entries`' own `index` is the array element within the binding's range,
/// not a heap index -- `feme::cpu::materializeResourceHeap` places it in
/// the reserved prefix.
struct BindingFile {
  uint32_t Space = 0;
  uint32_t Register = 0;
  std::vector<HeapEntry> Entries;
  BoundResourceNamespace Namespace = BoundResourceNamespace::Unspecified;
};

/// One `images` entry in the heap YAML file (roadmap R31, "heap YAML image
/// resource class" -- see feme/docs/Roadmap.md's §2.6.1): a
/// `feme::cpu::FemeImageDescriptor`, described the same declarative way a
/// `resource-heap`/`bindings` entry describes a `FemeDescriptor`, but placed
/// in the separate image heap the ABI already threads alongside the buffer
/// heap (see `feme::cpu::DispatchResources::ImageHeap`) rather than as a
/// `resource-heap` `kind`, since the two are distinct ABI arrays with
/// distinct descriptor shapes. `Dimension` and `Format` use the same
/// lowercase, hyphen/underscore-separated spellings as `resource-heap`'s own
/// `kind`/`format` (see `parseImageDimension`/`parseResourceFormat`).
///
/// Storage is mip-major, then layer/row/texel/sample-major. Physical
/// array/cube layers stay fixed; 3D depth shrinks per mip.
/// Multisample dimensions require one mip.
struct ImageEntry {
  uint32_t Index = 0;
  std::string Dimension;
  std::vector<uint32_t> Extent;
  std::string Format;
  uint32_t ArrayLayers = 1;
  uint32_t SampleCount = 1;
  uint32_t MipLevels = 1;
  bool Sampled = true;
  bool Storage = false;
  bool Depth = false;
  std::vector<uint32_t> Data;
};

/// One `samplers` entry (roadmap step R41): a `feme::cpu::
/// FemeSamplerDescriptor` placed in `feme::cpu::DispatchResources::
/// SamplerHeap`, the sampler-heap counterpart to `images`' `ImageEntry`
/// above -- needed by any test exercising a real `feme.cpu.image.sample*`/
/// `feme.cpu.image.samplecmp*` call rather than only the bare image side a
/// texel-fetch-only test can get away with. `MinFilter`/`MagFilter`/
/// `MipFilter`/`AddressU`/`AddressV`/`AddressW`/`CompareFunc`/
/// `ReductionMode` use the same lowercase, hyphen-separated spellings as
/// `resource-heap`'s own `kind`/`format` (see `parseSamplerFilter`/
/// `parseSamplerAddressMode`/`parseSamplerCompareFunc`/
/// `parseSamplerReductionMode`). `CompareEnable` gates whether
/// `CompareFunc` is meaningful, mirroring `FemeSamplerDescriptorFlagBits::
/// FEME_SAMPLER_COMPARE_ENABLE`'s own relationship to `Sampler::Sampler`'s
/// `VkSamplerCreateInfo::compareEnable` (`feme/lib/Vulkan/Image.cpp`).
struct SamplerEntry {
  uint32_t Index = 0;
  std::string MinFilter;
  std::string MagFilter;
  std::string MipFilter;
  std::string AddressU;
  std::string AddressV;
  std::string AddressW;
  float LodBias = 0.0f;
  float MinLod = 0.0f;
  float MaxLod = 1000.0f;
  bool CompareEnable = false;
  std::string CompareFunc;
  std::vector<float> BorderColor;
  bool AnisotropyEnable = false;
  float MaxAnisotropy = 1.0f;
  std::string ReductionMode;
  bool UnnormalizedCoordinates = false;
};

/// One `image-bindings` entry (roadmap L319): the host's descriptors for a
/// shader's traditionally-bound (register-bound, not
/// `ResourceDescriptorHeap`) sampled/storage image, matched to a
/// `feme::cpu::ResourceInfo::BoundRanges` entry (`BoundResourceClass::
/// Image`) by (`Space`, `Register`) -- the image-heap counterpart to
/// `BindingFile` above. Before this, `feme-run`'s heap YAML had no way to
/// describe a traditionally-bound image/sampler at all: `images`/
/// `samplers` only ever append to the *dynamic* heap
/// (`ResourceDescriptorHeap`/`SamplerDescriptorHeap` access), so every
/// traditionally-bound (`register(tN, spaceM)`) image/sampler handle
/// resolved to that range's zero-initialized reserved-heap prefix instead
/// of the host's real descriptor -- silently producing an all-zero sample
/// result rather than any diagnosable error.
struct ImageBindingFile {
  uint32_t Space = 0;
  uint32_t Register = 0;
  std::vector<ImageEntry> Entries;
  BoundResourceNamespace Namespace = BoundResourceNamespace::Unspecified;
};

/// The same, for a traditionally-bound sampler range
/// (`BoundResourceClass::Sampler`).
struct SamplerBindingFile {
  uint32_t Space = 0;
  uint32_t Register = 0;
  std::vector<SamplerEntry> Entries;
};

/// The whole heap YAML file's contents.
struct HeapFile {
  std::vector<uint32_t> RootConstants;
  std::vector<HeapEntry> ResourceHeap;
  std::vector<BindingFile> Bindings;
  std::vector<ImageEntry> Images;
  std::vector<SamplerEntry> Samplers;
  std::vector<ImageBindingFile> ImageBindings;
  std::vector<SamplerBindingFile> SamplerBindings;
};

} // namespace

LLVM_YAML_IS_SEQUENCE_VECTOR(HeapEntry)
LLVM_YAML_IS_SEQUENCE_VECTOR(BindingFile)
LLVM_YAML_IS_SEQUENCE_VECTOR(ImageEntry)
LLVM_YAML_IS_SEQUENCE_VECTOR(SamplerEntry)
LLVM_YAML_IS_SEQUENCE_VECTOR(ImageBindingFile)
LLVM_YAML_IS_SEQUENCE_VECTOR(SamplerBindingFile)

namespace llvm::yaml {
/// A `std::vector<uint32_t>` sequence: `LLVM_YAML_IS_SEQUENCE_VECTOR`
/// rejects fundamental element types (see its own comment), so this is
/// spelled out directly instead.
template <> struct SequenceTraits<std::vector<uint32_t>> {
  static size_t size(IO &Io, std::vector<uint32_t> &Seq) { return Seq.size(); }
  static uint32_t &element(IO &Io, std::vector<uint32_t> &Seq, size_t Index) {
    if (Index >= Seq.size())
      Seq.resize(Index + 1);
    return Seq[Index];
  }
};

/// A `std::vector<float>` sequence (`SamplerEntry::BorderColor`): same
/// fundamental-element-type workaround as `std::vector<uint32_t>` above.
template <> struct SequenceTraits<std::vector<float>> {
  static size_t size(IO &Io, std::vector<float> &Seq) { return Seq.size(); }
  static float &element(IO &Io, std::vector<float> &Seq, size_t Index) {
    if (Index >= Seq.size())
      Seq.resize(Index + 1);
    return Seq[Index];
  }
};
} // namespace llvm::yaml

namespace llvm::yaml {
template <> struct ScalarEnumerationTraits<BoundResourceNamespace> {
  static void enumeration(IO &Io, BoundResourceNamespace &Namespace) {
    Io.enumCase(Namespace, "unspecified", BoundResourceNamespace::Unspecified);
    Io.enumCase(Namespace, "srv", BoundResourceNamespace::SRV);
    Io.enumCase(Namespace, "uav", BoundResourceNamespace::UAV);
    Io.enumCase(Namespace, "cbv", BoundResourceNamespace::CBV);
  }
};

template <> struct MappingTraits<HeapEntry> {
  static void mapping(IO &Io, HeapEntry &Entry) {
    Io.mapRequired("index", Entry.Index);
    Io.mapOptional("size", Entry.Size, 0u);
    Io.mapOptional("data", Entry.Data);
    Io.mapOptional("kind", Entry.Kind);
    Io.mapOptional("format", Entry.Format);
    Io.mapOptional("stride", Entry.Stride, 0u);
  }
};

template <> struct MappingTraits<BindingFile> {
  static void mapping(IO &Io, BindingFile &Binding) {
    Io.mapRequired("space", Binding.Space);
    Io.mapRequired("register", Binding.Register);
    Io.mapOptional("entries", Binding.Entries);
    Io.mapOptional("register-class", Binding.Namespace,
                   BoundResourceNamespace::Unspecified);
  }
};

template <> struct MappingTraits<ImageEntry> {
  static void mapping(IO &Io, ImageEntry &Entry) {
    Io.mapRequired("index", Entry.Index);
    Io.mapOptional("dimension", Entry.Dimension);
    Io.mapOptional("extent", Entry.Extent);
    Io.mapOptional("format", Entry.Format);
    Io.mapOptional("array-layers", Entry.ArrayLayers, 1u);
    Io.mapOptional("sample-count", Entry.SampleCount, 1u);
    Io.mapOptional("mip-levels", Entry.MipLevels, 1u);
    Io.mapOptional("sampled", Entry.Sampled, true);
    Io.mapOptional("storage", Entry.Storage, false);
    Io.mapOptional("depth", Entry.Depth, false);
    Io.mapOptional("data", Entry.Data);
  }
};

template <> struct MappingTraits<SamplerEntry> {
  static void mapping(IO &Io, SamplerEntry &Entry) {
    Io.mapRequired("index", Entry.Index);
    Io.mapOptional("min-filter", Entry.MinFilter);
    Io.mapOptional("mag-filter", Entry.MagFilter);
    Io.mapOptional("mip-filter", Entry.MipFilter);
    Io.mapOptional("address-u", Entry.AddressU);
    Io.mapOptional("address-v", Entry.AddressV);
    Io.mapOptional("address-w", Entry.AddressW);
    Io.mapOptional("lod-bias", Entry.LodBias, 0.0f);
    Io.mapOptional("min-lod", Entry.MinLod, 0.0f);
    Io.mapOptional("max-lod", Entry.MaxLod, 1000.0f);
    Io.mapOptional("compare-enable", Entry.CompareEnable, false);
    Io.mapOptional("compare-func", Entry.CompareFunc);
    Io.mapOptional("border-color", Entry.BorderColor);
    Io.mapOptional("anisotropy-enable", Entry.AnisotropyEnable, false);
    Io.mapOptional("max-anisotropy", Entry.MaxAnisotropy, 1.0f);
    Io.mapOptional("reduction-mode", Entry.ReductionMode);
    Io.mapOptional("unnormalized-coordinates", Entry.UnnormalizedCoordinates,
                   false);
  }
};

template <> struct MappingTraits<ImageBindingFile> {
  static void mapping(IO &Io, ImageBindingFile &Binding) {
    Io.mapRequired("space", Binding.Space);
    Io.mapRequired("register", Binding.Register);
    Io.mapOptional("entries", Binding.Entries);
    Io.mapOptional("register-class", Binding.Namespace,
                   BoundResourceNamespace::Unspecified);
  }
};

template <> struct MappingTraits<SamplerBindingFile> {
  static void mapping(IO &Io, SamplerBindingFile &Binding) {
    Io.mapRequired("space", Binding.Space);
    Io.mapRequired("register", Binding.Register);
    Io.mapOptional("entries", Binding.Entries);
  }
};

template <> struct MappingTraits<HeapFile> {
  static void mapping(IO &Io, HeapFile &File) {
    Io.mapOptional("root-constants", File.RootConstants);
    Io.mapOptional("resource-heap", File.ResourceHeap);
    Io.mapOptional("bindings", File.Bindings);
    Io.mapOptional("images", File.Images);
    Io.mapOptional("samplers", File.Samplers);
    Io.mapOptional("image-bindings", File.ImageBindings);
    Io.mapOptional("sampler-bindings", File.SamplerBindings);
  }
};
} // namespace llvm::yaml

namespace {

/// Reads and parses \p Filename as a heap YAML file (see the file comment
/// above), returning its contents or an `Error` on a read/parse failure.
Expected<HeapFile> readHeapFile(StringRef Filename) {
  ErrorOr<std::unique_ptr<MemoryBuffer>> BufOrErr =
      MemoryBuffer::getFile(Filename);
  if (std::error_code EC = BufOrErr.getError())
    return createStringError(EC, "could not open '%s': %s",
                             Filename.str().c_str(), EC.message().c_str());

  HeapFile File;
  yaml::Input Yin((*BufOrErr)->getBuffer());
  Yin >> File;
  if (Yin.error())
    return createStringError(Yin.error(), "could not parse '%s'",
                             Filename.str().c_str());
  return File;
}

/// Builds each `HeapEntry`'s backing storage (owned for the dispatch's
/// duration) and the `FemeDescriptor`s pointing at it: `Kind`/`Format`/
/// `Stride` (roadmap step R8, §2.4.3) let an entry describe a real
/// `structured-buffer`/`typed-buffer` instead of always being an
/// unstructured raw buffer (see the file comment above).
struct HeapStorage {
  // One buffer per entry, indexed the same way `Descriptors` is; kept
  // alive here since `FemeDescriptor::Data` merely points into it.
  std::vector<std::vector<uint8_t>> Buffers;
  std::vector<FemeDescriptor> Descriptors;
};

/// Parses a heap YAML entry's `kind` string into `feme::cpu::ResourceKind`,
/// defaulting an empty string to `Raw` (the only kind milestone 11's heap
/// file format described, kept as the default for backward compatibility --
/// see the file comment above). Returns an `Error` for any other,
/// unrecognized spelling.
Expected<ResourceKind> parseResourceKind(StringRef Kind) {
  if (Kind.empty() || Kind == "raw-buffer")
    return ResourceKind::Raw;
  if (Kind == "structured-buffer")
    return ResourceKind::Structured;
  if (Kind == "typed-buffer")
    return ResourceKind::Typed;
  if (Kind == "cbuffer")
    return ResourceKind::CBuffer;
  return createStringError(inconvertibleErrorCode(),
                           "unknown heap entry 'kind': '%s'",
                           Kind.str().c_str());
}

/// Parses a heap YAML entry's `format` string (meaningful only for a
/// `typed-buffer` entry) into `feme::cpu::ResourceFormat`: the lowercase,
/// underscore-separated spelling of the enumerator's own name, e.g.
/// `r32g32b32a32_float` for `ResourceFormat::R32G32B32A32_FLOAT` --
/// matching the literal spelling "Command line" in
/// feme/docs/FeMeCPUDesign.md sketches. An empty string parses as
/// `Unknown`. Returns an `Error` for any other, unrecognized spelling.
Expected<ResourceFormat> parseResourceFormat(StringRef Format) {
  ResourceFormat Result =
      StringSwitch<ResourceFormat>(Format)
          .Cases({"", "unknown"}, ResourceFormat::Unknown)
          .Case("r32_float", ResourceFormat::R32_FLOAT)
          .Case("r32g32_float", ResourceFormat::R32G32_FLOAT)
          .Case("r32g32b32_float", ResourceFormat::R32G32B32_FLOAT)
          .Case("r32g32b32a32_float", ResourceFormat::R32G32B32A32_FLOAT)
          .Case("r32_uint", ResourceFormat::R32_UINT)
          .Case("r32g32_uint", ResourceFormat::R32G32_UINT)
          .Case("r32g32b32_uint", ResourceFormat::R32G32B32_UINT)
          .Case("r32g32b32a32_uint", ResourceFormat::R32G32B32A32_UINT)
          .Case("r32_sint", ResourceFormat::R32_SINT)
          .Case("r32g32_sint", ResourceFormat::R32G32_SINT)
          .Case("r32g32b32_sint", ResourceFormat::R32G32B32_SINT)
          .Case("r32g32b32a32_sint", ResourceFormat::R32G32B32A32_SINT)
          .Case("r8g8b8a8_unorm", ResourceFormat::R8G8B8A8_UNORM)
          .Case("r8g8b8a8_snorm", ResourceFormat::R8G8B8A8_SNORM)
          .Case("r8g8b8a8_uint", ResourceFormat::R8G8B8A8_UINT)
          .Case("r8g8b8a8_sint", ResourceFormat::R8G8B8A8_SINT)
          .Case("r8g8b8a8_unorm_srgb", ResourceFormat::R8G8B8A8_UNORM_SRGB)
          .Case("b8g8r8a8_unorm", ResourceFormat::B8G8R8A8_UNORM)
          .Case("b8g8r8a8_unorm_srgb", ResourceFormat::B8G8R8A8_UNORM_SRGB)
          .Case("r16g16b16a16_float", ResourceFormat::R16G16B16A16_FLOAT)
          .Case("r16g16b16a16_unorm", ResourceFormat::R16G16B16A16_UNORM)
          .Case("r16g16b16a16_snorm", ResourceFormat::R16G16B16A16_SNORM)
          .Case("r16g16b16a16_uint", ResourceFormat::R16G16B16A16_UINT)
          .Case("r16g16b16a16_sint", ResourceFormat::R16G16B16A16_SINT)
          .Case("r11g11b10_float", ResourceFormat::R11G11B10_FLOAT)
          .Case("r10g10b10a2_unorm", ResourceFormat::R10G10B10A2_UNORM)
          .Case("r10g10b10a2_uint", ResourceFormat::R10G10B10A2_UINT)
          .Case("r10g10b10a2_snorm", ResourceFormat::R10G10B10A2_SNORM)
          .Case("r10g10b10a2_sint", ResourceFormat::R10G10B10A2_SINT)
          .Case("e5b9g9r9_ufloat", ResourceFormat::E5B9G9R9_UFLOAT)
          .Default(ResourceFormat::Unknown);
  if (Result == ResourceFormat::Unknown && !Format.empty() &&
      Format != "unknown")
    return createStringError(inconvertibleErrorCode(),
                             "unknown heap entry 'format': '%s'",
                             Format.str().c_str());
  return Result;
}

/// Builds \p Entries' backing storage the same way `buildHeapStorage`
/// builds `resource-heap`'s, densely indexed by each entry's own `index`
/// field (the array element within a `bindings` entry's range, for that
/// caller -- see `BindingFile`'s own comment).
Expected<HeapStorage> buildEntryStorage(ArrayRef<HeapEntry> Entries) {
  HeapStorage Storage;
  uint32_t MaxIndex = 0;
  for (const HeapEntry &Entry : Entries)
    MaxIndex = std::max(MaxIndex, Entry.Index);

  Storage.Buffers.resize(Entries.empty() ? 0 : MaxIndex + 1);
  Storage.Descriptors.resize(Entries.empty() ? 0 : MaxIndex + 1);

  for (const HeapEntry &Entry : Entries) {
    Expected<ResourceKind> Kind = parseResourceKind(Entry.Kind);
    if (!Kind)
      return Kind.takeError();
    Expected<ResourceFormat> Format = parseResourceFormat(Entry.Format);
    if (!Format)
      return Format.takeError();

    uint32_t ByteSize =
        std::max<uint32_t>(Entry.Size, Entry.Data.size() * sizeof(uint32_t));
    std::vector<uint8_t> &Buffer = Storage.Buffers[Entry.Index];
    Buffer.assign(ByteSize, 0);
    size_t CopySize =
        std::min<size_t>(Buffer.size(), Entry.Data.size() * sizeof(uint32_t));
    // `Entry.Data.data()` is null when `Entry.Data` is empty (no initial
    // data in the heap file); memcpy's source parameter is declared
    // never-null, so guard the call rather than pass a null pointer even
    // though `CopySize` would be 0.
    if (CopySize > 0)
      memcpy(Buffer.data(), Entry.Data.data(), CopySize);

    FemeDescriptor &Desc = Storage.Descriptors[Entry.Index];
    Desc = FemeDescriptor{};
    Desc.Data = Buffer.data();
    Desc.SizeInBytes = Buffer.size();
    Desc.Stride = Entry.Stride;
    Desc.Format = static_cast<uint32_t>(*Format);
    Desc.Kind = static_cast<uint32_t>(*Kind);
    Desc.Flags = FEME_DESCRIPTOR_UAV;
  }
  return Storage;
}

Expected<HeapStorage> buildHeapStorage(const HeapFile &File) {
  return buildEntryStorage(File.ResourceHeap);
}

/// Parses an `images` entry's `dimension` string into
/// `feme::cpu::ImageDimension`, defaulting an empty string to `Texture2D`
/// (the only dimension a test needs today). Returns an `Error` for any
/// other, unrecognized spelling.
Expected<ImageDimension> parseImageDimension(StringRef Dimension) {
  if (Dimension.empty() || Dimension == "2d")
    return ImageDimension::Texture2D;
  if (Dimension == "1d")
    return ImageDimension::Texture1D;
  if (Dimension == "1d-array")
    return ImageDimension::Texture1DArray;
  if (Dimension == "2d-array")
    return ImageDimension::Texture2DArray;
  if (Dimension == "2d-ms")
    return ImageDimension::Texture2DMS;
  if (Dimension == "2d-ms-array")
    return ImageDimension::Texture2DMSArray;
  if (Dimension == "3d")
    return ImageDimension::Texture3D;
  if (Dimension == "cube")
    return ImageDimension::TextureCube;
  if (Dimension == "cube-array")
    return ImageDimension::TextureCubeArray;
  return createStringError(inconvertibleErrorCode(),
                           "unknown heap entry image 'dimension': '%s'",
                           Dimension.str().c_str());
}

/// Parses `samplers`' own `min-filter`/`mag-filter`/`mip-filter` spelling
/// (`SamplerFilter`). An empty string parses as `Nearest` (the sampler
/// heap's own documented zero value, see `FemeSamplerDescriptor`'s header
/// comment).
Expected<SamplerFilter> parseSamplerFilter(StringRef Filter) {
  if (Filter.empty() || Filter == "nearest")
    return SamplerFilter::Nearest;
  if (Filter == "linear")
    return SamplerFilter::Linear;
  return createStringError(inconvertibleErrorCode(),
                           "unknown heap entry sampler filter: '%s'",
                           Filter.str().c_str());
}

/// Parses `samplers`' own `address-u`/`address-v`/`address-w` spelling
/// (`SamplerAddressMode`). An empty string parses as `Repeat` (the sampler
/// heap's own documented zero value).
Expected<SamplerAddressMode> parseSamplerAddressMode(StringRef Mode) {
  if (Mode.empty() || Mode == "repeat")
    return SamplerAddressMode::Repeat;
  if (Mode == "mirrored-repeat")
    return SamplerAddressMode::MirroredRepeat;
  if (Mode == "clamp-to-edge")
    return SamplerAddressMode::ClampToEdge;
  if (Mode == "clamp-to-border")
    return SamplerAddressMode::ClampToBorder;
  if (Mode == "mirror-clamp-to-edge")
    return SamplerAddressMode::MirrorClampToEdge;
  return createStringError(inconvertibleErrorCode(),
                           "unknown heap entry sampler 'address-*': '%s'",
                           Mode.str().c_str());
}

/// Parses `samplers`' own `compare-func` spelling (`SamplerCompareFunc`),
/// meaningful only when `compare-enable: true`. An empty string parses as
/// `Never`.
Expected<SamplerCompareFunc> parseSamplerCompareFunc(StringRef Func) {
  if (Func.empty() || Func == "never")
    return SamplerCompareFunc::Never;
  if (Func == "less")
    return SamplerCompareFunc::Less;
  if (Func == "equal")
    return SamplerCompareFunc::Equal;
  if (Func == "less-equal")
    return SamplerCompareFunc::LessEqual;
  if (Func == "greater")
    return SamplerCompareFunc::Greater;
  if (Func == "not-equal")
    return SamplerCompareFunc::NotEqual;
  if (Func == "greater-equal")
    return SamplerCompareFunc::GreaterEqual;
  if (Func == "always")
    return SamplerCompareFunc::Always;
  return createStringError(inconvertibleErrorCode(),
                           "unknown heap entry sampler 'compare-func': '%s'",
                           Func.str().c_str());
}

/// Parses `samplers`' own `reduction-mode` spelling
/// (`SamplerReductionMode`). An empty string parses as `WeightedAverage`
/// (ordinary filtering, as opposed to a min/max reduction).
Expected<SamplerReductionMode> parseSamplerReductionMode(StringRef Mode) {
  if (Mode.empty() || Mode == "weighted-average")
    return SamplerReductionMode::WeightedAverage;
  if (Mode == "min")
    return SamplerReductionMode::Min;
  if (Mode == "max")
    return SamplerReductionMode::Max;
  return createStringError(inconvertibleErrorCode(),
                           "unknown heap entry sampler 'reduction-mode': '%s'",
                           Mode.str().c_str());
}

/// The byte size of one texel of \p Format, covering every
/// `feme::cpu::ResourceFormat` enumerator (mechanical: each is a fixed
/// number of fixed-width components). This only describes host-side
/// storage layout for the heap YAML's own `images` entries; whether
/// `runtime/CPU`'s image helpers can actually convert a given format is a
/// separate, format-table concern (see "Texture layout and formats" in
/// feme/docs/FeMeGraphicsDesign.md).
uint32_t imageFormatElementSize(ResourceFormat Format) {
  switch (Format) {
  case ResourceFormat::Unknown:
    return 0;
  case ResourceFormat::R32_FLOAT:
  case ResourceFormat::R32_UINT:
  case ResourceFormat::R32_SINT:
  case ResourceFormat::R8G8B8A8_UNORM:
  case ResourceFormat::R8G8B8A8_SNORM:
  case ResourceFormat::R8G8B8A8_UINT:
  case ResourceFormat::R8G8B8A8_SINT:
  case ResourceFormat::R8G8B8A8_UNORM_SRGB:
  case ResourceFormat::B8G8R8A8_UNORM:
  // (Roadmap H8r) `B8G8R8A8_UNORM_SRGB`: same 4-byte layout as
  // `B8G8R8A8_UNORM` above.
  case ResourceFormat::B8G8R8A8_UNORM_SRGB:
  case ResourceFormat::R11G11B10_FLOAT:
  case ResourceFormat::R10G10B10A2_UNORM:
  case ResourceFormat::R10G10B10A2_UINT:
  // (Roadmap H19o) `R10G10B10A2_{SNORM,SINT}`: packed into the same
  // single 4-byte word as their unsigned siblings above.
  case ResourceFormat::R10G10B10A2_SNORM:
  case ResourceFormat::R10G10B10A2_SINT:
  // (Roadmap H8q) `E5B9G9R9_UFLOAT`: also packed into a single 4-byte
  // word, like `R11G11B10_FLOAT` above.
  case ResourceFormat::E5B9G9R9_UFLOAT:
    return 4;
  case ResourceFormat::R32G32_FLOAT:
  case ResourceFormat::R32G32_UINT:
  case ResourceFormat::R32G32_SINT:
  case ResourceFormat::R16G16B16A16_FLOAT:
  case ResourceFormat::R16G16B16A16_UNORM:
  case ResourceFormat::R16G16B16A16_SNORM:
  case ResourceFormat::R16G16B16A16_UINT:
  case ResourceFormat::R16G16B16A16_SINT:
    return 8;
  case ResourceFormat::R32G32B32_FLOAT:
  case ResourceFormat::R32G32B32_UINT:
  case ResourceFormat::R32G32B32_SINT:
    return 12;
  case ResourceFormat::R32G32B32A32_FLOAT:
  case ResourceFormat::R32G32B32A32_UINT:
  case ResourceFormat::R32G32B32A32_SINT:
    return 16;
  case ResourceFormat::D16_UNORM:
    return 2;
  case ResourceFormat::D32_FLOAT:
    return 4;
  case ResourceFormat::D24_UNORM_S8_UINT:
    return 4;
  case ResourceFormat::D32_FLOAT_S8X24_UINT:
    return 8;
  case ResourceFormat::S8_UINT:
    return 1;
  // (Roadmap E5) `VK_FORMAT_A8_UNORM`/`A1B5G5R5_UNORM_PACK16`.
  case ResourceFormat::A8_UNORM:
    return 1;
  case ResourceFormat::A1B5G5R5_UNORM:
    return 2;
  // (Roadmap E19) `VK_EXT_4444_formats`: packed into 2 bytes, same as
  // `A1B5G5R5_UNORM` above.
  case ResourceFormat::A4R4G4B4_UNORM:
  case ResourceFormat::A4B4G4R4_UNORM:
    return 2;
  // (Roadmap H7r) The remaining core-1.0 packed 16-bit formats: also 2
  // bytes each, same as `A1B5G5R5_UNORM` above.
  case ResourceFormat::R4G4B4A4_UNORM:
  case ResourceFormat::B4G4R4A4_UNORM:
  case ResourceFormat::R5G6B5_UNORM:
  case ResourceFormat::B5G6R5_UNORM:
  case ResourceFormat::R5G5B5A1_UNORM:
  case ResourceFormat::B5G5R5A1_UNORM:
  case ResourceFormat::A1R5G5B5_UNORM:
    return 2;
  // (Roadmap H19j) `R8_{UNORM,SNORM,UINT,SINT}`: one byte each.
  case ResourceFormat::R8_UNORM:
  case ResourceFormat::R8_SNORM:
  case ResourceFormat::R8_UINT:
  case ResourceFormat::R8_SINT:
    return 1;
  // (Roadmap H19n) `R8G8_{UNORM,SNORM,UINT,SINT}`: two bytes each.
  case ResourceFormat::R8G8_UNORM:
  case ResourceFormat::R8G8_SNORM:
  case ResourceFormat::R8G8_UINT:
  case ResourceFormat::R8G8_SINT:
    return 2;
  // (Roadmap H19n) `R16_{FLOAT,UNORM,SNORM,UINT,SINT}`: two bytes each.
  case ResourceFormat::R16_FLOAT:
  case ResourceFormat::R16_UNORM:
  case ResourceFormat::R16_SNORM:
  case ResourceFormat::R16_UINT:
  case ResourceFormat::R16_SINT:
    return 2;
  // (Roadmap H19n) `R16G16_{FLOAT,UNORM,SNORM,UINT,SINT}`: four bytes
  // each.
  case ResourceFormat::R16G16_FLOAT:
  case ResourceFormat::R16G16_UNORM:
  case ResourceFormat::R16G16_SNORM:
  case ResourceFormat::R16G16_UINT:
  case ResourceFormat::R16G16_SINT:
    return 4;
  // (Roadmap E20) Block-compressed formats have no per-texel size, and
  // the heap YAML's `images` entries do not support one yet either way
  // (see this function's own comment).
  case ResourceFormat::ASTC_4x4_UNORM:
  case ResourceFormat::ASTC_4x4_SRGB:
  case ResourceFormat::ASTC_5x4_UNORM:
  case ResourceFormat::ASTC_5x4_SRGB:
  case ResourceFormat::ASTC_5x5_UNORM:
  case ResourceFormat::ASTC_5x5_SRGB:
  case ResourceFormat::ASTC_6x5_UNORM:
  case ResourceFormat::ASTC_6x5_SRGB:
  case ResourceFormat::ASTC_6x6_UNORM:
  case ResourceFormat::ASTC_6x6_SRGB:
  case ResourceFormat::ASTC_8x5_UNORM:
  case ResourceFormat::ASTC_8x5_SRGB:
  case ResourceFormat::ASTC_8x6_UNORM:
  case ResourceFormat::ASTC_8x6_SRGB:
  case ResourceFormat::ASTC_8x8_UNORM:
  case ResourceFormat::ASTC_8x8_SRGB:
  case ResourceFormat::ASTC_10x5_UNORM:
  case ResourceFormat::ASTC_10x5_SRGB:
  case ResourceFormat::ASTC_10x6_UNORM:
  case ResourceFormat::ASTC_10x6_SRGB:
  case ResourceFormat::ASTC_10x8_UNORM:
  case ResourceFormat::ASTC_10x8_SRGB:
  case ResourceFormat::ASTC_10x10_UNORM:
  case ResourceFormat::ASTC_10x10_SRGB:
  case ResourceFormat::ASTC_12x10_UNORM:
  case ResourceFormat::ASTC_12x10_SRGB:
  case ResourceFormat::ASTC_12x12_UNORM:
  case ResourceFormat::ASTC_12x12_SRGB:
  // (Roadmap E21) HDR-only ASTC block-compressed formats: same "no
  // per-texel size" status as their LDR counterparts above.
  case ResourceFormat::ASTC_4x4_SFLOAT:
  case ResourceFormat::ASTC_5x4_SFLOAT:
  case ResourceFormat::ASTC_5x5_SFLOAT:
  case ResourceFormat::ASTC_6x5_SFLOAT:
  case ResourceFormat::ASTC_6x6_SFLOAT:
  case ResourceFormat::ASTC_8x5_SFLOAT:
  case ResourceFormat::ASTC_8x6_SFLOAT:
  case ResourceFormat::ASTC_8x8_SFLOAT:
  case ResourceFormat::ASTC_10x5_SFLOAT:
  case ResourceFormat::ASTC_10x6_SFLOAT:
  case ResourceFormat::ASTC_10x8_SFLOAT:
  case ResourceFormat::ASTC_10x10_SFLOAT:
  case ResourceFormat::ASTC_12x10_SFLOAT:
  case ResourceFormat::ASTC_12x12_SFLOAT:
  // (Roadmap H8n) BC1-7 block-compressed formats: same "no per-texel
  // size" status as ASTC above.
  case ResourceFormat::BC1_RGB_UNORM:
  case ResourceFormat::BC1_RGB_SRGB:
  case ResourceFormat::BC1_RGBA_UNORM:
  case ResourceFormat::BC1_RGBA_SRGB:
  case ResourceFormat::BC2_UNORM:
  case ResourceFormat::BC2_SRGB:
  case ResourceFormat::BC3_UNORM:
  case ResourceFormat::BC3_SRGB:
  case ResourceFormat::BC4_UNORM:
  case ResourceFormat::BC4_SNORM:
  case ResourceFormat::BC5_UNORM:
  case ResourceFormat::BC5_SNORM:
  case ResourceFormat::BC6H_UFLOAT:
  case ResourceFormat::BC6H_SFLOAT:
  case ResourceFormat::BC7_UNORM:
  case ResourceFormat::BC7_SRGB:
  // (Roadmap H8j) ETC2/EAC block-compressed formats: same "no per-texel
  // size" status as ASTC/BC above.
  case ResourceFormat::ETC2_RGB8_UNORM:
  case ResourceFormat::ETC2_RGB8_SRGB:
  case ResourceFormat::ETC2_RGB8A1_UNORM:
  case ResourceFormat::ETC2_RGB8A1_SRGB:
  case ResourceFormat::ETC2_RGBA8_UNORM:
  case ResourceFormat::ETC2_RGBA8_SRGB:
  case ResourceFormat::EAC_R11_UNORM:
  case ResourceFormat::EAC_R11_SNORM:
  case ResourceFormat::EAC_R11G11_UNORM:
  case ResourceFormat::EAC_R11G11_SNORM:
    return 0;
  }
  llvm_unreachable("unhandled ResourceFormat");
}

/// One `images` entry's backing storage: the byte buffer, its mip
/// layouts, and the `FemeImageDescriptor` pointing at both. Kept
/// alive for the dispatch's duration the same way `HeapStorage` keeps its
/// buffers alive.
struct ImageStorage {
  std::vector<std::vector<uint8_t>> Buffers;
  std::vector<std::vector<FemeImageSubresourceLayout>> MipLayouts;
  std::vector<FemeImageDescriptor> Descriptors;
};

/// Builds \p Entries' backing storage, dense by each entry's own `index`
/// field, the same convention `buildEntryStorage` uses for `resource-heap`/
/// `bindings`.
Expected<ImageStorage> buildImageStorage(ArrayRef<ImageEntry> Entries) {
  ImageStorage Storage;
  uint32_t MaxIndex = 0;
  for (const ImageEntry &Entry : Entries)
    MaxIndex = std::max(MaxIndex, Entry.Index);

  size_t Count = Entries.empty() ? 0 : MaxIndex + 1;
  Storage.Buffers.resize(Count);
  Storage.MipLayouts.resize(Count);
  Storage.Descriptors.resize(Count);

  for (const ImageEntry &Entry : Entries) {
    Expected<ImageDimension> Dimension = parseImageDimension(Entry.Dimension);
    if (!Dimension)
      return Dimension.takeError();
    Expected<ResourceFormat> Format = parseResourceFormat(Entry.Format);
    if (!Format)
      return Format.takeError();
    uint32_t ElemSize = imageFormatElementSize(*Format);
    if (ElemSize == 0)
      return createStringError(inconvertibleErrorCode(),
                               "heap entry image %u needs a 'format'",
                               Entry.Index);

    bool IsArray = *Dimension == ImageDimension::Texture1DArray ||
                   *Dimension == ImageDimension::Texture2DArray ||
                   *Dimension == ImageDimension::Texture2DMSArray ||
                   *Dimension == ImageDimension::TextureCubeArray;
    bool IsMS = *Dimension == ImageDimension::Texture2DMS ||
                *Dimension == ImageDimension::Texture2DMSArray;
    bool Is3D = *Dimension == ImageDimension::Texture3D;
    bool IsCube = *Dimension == ImageDimension::TextureCube ||
                  *Dimension == ImageDimension::TextureCubeArray;
    if (Entry.ArrayLayers != 1 && !IsArray)
      return createStringError(inconvertibleErrorCode(),
                               "heap entry image %u sets 'array-layers' "
                               "but 'dimension: %s' is not an array "
                               "dimension",
                               Entry.Index, Entry.Dimension.c_str());

    uint32_t Width = Entry.Extent.size() > 0 ? Entry.Extent[0] : 1;
    uint32_t Height = Entry.Extent.size() > 1 ? Entry.Extent[1] : 1;
    uint32_t Depth = Is3D && Entry.Extent.size() > 2 ? Entry.Extent[2] : 1;
    if (!Entry.SampleCount || (!IsMS && Entry.SampleCount != 1))
      return createStringError(
          inconvertibleErrorCode(),
          "heap entry image %u requires a positive 'sample-count' "
          "(1 for non-MS dimensions)",
          Entry.Index);
    if (IsMS && (!Width || !Height || Entry.Extent.size() > 2))
      return createStringError(
          inconvertibleErrorCode(),
          "heap entry image %u requires nonzero XY multisample extents",
          Entry.Index);
    if (IsMS && IsArray && !Entry.ArrayLayers)
      return createStringError(
          inconvertibleErrorCode(),
          "heap entry image %u multisample array requires positive "
          "'array-layers'",
          Entry.Index);
    if (!Entry.MipLevels || Entry.MipLevels > 32 ||
        (IsMS && Entry.MipLevels != 1))
      return createStringError(
          inconvertibleErrorCode(),
          "heap entry image %u requires 'mip-levels' in [1, 32] "
          "(1 for MS dimensions)",
          Entry.Index);
    if (Entry.MipLevels > 1 && (!Width || !Height || !Depth))
      return createStringError(
          inconvertibleErrorCode(),
          "heap entry image %u mip chains require nonzero extents",
          Entry.Index);
    uint32_t ArrayLayers =
        IsArray ? std::max<uint32_t>(1, Entry.ArrayLayers) : 1;
    // The descriptor ABI counts physical faces, not logical cubes.
    if (IsCube) {
      if (!Width || Width != Height)
        return createStringError(inconvertibleErrorCode(),
                                 "heap entry image %u requires nonzero square "
                                 "cube face extents",
                                 Entry.Index);
      if (*Dimension == ImageDimension::TextureCube)
        ArrayLayers = 6;
      else if (!Entry.ArrayLayers || Entry.ArrayLayers % 6)
        return createStringError(
            inconvertibleErrorCode(),
            "heap entry image %u cube-array requires "
            "'array-layers' to be a positive multiple of 6",
            Entry.Index);
    }

    auto &Layouts = Storage.MipLayouts[Entry.Index];
    Layouts.resize(Entry.MipLevels);
    uint64_t ByteSize = 0;
    for (uint32_t Level = 0; Level != Entry.MipLevels; ++Level) {
      // Preserve legacy zero-sized single-mip images; chains clamp to one.
      uint32_t LevelWidth =
          Entry.MipLevels == 1 ? Width : std::max(1u, Width >> Level);
      uint32_t LevelHeight =
          Entry.MipLevels == 1 ? Height : std::max(1u, Height >> Level);
      uint32_t LevelDepth =
          Entry.MipLevels == 1 ? Depth : std::max(1u, Depth >> Level);
      auto &Layout = Layouts[Level];
      Layout.Offset = ByteSize;
      auto RowPitch = checkedMulUnsigned(uint64_t{LevelWidth} * ElemSize,
                                         uint64_t{Entry.SampleCount});
      if (!RowPitch)
        return createStringError(
            inconvertibleErrorCode(),
            "heap entry image %u subresource size overflows", Entry.Index);
      Layout.RowPitch = *RowPitch;
      auto SlicePitch =
          checkedMulUnsigned(Layout.RowPitch, uint64_t{LevelHeight});
      if (!SlicePitch)
        return createStringError(
            inconvertibleErrorCode(),
            "heap entry image %u subresource size overflows", Entry.Index);
      Layout.SlicePitch = *SlicePitch;
      Layout.SampleStride = Entry.SampleCount > 1 ? ElemSize : 0;
      uint64_t LayerCount = Is3D ? LevelDepth : ArrayLayers;
      auto LevelSize = checkedMulUnsigned(Layout.SlicePitch, LayerCount);
      if (!LevelSize)
        return createStringError(
            inconvertibleErrorCode(),
            "heap entry image %u subresource size overflows", Entry.Index);
      auto TotalSize = checkedAddUnsigned(ByteSize, *LevelSize);
      if (!TotalSize)
        return createStringError(inconvertibleErrorCode(),
                                 "heap entry image %u mip-chain size overflows",
                                 Entry.Index);
      ByteSize = *TotalSize;
    }

    std::vector<uint8_t> &Buffer = Storage.Buffers[Entry.Index];
    if (ByteSize > Buffer.max_size())
      return createStringError(
          inconvertibleErrorCode(),
          "heap entry image %u subresource size exceeds host allocation limits",
          Entry.Index);
    Buffer.assign(ByteSize, 0);
    size_t CopySize =
        std::min<size_t>(Buffer.size(), Entry.Data.size() * sizeof(uint32_t));
    if (CopySize > 0)
      memcpy(Buffer.data(), Entry.Data.data(), CopySize);

    FemeImageDescriptor &Desc = Storage.Descriptors[Entry.Index];
    Desc = FemeImageDescriptor{};
    Desc.Data = Buffer.data();
    Desc.SizeInBytes = Buffer.size();
    Desc.Dimension = static_cast<uint32_t>(*Dimension);
    Desc.Format = static_cast<uint32_t>(*Format);
    Desc.Width = Width;
    Desc.Height = Height;
    Desc.Depth = Depth;
    Desc.MipLevels = Entry.MipLevels;
    Desc.ArrayLayers = ArrayLayers;
    Desc.PlaneCount = 1;
    Desc.SampleCount = Entry.SampleCount;
    Desc.Flags = (Entry.Sampled ? FEME_IMAGE_SAMPLED : 0u) |
                 (Entry.Storage ? FEME_IMAGE_STORAGE : 0u) |
                 (Entry.Depth ? FEME_IMAGE_DEPTH : 0u);
    Desc.MipLayouts = Layouts.data();
    Desc.MipLayoutCount = Layouts.size();
  }
  return Storage;
}

/// Builds \p Entries' `FemeSamplerDescriptor`s, dense by each entry's own
/// `index` field, the same convention `buildImageStorage` uses -- the
/// sampler-heap counterpart needed by any `feme.cpu.image.sample*`/
/// `feme.cpu.image.samplecmp*` repro (roadmap step R41). Unlike an image, a
/// sampler owns no host storage of its own (see `FemeSamplerDescriptor`'s
/// header comment), so there is no byte buffer to build alongside the
/// descriptor array.
Expected<std::vector<FemeSamplerDescriptor>>
buildSamplerStorage(ArrayRef<SamplerEntry> Entries) {
  uint32_t MaxIndex = 0;
  for (const SamplerEntry &Entry : Entries)
    MaxIndex = std::max(MaxIndex, Entry.Index);
  std::vector<FemeSamplerDescriptor> Descriptors(Entries.empty() ? 0
                                                                 : MaxIndex + 1);

  for (const SamplerEntry &Entry : Entries) {
    Expected<SamplerFilter> MinFilter = parseSamplerFilter(Entry.MinFilter);
    if (!MinFilter)
      return MinFilter.takeError();
    Expected<SamplerFilter> MagFilter = parseSamplerFilter(Entry.MagFilter);
    if (!MagFilter)
      return MagFilter.takeError();
    Expected<SamplerFilter> MipFilter = parseSamplerFilter(Entry.MipFilter);
    if (!MipFilter)
      return MipFilter.takeError();
    Expected<SamplerAddressMode> AddressU =
        parseSamplerAddressMode(Entry.AddressU);
    if (!AddressU)
      return AddressU.takeError();
    Expected<SamplerAddressMode> AddressV =
        parseSamplerAddressMode(Entry.AddressV);
    if (!AddressV)
      return AddressV.takeError();
    Expected<SamplerAddressMode> AddressW =
        parseSamplerAddressMode(Entry.AddressW);
    if (!AddressW)
      return AddressW.takeError();
    Expected<SamplerCompareFunc> CompareFunc =
        parseSamplerCompareFunc(Entry.CompareFunc);
    if (!CompareFunc)
      return CompareFunc.takeError();
    Expected<SamplerReductionMode> ReductionMode =
        parseSamplerReductionMode(Entry.ReductionMode);
    if (!ReductionMode)
      return ReductionMode.takeError();
    if (!Entry.BorderColor.empty() && Entry.BorderColor.size() != 4)
      return createStringError(inconvertibleErrorCode(),
                               "heap entry sampler %u 'border-color' needs "
                               "exactly 4 components",
                               Entry.Index);

    FemeSamplerDescriptor &Desc = Descriptors[Entry.Index];
    Desc = FemeSamplerDescriptor{};
    Desc.MinFilter = static_cast<uint32_t>(*MinFilter);
    Desc.MagFilter = static_cast<uint32_t>(*MagFilter);
    Desc.MipFilter = static_cast<uint32_t>(*MipFilter);
    Desc.AddressU = static_cast<uint32_t>(*AddressU);
    Desc.AddressV = static_cast<uint32_t>(*AddressV);
    Desc.AddressW = static_cast<uint32_t>(*AddressW);
    Desc.LodBias = Entry.LodBias;
    Desc.MinLod = Entry.MinLod;
    Desc.MaxLod = Entry.MaxLod;
    Desc.CompareFunc = static_cast<uint32_t>(*CompareFunc);
    for (int C = 0; C != 4; ++C)
      Desc.BorderColor[C] =
          Entry.BorderColor.empty() ? 0.0f : Entry.BorderColor[C];
    Desc.MaxAnisotropy = Entry.MaxAnisotropy;
    Desc.ReductionMode = static_cast<uint32_t>(*ReductionMode);
    Desc.Flags = (Entry.CompareEnable ? FEME_SAMPLER_COMPARE_ENABLE : 0u) |
                 (Entry.AnisotropyEnable ? FEME_SAMPLER_ANISOTROPY_ENABLE
                                        : 0u) |
                 (Entry.UnnormalizedCoordinates
                      ? FEME_SAMPLER_UNNORMALIZED_COORDINATES
                      : 0u);
  }
  return Descriptors;
}

/// One `bindings` entry's backing storage: `Entries`' buffers/descriptors
/// (see `buildEntryStorage`) plus the (space, register) identity a
/// `feme::cpu::BoundResourceBinding` is matched by.
struct BindingStorage {
  uint32_t Space = 0;
  uint32_t Register = 0;
  HeapStorage Entries;
  BoundResourceNamespace Namespace = BoundResourceNamespace::Unspecified;
};

Expected<std::vector<BindingStorage>>
buildBindingStorage(const HeapFile &File) {
  std::vector<BindingStorage> Storage;
  Storage.reserve(File.Bindings.size());
  for (const BindingFile &Binding : File.Bindings) {
    Expected<HeapStorage> Entries = buildEntryStorage(Binding.Entries);
    if (!Entries)
      return Entries.takeError();
    Storage.push_back(BindingStorage{Binding.Space, Binding.Register,
                                     std::move(*Entries), Binding.Namespace});
  }
  return Storage;
}

/// Builds the `feme::cpu::BoundResourceBinding` array `JITEngine::dispatch`
/// expects from \p Storage, referencing (not copying) each binding's own
/// descriptor storage.
std::vector<BoundResourceBinding>
toBoundResourceBindings(const std::vector<BindingStorage> &Storage) {
  std::vector<BoundResourceBinding> Bindings;
  Bindings.reserve(Storage.size());
  for (const BindingStorage &Binding : Storage)
    Bindings.push_back(BoundResourceBinding{Binding.Space, Binding.Register,
                                            Binding.Entries.Descriptors,
                                            Binding.Namespace});
  return Bindings;
}

/// One `image-bindings` entry's backing storage: `Entries`' image
/// descriptors (see `buildImageStorage`) plus the (space, register)
/// identity a `feme::cpu::BoundImageBinding` is matched by -- the image-heap
/// counterpart to `BindingStorage` above.
struct ImageBindingStorage {
  uint32_t Space = 0;
  uint32_t Register = 0;
  ImageStorage Entries;
  BoundResourceNamespace Namespace = BoundResourceNamespace::Unspecified;
};

Expected<std::vector<ImageBindingStorage>>
buildImageBindingStorage(const HeapFile &File) {
  std::vector<ImageBindingStorage> Storage;
  Storage.reserve(File.ImageBindings.size());
  for (const ImageBindingFile &Binding : File.ImageBindings) {
    Expected<ImageStorage> Entries = buildImageStorage(Binding.Entries);
    if (!Entries)
      return Entries.takeError();
    Storage.push_back(ImageBindingStorage{Binding.Space, Binding.Register,
                                          std::move(*Entries),
                                          Binding.Namespace});
  }
  return Storage;
}

/// Builds the `feme::cpu::BoundImageBinding` array `JITEngine::dispatch`
/// expects from \p Storage, referencing (not copying) each binding's own
/// descriptor storage.
std::vector<BoundImageBinding>
toBoundImageBindings(const std::vector<ImageBindingStorage> &Storage) {
  std::vector<BoundImageBinding> Bindings;
  Bindings.reserve(Storage.size());
  for (const ImageBindingStorage &Binding : Storage)
    Bindings.push_back(BoundImageBinding{Binding.Space, Binding.Register,
                                         Binding.Entries.Descriptors,
                                         Binding.Namespace});
  return Bindings;
}

/// One `sampler-bindings` entry's backing storage: `Entries`' sampler
/// descriptors (see `buildSamplerStorage`) plus the (space, register)
/// identity a `feme::cpu::BoundSamplerBinding` is matched by.
struct SamplerBindingStorage {
  uint32_t Space = 0;
  uint32_t Register = 0;
  std::vector<FemeSamplerDescriptor> Entries;
};

Expected<std::vector<SamplerBindingStorage>>
buildSamplerBindingStorage(const HeapFile &File) {
  std::vector<SamplerBindingStorage> Storage;
  Storage.reserve(File.SamplerBindings.size());
  for (const SamplerBindingFile &Binding : File.SamplerBindings) {
    Expected<std::vector<FemeSamplerDescriptor>> Entries =
        buildSamplerStorage(Binding.Entries);
    if (!Entries)
      return Entries.takeError();
    Storage.push_back(SamplerBindingStorage{Binding.Space, Binding.Register,
                                            std::move(*Entries)});
  }
  return Storage;
}

/// Builds the `feme::cpu::BoundSamplerBinding` array `JITEngine::dispatch`
/// expects from \p Storage, referencing (not copying) each binding's own
/// descriptor storage.
std::vector<BoundSamplerBinding>
toBoundSamplerBindings(const std::vector<SamplerBindingStorage> &Storage) {
  std::vector<BoundSamplerBinding> Bindings;
  Bindings.reserve(Storage.size());
  for (const SamplerBindingStorage &Binding : Storage)
    Bindings.push_back(BoundSamplerBinding{Binding.Space, Binding.Register,
                                           Binding.Entries});
  return Bindings;
}

/// Prints every heap entry's final contents as `uint32` words, one line
/// per entry: `heap[<index>]: <word0> <word1> ...` for a `resource-heap`
/// entry, `binding[<space>:<register>][<index>]: <word0> <word1> ...` for a
/// `bindings` entry, `image[<index>]: <word0> <word1> ...` for an `images`
/// entry, `sampler[<index>]: <word0> <word1> ...` (the descriptor
/// struct's own raw words, not a host-owned buffer -- see
/// `FemeSamplerDescriptor`'s header comment) for a `samplers` entry,
/// `image-binding[<space>:<register>][<index>]: <word0> <word1> ...` for an
/// `image-bindings` entry, and `sampler-binding[<space>:<register>]
/// [<index>]: <word0> <word1> ...` for a `sampler-bindings` entry, for
/// `FileCheck` to match against (see the file comment above).
void printHeapContents(
    raw_ostream &OS, const HeapFile &File, const HeapStorage &Storage,
    const std::vector<BindingStorage> &BindingsStorage,
    const ImageStorage &Images, ArrayRef<FemeSamplerDescriptor> Samplers,
    const std::vector<ImageBindingStorage> &ImageBindingsStorage = {},
    const std::vector<SamplerBindingStorage> &SamplerBindingsStorage = {}) {
  auto PrintBuffer = [&](const std::vector<uint8_t> &Buffer) {
    for (size_t I = 0; I + sizeof(uint32_t) <= Buffer.size();
         I += sizeof(uint32_t)) {
      uint32_t Word;
      memcpy(&Word, Buffer.data() + I, sizeof(Word));
      OS << ' ' << Word;
    }
    OS << '\n';
  };
  auto PrintSampler = [&](const FemeSamplerDescriptor &Desc) {
    std::vector<uint8_t> Bytes(sizeof(Desc));
    memcpy(Bytes.data(), &Desc, sizeof(Desc));
    PrintBuffer(Bytes);
  };
  auto PrintNamespace = [&](BoundResourceNamespace Namespace) {
    if (Namespace != BoundResourceNamespace::Unspecified)
      OS << (Namespace == BoundResourceNamespace::SRV   ? "srv:"
             : Namespace == BoundResourceNamespace::UAV ? "uav:"
                                                        : "cbv:");
  };

  for (const HeapEntry &Entry : File.ResourceHeap) {
    OS << "heap[" << Entry.Index << "]:";
    PrintBuffer(Storage.Buffers[Entry.Index]);
  }
  for (auto [Binding, BindingFile] : zip(BindingsStorage, File.Bindings)) {
    for (const HeapEntry &Entry : BindingFile.Entries) {
      OS << "binding[";
      PrintNamespace(Binding.Namespace);
      OS << Binding.Space << ":" << Binding.Register << "][" << Entry.Index
         << "]:";
      PrintBuffer(Binding.Entries.Buffers[Entry.Index]);
    }
  }
  for (const ImageEntry &Entry : File.Images) {
    OS << "image[" << Entry.Index << "]:";
    PrintBuffer(Images.Buffers[Entry.Index]);
  }
  for (const SamplerEntry &Entry : File.Samplers) {
    OS << "sampler[" << Entry.Index << "]:";
    PrintSampler(Samplers[Entry.Index]);
  }
  for (auto [Binding, BindingFile] :
       zip(ImageBindingsStorage, File.ImageBindings)) {
    for (const ImageEntry &Entry : BindingFile.Entries) {
      OS << "image-binding[";
      PrintNamespace(Binding.Namespace);
      OS << Binding.Space << ":" << Binding.Register << "][" << Entry.Index
         << "]:";
      PrintBuffer(Binding.Entries.Buffers[Entry.Index]);
    }
  }
  for (auto [Binding, BindingFile] :
       zip(SamplerBindingsStorage, File.SamplerBindings)) {
    for (const SamplerEntry &Entry : BindingFile.Entries) {
      OS << "sampler-binding[" << Binding.Space << ":" << Binding.Register
         << "][" << Entry.Index << "]:";
      PrintSampler(Binding.Entries[Entry.Index]);
    }
  }
}

/// Whether \p Buffer looks like a DXIL/DXBC container or bitcode file, the same
/// sniff `feme::Driver`'s own format detection uses (see the "DXIL" section
/// of feme/docs/Design.md): a `DXContainer` starts with the magic "DXBC"
/// (the format predates the DXIL name), while raw DXIL is plain LLVM
/// bitcode, optionally with the standard bitcode wrapper header.
bool looksLikeDXIL(MemoryBufferRef Buffer) {
  StringRef Data = Buffer.getBuffer();
  return Data.starts_with("DXBC") ||
         isBitcode(reinterpret_cast<const unsigned char *>(Data.data()),
                   reinterpret_cast<const unsigned char *>(Data.data() +
                                                           Data.size()));
}

/// Whether \p Buffer looks like a SPIR-V binary module, the same sniff
/// `feme::Driver`'s own format detection uses (see the "SPIR-V" section of
/// feme/docs/Design.md): a stream of 32-bit words beginning with a fixed
/// magic number, in either byte order depending on the endianness its
/// producer chose (see the SPIR-V specification's "Physical Layout of a
/// SPIR-V Module and Instruction").
bool looksLikeSPIRV(MemoryBufferRef Buffer) {
  StringRef Data = Buffer.getBuffer();
  if (Data.size() < sizeof(uint32_t))
    return false;
  uint32_t Magic;
  memcpy(&Magic, Data.data(), sizeof(Magic));
  return Magic == 0x07230203u || Magic == 0x03022307u;
}

/// Clears \p M's target triple/data layout and drops its
/// `llvm.module.flags`: neither format's own module flavor has any meaning
/// to the FeMe CPU target's JIT (see `feme::Driver::run`: retargeting to
/// any other target, CPU included, replaces both once codegen begins), and
/// Clang's HLSL front end stamps ordinary host-compiler module flags (e.g.
/// "frame-pointer") that would otherwise only ever produce a harmless but
/// noisy "conflicting values" warning once linked against
/// `libFeMeRuntimeCPU`'s own (different) values for them. Leaving both
/// target-agnostic matches every raised `.ll` fixture (see e.g.
/// feme/test/Tools/feme-run/thread-id-store.ll, which carries no `target
/// triple`/`target datalayout` at all) so `feme::cpu::JITEngine` -- which
/// never itself sets either -- treats every importer's output exactly the
/// same way.
void clearHostAgnosticMetadata(llvm::Module &M) {
  M.setTargetTriple(llvm::Triple());
  M.setDataLayout(llvm::DataLayout());
  if (llvm::NamedMDNode *ModuleFlags = M.getNamedMetadata("llvm.module.flags"))
    M.eraseNamedMetadata(ModuleFlags);
}

/// Loads \p Filename as the raised LLVM IR the JIT engine expects. Already-
/// raised, idiomatic LLVM IR (`.ll`/`.bc`) is parsed directly, matching
/// `feme-run`'s original, milestone-4 scope; a DXIL bitcode file or
/// DXContainer is imported and raised the same way `feme::Driver` raises
/// one before any target-specific lowering. Legacy DXBC first passes through
/// DXBCImporter and DXSAToLLVMIRTranslator; both DirectX inputs then run
/// `feme::dxil::OpRaisingPass`, which
/// undoes the `dx.op.*` calling convention, then
/// `feme::dxil::MetadataRaisingPass` recovers the shader model, entry
/// points, and thread-group dimensions from `dx.*` metadata into the
/// `hlsl.*` function attributes this tool's own pipeline reads them from --
/// see the DXIL section of feme/docs/Design.md -- letting a test compile
/// real HLSL through `clang`/DXIL's own backend and run the result straight
/// through this tool. A SPIR-V binary module is imported
/// (`feme::SPIRVImporter`, reusing MLIR's own `spirv` dialect deserializer)
/// and translated straight to LLVM IR (`feme::SPIRVToLLVMTranslator`);
/// unlike DXIL, no further raising pass runs here -- the translator's own
/// `feme::spirv::createConvertSPIRVToLLVMPass` (see the "SPIR-V -> MLIR llvm
/// dialect -> LLVM IR" section of feme/docs/Design.md) already recovers the
/// entry point/thread-group-size `hlsl.*` function attributes DXIL's
/// `MetadataRaisingPass` recovers separately, and leaves resource access in
/// the raised, format-agnostic `llvm.spv.*` vocabulary
/// `feme::cpu::SPIRVResourceLoweringPass` (part of the CPU pipeline itself,
/// see its own header comment) normalizes, mirroring how DXIL's raised
/// `llvm.dx.*` vocabulary is normalized there too.
Expected<feme::Module> loadModule(StringRef Filename, feme::Context &Ctx) {
  ErrorOr<std::unique_ptr<MemoryBuffer>> BufOrErr =
      MemoryBuffer::getFileOrSTDIN(Filename, /*IsText=*/false);
  if (std::error_code EC = BufOrErr.getError())
    return createStringError(EC, "could not open '%s': %s",
                             Filename.str().c_str(), EC.message().c_str());

  if (looksLikeDXIL((*BufOrErr)->getMemBufferRef())) {
    Expected<bool> Legacy =
        feme::containsDXBCShader((*BufOrErr)->getMemBufferRef());
    if (!Legacy)
      return Legacy.takeError();
    feme::DXBCImporter DXBC;
    feme::DXILImporter DXIL;
    const feme::Importer *Importer = &DXIL;
    if (*Legacy)
      Importer = &DXBC;
    feme::ImportOptions ImportOpts;
    Expected<feme::Module> Imported =
        Importer->import((*BufOrErr)->getMemBufferRef(), ImportOpts, Ctx);
    if (!Imported)
      return Imported.takeError();

    if (*Legacy) {
      feme::dxsa::DXSAToLLVMIRTranslator ToLLVMIR;
      Imported = ToLLVMIR.translate(std::move(*Imported), Ctx);
      if (!Imported)
        return Imported.takeError();
    }

    llvm::Module &M = Imported->getLLVMModule();
    ModuleAnalysisManager MAM;
    feme::dxil::OpRaisingPass().run(M, MAM);
    feme::dxil::MetadataRaisingPass().run(M, MAM);
    if (Error E = feme::dxil::importContainerRootSignature(
            M, (*BufOrErr)->getBuffer()))
      return std::move(E);

    clearHostAgnosticMetadata(M);
    return Imported;
  }

  if (looksLikeSPIRV((*BufOrErr)->getMemBufferRef())) {
    feme::SPIRVImporter Importer;
    feme::ImportOptions ImportOpts;
    Expected<feme::Module> Imported =
        Importer.import((*BufOrErr)->getMemBufferRef(), ImportOpts, Ctx);
    if (!Imported)
      return Imported.takeError();

    feme::SPIRVToLLVMTranslator ToLLVMIR;
    Expected<feme::Module> AsLLVMIR =
        ToLLVMIR.translate(std::move(*Imported), Ctx);
    if (!AsLLVMIR)
      return AsLLVMIR.takeError();

    clearHostAgnosticMetadata(AsLLVMIR->getLLVMModule());
    return AsLLVMIR;
  }

  SMDiagnostic Err;
  std::unique_ptr<llvm::Module> LLVMMod =
      parseIR((*BufOrErr)->getMemBufferRef(), Err, Ctx.getLLVMContext());
  if (!LLVMMod) {
    std::string Message;
    raw_string_ostream OS(Message);
    Err.print("feme-run", OS);
    return createStringError(inconvertibleErrorCode(), "%s", Message.c_str());
  }
  return feme::Module::fromLLVMIR(std::move(LLVMMod));
}

std::vector<uint8_t> buildRootConstantBytes(const HeapFile &Heap) {
  std::vector<uint8_t> Bytes(Heap.RootConstants.size() * sizeof(uint32_t));
  if (!Bytes.empty())
    memcpy(Bytes.data(), Heap.RootConstants.data(), Bytes.size());
  return Bytes;
}

/// Runs `--object` mode (see the file comment above): loads \p Filename as
/// a real compiled object file, resolves \p EntryPoint's (or "main"'s)
/// `feme_cpu_entry_<name>` symbol in it, and dispatches \p GroupCount
/// groups against it through `feme::cpu::runDispatch`, printing the
/// resulting heap contents the same way the JIT path's `main` does.
/// \p Heap's `bindings` must be empty: with no IR/metadata surviving
/// compilation, this mode has no `ResourceInfo` to place a traditionally-
/// bound resource's reserved prefix, so only `Heap.ResourceHeap`'s logical
/// dynamic heap is usable (an empty `ResourceInfo` below means no prefix
/// is reserved at all).
Error runObjectMode(StringRef Filename, StringRef EntryPoint,
                    const HeapFile &Heap, std::array<uint32_t, 3> GroupCount,
                    const HeapStorage &Storage, const ImageStorage &Images,
                    ArrayRef<FemeSamplerDescriptor> Samplers,
                    unsigned RepeatCount) {
  if (!Heap.Bindings.empty())
    return createStringError(
        inconvertibleErrorCode(),
        "'--object' does not support traditional bindings (heap YAML "
        "'bindings'): no compiled-object metadata records their reserved "
        "heap prefix; describe every resource under 'resource-heap' "
        "instead");
  if (!Heap.ImageBindings.empty() || !Heap.SamplerBindings.empty())
    return createStringError(
        inconvertibleErrorCode(),
        "'--object' does not support traditional image/sampler bindings "
        "(heap YAML 'image-bindings'/'sampler-bindings'): no "
        "compiled-object metadata records their reserved heap prefix; "
        "describe every image/sampler under 'images'/'samplers' instead");

  ErrorOr<std::unique_ptr<MemoryBuffer>> BufOrErr =
      MemoryBuffer::getFileOrSTDIN(Filename, /*IsText=*/false);
  if (std::error_code EC = BufOrErr.getError())
    return createStringError(EC, "could not open '%s': %s",
                             Filename.str().c_str(), EC.message().c_str());

  Expected<std::unique_ptr<orc::LLJIT>> JIT = orc::LLJITBuilder().create();
  if (!JIT)
    return JIT.takeError();
#ifdef FEME_RUN_HAS_FP16_BUILTINS
  // Generic x64 AOT code cannot assume F16C, and the Windows CRT does not
  // export these compiler runtime helpers.
  orc::MangleAndInterner Mangle((*JIT)->getExecutionSession(),
                                (*JIT)->getDataLayout());
  orc::SymbolMap Builtins;
  auto Flags = JITSymbolFlags::Exported | JITSymbolFlags::Callable;
  Builtins[Mangle("__extendhfsf2")] = {
      orc::ExecutorAddr::fromPtr(&__extendhfsf2), Flags};
  Builtins[Mangle("__truncsfhf2")] = {orc::ExecutorAddr::fromPtr(&__truncsfhf2),
                                      Flags};
  if (Error E =
          (*JIT)->getMainJITDylib().define(orc::absoluteSymbols(Builtins)))
    return E;
#endif
  if (Error E = (*JIT)->addObjectFile(std::move(*BufOrErr)))
    return E;

  std::string SymbolName =
      "feme_cpu_entry_" + (EntryPoint.empty() ? "main" : EntryPoint).str();
  Expected<orc::ExecutorAddr> EntryAddr = (*JIT)->lookup(SymbolName);
  if (!EntryAddr)
    return EntryAddr.takeError();

  std::vector<uint8_t> RootConstantBytes = buildRootConstantBytes(Heap);
  DispatchResources Resources;
  Resources.ResourceHeap = Storage.Descriptors;
  Resources.ImageHeap = Images.Descriptors;
  Resources.SamplerHeap = Samplers;
  Resources.RootConstants = RootConstantBytes;
  for (unsigned I = 0; I != RepeatCount; ++I) {
    runDispatch(EntryAddr->toPtr<EntryPointFn>(), ResourceInfo{}, Resources,
                GroupCount);
    printHeapContents(outs(), Heap, Storage, /*BindingsStorage=*/{}, Images,
                      Samplers);
  }
  return Error::success();
}

} // namespace

int main(int argc, char **argv) {
  InitLLVM X(argc, argv);

  cl::opt<std::string> InputFilename(
      cl::Positional, cl::Required,
      cl::desc("<input .ll/.bc file, DXIL bitcode, DXIL/legacy DXBC container, "
               "or SPIR-V binary module>"));
  cl::opt<std::string> HeapFilename(
      "heap", cl::desc("The resource-heap YAML file (see feme-run's own "
                       "file comment)"));
  cl::opt<bool> InspectRootSignature(
      "inspect-root-signature",
      cl::desc("Print a checked Root Signature 1.0/1.1 binding plan from a "
               "serialized root blob or DXBC/DXIL container; do not dispatch"));
  cl::opt<unsigned> WaveSize(
      "wave-size", cl::init(0),
      cl::desc("The wave size to compile at; 0 resolves it from the "
               "module/host"));
  cl::opt<std::string> GroupCountStr(
      "groups", cl::init("1,1,1"),
      cl::desc("The dispatch's group count, as 'X,Y,Z'"));
  cl::opt<unsigned> RepeatCount(
      "repeat", cl::init(1),
      cl::desc("Run this many completed dispatches using the same compiled "
               "code and resources, printing the heap after each (must be "
               "positive; resources are not reset)"));
  cl::opt<std::string> EntryPoint(
      "entry-point",
      cl::desc("The compute entry point to run, if the module has more "
               "than one"));
  cl::opt<bool> Reference(
      "reference",
      cl::desc("Run the shader one invocation at a time through the "
               "unwidened module instead of Phases 3/4 -- the ground truth "
               "the CFG restructurization test suite diffs against (see "
               "the 'CFG restructurization test suite' section of "
               "feme/docs/FeMeCPUDesign.md). --wave-size is ignored."));
  cl::opt<bool> RootSignatureConstants(
      "root-signature-constants",
      cl::desc("Select the sole visible inline-constant parameter from the "
               "root signature, without inferred cbuffer promotion"));
  cl::opt<bool> ObjectMode(
      "object",
      cl::desc("Treat <input> as a real compiled object file (the output "
               "of 'feme --target=<host-triple>') instead of IR/DXIL to "
               "JIT-compile, and dispatch its already-compiled "
               "feme_cpu_entry_<name> symbol directly (see feme-run's own "
               "file comment). --wave-size/--reference are ignored; heap "
               "YAML 'bindings' are rejected."));
  cl::opt<char> OptLevel(
      "O", cl::Prefix, cl::init('2'),
      cl::desc("The optimization level JITEngine's post-CPU-lowering "
               "OptimizerPipeline pass runs at. [-O0, -O1, -O2, or -O3] "
               "(default = '-O2', matching the level this tool always ran "
               "at before this option existed)"));

  cl::ParseCommandLineOptions(argc, argv,
                              "FeMe CPU target JIT/dispatch runner\n");

  if (InspectRootSignature) {
    if (HeapFilename.getNumOccurrences() || WaveSize.getNumOccurrences() ||
        GroupCountStr.getNumOccurrences() || RepeatCount.getNumOccurrences() ||
        EntryPoint.getNumOccurrences() || Reference.getNumOccurrences() ||
        ObjectMode.getNumOccurrences() || OptLevel.getNumOccurrences() ||
        RootSignatureConstants.getNumOccurrences()) {
      errs() << "feme-run: '--inspect-root-signature' cannot be combined with "
                "dispatch options\n";
      return 1;
    }
    auto Buffer = MemoryBuffer::getFile(InputFilename);
    if (!Buffer) {
      errs() << "feme-run: " << Buffer.getError().message() << '\n';
      return 1;
    }
    auto Plan = feme::dxil::RootBindingPlan::read((*Buffer)->getBuffer());
    if (!Plan) {
      errs() << "feme-run: " << toString(Plan.takeError()) << '\n';
      return 1;
    }
    Plan->print(outs());
    return 0;
  }

  if (RepeatCount == 0) {
    errs() << "feme-run: '--repeat' must be positive\n";
    return 1;
  }
  if (ObjectMode && RootSignatureConstants.getNumOccurrences()) {
    errs() << "feme-run: '--root-signature-constants' is a compile option "
              "and cannot be combined with '--object'\n";
    return 1;
  }

  std::optional<CodeGenOptLevel> ResolvedOptLevel =
      CodeGenOpt::parseLevel(OptLevel);
  if (!ResolvedOptLevel) {
    errs() << "feme-run: '-O" << OptLevel
           << "' is not a valid optimization level (expected 0-3)\n";
    return 1;
  }

  InitializeNativeTarget();
  InitializeNativeTargetAsmPrinter();

  HeapFile Heap;
  if (!HeapFilename.empty()) {
    Expected<HeapFile> Parsed = readHeapFile(HeapFilename);
    if (!Parsed) {
      errs() << "feme-run: " << toString(Parsed.takeError()) << "\n";
      return 1;
    }
    Heap = std::move(*Parsed);
  }

  SmallVector<StringRef, 3> GroupCountParts;
  StringRef(GroupCountStr).split(GroupCountParts, ',');
  std::array<uint32_t, 3> GroupCount{1, 1, 1};
  for (unsigned I = 0; I != std::min<size_t>(3, GroupCountParts.size()); ++I)
    if (GroupCountParts[I].getAsInteger(10, GroupCount[I])) {
      errs() << "feme-run: '--groups' must be three comma-separated "
                "integers\n";
      return 1;
    }

  Expected<HeapStorage> Storage = buildHeapStorage(Heap);
  if (!Storage) {
    errs() << "feme-run: " << toString(Storage.takeError()) << "\n";
    return 1;
  }

  Expected<ImageStorage> Images = buildImageStorage(Heap.Images);
  if (!Images) {
    errs() << "feme-run: " << toString(Images.takeError()) << "\n";
    return 1;
  }

  Expected<std::vector<FemeSamplerDescriptor>> Samplers =
      buildSamplerStorage(Heap.Samplers);
  if (!Samplers) {
    errs() << "feme-run: " << toString(Samplers.takeError()) << "\n";
    return 1;
  }

  if (ObjectMode) {
    if (Error E = runObjectMode(InputFilename, EntryPoint, Heap, GroupCount,
                                *Storage, *Images, *Samplers, RepeatCount)) {
      errs() << "feme-run: " << toString(std::move(E)) << "\n";
      return 1;
    }
    return 0;
  }

  feme::Context Ctx;
  // See feme.cpp's identical installation: Context itself installs no
  // default handler, so any CLI tool that wants diagnostics printed must
  // install one of its own.
  Ctx.setDiagnosticHandler([](const feme::Diagnostic &D) {
    errs() << "feme-run: "
           << (D.Severity == feme::DiagnosticSeverity::Warning ? "warning"
                                                               : "note")
           << ": " << D.Message << "\n";
  });
  Expected<feme::Module> Mod = loadModule(InputFilename, Ctx);
  if (!Mod) {
    errs() << "feme-run: " << toString(Mod.takeError()) << "\n";
    return 1;
  }

  JITOptions Opts;
  Opts.WaveSize = WaveSize;
  Opts.EntryPoint = EntryPoint;
  Opts.Reference = Reference;
  Opts.UseRootSignatureForConstants = RootSignatureConstants;
  Opts.OptLevel = *ResolvedOptLevel;

  Expected<std::unique_ptr<JITEngine>> Engine =
      JITEngine::create(Ctx, std::move(*Mod), Opts);
  if (!Engine) {
    errs() << "feme-run: " << toString(Engine.takeError()) << "\n";
    return 1;
  }

  Expected<std::vector<BindingStorage>> BindingsStorage =
      buildBindingStorage(Heap);
  if (!BindingsStorage) {
    errs() << "feme-run: " << toString(BindingsStorage.takeError()) << "\n";
    return 1;
  }
  std::vector<BoundResourceBinding> Bindings =
      toBoundResourceBindings(*BindingsStorage);
  Expected<std::vector<ImageBindingStorage>> ImageBindingsStorage =
      buildImageBindingStorage(Heap);
  if (!ImageBindingsStorage) {
    errs() << "feme-run: " << toString(ImageBindingsStorage.takeError())
           << "\n";
    return 1;
  }
  std::vector<BoundImageBinding> ImageBindings =
      toBoundImageBindings(*ImageBindingsStorage);
  Expected<std::vector<SamplerBindingStorage>> SamplerBindingsStorage =
      buildSamplerBindingStorage(Heap);
  if (!SamplerBindingsStorage) {
    errs() << "feme-run: " << toString(SamplerBindingsStorage.takeError())
           << "\n";
    return 1;
  }
  std::vector<BoundSamplerBinding> SamplerBindings =
      toBoundSamplerBindings(*SamplerBindingsStorage);
  std::vector<uint8_t> RootConstantBytes = buildRootConstantBytes(Heap);

  DispatchResources Resources;
  Resources.ResourceHeap = Storage->Descriptors;
  Resources.BoundResources = Bindings;
  Resources.BoundImages = ImageBindings;
  Resources.BoundSamplers = SamplerBindings;
  Resources.RootConstants = RootConstantBytes;
  Resources.ImageHeap = Images->Descriptors;
  Resources.SamplerHeap = *Samplers;

  for (unsigned I = 0; I != RepeatCount; ++I) {
    if (Error E = (*Engine)->dispatch(Resources, GroupCount)) {
      errs() << "feme-run: " << toString(std::move(E)) << "\n";
      return 1;
    }
    printHeapContents(outs(), Heap, *Storage, *BindingsStorage, *Images,
                      *Samplers, *ImageBindingsStorage,
                      *SamplerBindingsStorage);
  }
  return 0;
}
