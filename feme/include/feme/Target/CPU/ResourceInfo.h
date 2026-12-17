//===- ResourceInfo.h - FeMe CPU target resource-usage info -----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM
// Exceptions. See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file declares `feme::cpu::ResourceInfo`, the reader for the heap-usage
// information `feme::cpu::ResourceLoweringPass` records (see "Heap usage
// discovery" in feme/docs/FeMeCPUDesign.md), and `feme::cpu::
// StageArtifactInfo`, the versioned, object-file-friendly form of the same
// information plus the execution-shape fields ("Kernel ABI") an AOT host
// needs before it can dispatch a compiled entry point at all.
//
// Two representations exist because they serve different consumers at
// different times, per "Heap usage discovery":
//
//  - `ResourceInfo::fromModule` reads the `!feme.cpu.resources` named
//    metadata node directly, which only exists while the module is still
//    LLVM IR -- this is what the JIT path uses, since it never loses the
//    module.
//  - `StageArtifactInfo` is what survives into an object file: a versioned,
//    read-only byte layout, exposed under the module as a data symbol named
//    `feme_cpu_info_<entry>` (`getArtifactSymbolName`/`emitArtifactGlobal`).
//    An AOT host that only has the compiled object reads this back with
//    `parseArtifact`; there is no metadata left for it to read at that
//    point. `readArtifactGlobal` is the JIT-adjacent, still-in-IR analogue,
//    used to test the byte format's round trip without going through actual
//    object-file codegen.
//
// Both report the same fields (`ResourceInfo`'s are a strict subset of
// `StageArtifactInfo`'s), so a host is never told less because it chose the
// object-file path over the JIT one.
//
// `StageArtifactInfo` (roadmap R22) generalizes what was, before this
// milestone, a compute-only `ArtifactInfo`: it is tagged with the
// `feme::ShaderStage` that produced it, carries the entry point's serialized
// `feme::EntrySignature` (feme/include/feme/Core/Signature.h), and summarizes
// stage side effects so the same structure and serialization can describe a
// compute, vertex, or fragment artifact. Roadmap R28 now populates `Stage`
// and `Signature` for stage-aware `CompiledStage`s; the layout existed from the
// start so that milestone did not need another ABI break.
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TARGET_CPU_RESOURCEINFO_H
#define FEME_TARGET_CPU_RESOURCEINFO_H

#include "feme/Core/ShaderStage.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace llvm {
class Function;
class GlobalVariable;
class Module;
} // namespace llvm

namespace feme::cpu {

/// The declared thread-group dimensions (an entry point's `hlsl.numthreads`
/// function attribute), or `{1, 1, 1}` if \p F declares none, or the
/// attribute is not exactly three comma-separated integers. Shared by
/// `feme::cpu::CompiledStage::create` (resolving the shape it compiles
/// against) and `feme::Driver`'s AOT retargeting path (resolving the same
/// shape for `StageArtifactInfo` reflection, see "Heap usage discovery" in
/// feme/docs/FeMeCPUDesign.md), so both stay in agreement about what a
/// missing/malformed attribute means.
std::array<uint32_t, 3> getDeclaredGroupSize(const llvm::Function &F);

/// The side-effect-summary bits of `StageArtifactInfo::Flags` that
/// \p F's use of the `feme.stage.*` family (feme/include/feme/Core/
/// StageOps.h) implies: whether it calls `feme.stage.discard`/`.demote`/
/// `.is_helper` anywhere in its body. Every compute entry point today
/// reports none of these (only R20's vertex/fragment canonicalization ever
/// introduces such a call), but the scan itself is stage-agnostic, so this
/// is ready for roadmap R27/R28 to reuse once `CompiledStage` compiles
/// those stages too.
///
/// Also reports `FEME_CPU_ARTIFACT_USES_MEMORY_SIDE_EFFECTS` (roadmap L329):
/// whether \p F's body contains a genuine observable memory write -- a
/// `StoreInst`/`AtomicRMWInst`/`AtomicCmpXchgInst` through a pointer that
/// does not trace back to a local `alloca` (through any chain of `GEP`/
/// bitcast/addrspacecast instructions). At the point this runs (before
/// `CanonicalizeStagePass`), stage I/O (`SV_Position`/`SV_Target`/etc.)
/// reads and writes are already `feme.stage.{input,output}.load`/`.store`
/// calls, not raw loads/stores (see `StageOps.h`), so any raw store/atomic
/// still present can only be a write through a real resource pointer (an
/// SSBO/UAV buffer or image descriptor) or a local-variable spill -- this
/// scan's only job is telling those two apart.
///
/// Also reports `FEME_CPU_ARTIFACT_USES_EARLY_FRAGMENT_TESTS` (roadmap
/// L356): a verbatim read of \p F's own `feme.fragment.early_fragment_
/// tests` bare function attribute (`ConvertSPIRVToLLVMPass.cpp` attaches
/// it whenever the entry point's SPIR-V module declared the
/// `EarlyFragmentTests` execution mode), not anything derived from a scan
/// of the body like the other bits above.
uint32_t computeSideEffectFlags(const llvm::Function &F);

/// Which of the three physical heaps a `BoundResourceRange`'s slots belong
/// to. The three are separate arrays with independently numbered slots
/// (`FemeShaderResources::ResourceHeap`/`ImageHeap`/`SamplerHeap`), so a
/// range's `HeapBase` is only meaningful together with its class -- an
/// image range's base 0 and a buffer range's base 0 name different storage.
enum class BoundResourceClass : uint32_t {
  /// A `FemeDescriptor` in the resource heap: every buffer kind.
  Buffer = 0,
  /// A `FemeImageDescriptor` in the image heap.
  Image = 1,
  /// A `FemeSamplerDescriptor` in the sampler heap.
  Sampler = 2,
};

/// DXIL register namespace, separate from the physical descriptor heap.
/// Unspecified represents shared namespaces (SPIR-V descriptor sets) and
/// legacy unqualified host bindings.
enum class BoundResourceNamespace : uint32_t {
  Unspecified = 0,
  SRV = 1,
  UAV = 2,
  CBV = 3,
};

/// One traditionally-bound resource range's assignment in the reserved heap
/// prefix `feme::cpu::BoundResourceNormalizationPass` builds (see
/// "Bound-resource normalization" in feme/docs/FeMeCPUDesign.md): source
/// register space and base register, the range's declared array length, the
/// heap its slots live in, and the contiguous base slot it was assigned
/// there. For a UINT32_MAX range, HeapBase is its reflection-table index,
/// not a compile-time physical slot; PreparedDispatch resolves the actual
/// extent from runtime descriptors. A host materializing a physical heap
/// matches its own bound resources by (Namespace, Space, BaseRegister).
/// Finite ranges use HeapBase + j; variable ranges use the prepared table's
/// physical base + j in the heap Class names.
struct BoundResourceRange {
  uint32_t Space = 0;
  uint32_t BaseRegister = 0;
  uint32_t RangeSize = 0;
  uint32_t HeapBase = 0;
  BoundResourceClass Class = BoundResourceClass::Buffer;
  BoundResourceNamespace Namespace = BoundResourceNamespace::Unspecified;
};

/// One entry point's descriptor-heap usage, as
/// `feme::cpu::ResourceLoweringPass` discovers it and records in the
/// `!feme.cpu.resources` named metadata node (see "Heap usage discovery" in
/// feme/docs/FeMeCPUDesign.md).
struct ResourceInfo {
  std::string EntryName;
  /// The root constant block's required byte span, or 0 if the shader reads
  /// none.
  uint32_t RootConstantSize = 0;
  /// The root constant binding's source register space and base register
  /// (roadmap R25: any single binding is recognized, not just the default
  /// `(b0, space0)`), meaningful only when `RootConstantSize != 0`.
  uint32_t RootConstantSpace = 0;
  uint32_t RootConstantRegister = 0;
  /// (Roadmap H6u) The lowest byte any of this shader's recognized push-
  /// constant accesses actually reads -- 0 for a DXIL root constant (whose
  /// register-bound view always starts its own span at byte 0) and for a
  /// SPIR-V push-constant block with no declared leading `layout(offset=N)`
  /// gap, but nonzero whenever a SPIR-V push-constant block's own reflected
  /// struct declares one (e.g. one shader stage's own share of a larger
  /// block several stages share, each reading only its own portion, at
  /// increasing offsets -- exactly `VK_EXT_mesh_shader`'s own task/mesh
  /// pipeline stage split). `RootConstantSize` alone cannot express this:
  /// it is always the highest accessed byte, so a shader accessing only
  /// `[12, 20)` reports `RootConstantSize == 20` the same as one accessing
  /// `[0, 20)` would -- `pushConstantsCoverRootConstantSize` needs both
  /// ends to check only the byte range a shader can actually reach, not the
  /// wider, unconditionally-from-0 span an earlier version of that check
  /// assumed every shader's own root-constant access always started at.
  uint32_t RootConstantMinOffset = 0;
  /// Whether the shader reads the sampler heap: set when the shader samples
  /// through a bound (`BoundResourceClass::Sampler`) or heap-indexed
  /// sampler descriptor.
  bool UsesSamplerHeap = false;
  /// The heap indices the shader reads through a compile-time-constant
  /// descriptor index, sorted and deduplicated. A dynamically-indexed
  /// access contributes nothing here -- it is still recorded as heap usage
  /// (`RootConstantSize`/`UsesSamplerHeap` cover the parts that are always
  /// knowable), just not as one of these specific indices.
  std::vector<uint32_t> StaticHeapIndices;
  /// The total size of the reserved resource-heap prefix
  /// `feme::cpu::BoundResourceNormalizationPass` builds for this shader's
  /// traditionally-bound resources, or 0 if it uses none (see
  /// "Bound-resource normalization"). A host materializing a physical
  /// resource heap must place its logical dynamic heap starting at this
  /// index (see "Descriptor heaps").
  uint32_t ReservedResourceHeapSize = 0;
  /// The same, for the image and sampler heaps: the reserved prefix each
  /// needs for this shader's bound (`BoundResourceClass::Image`/`Sampler`)
  /// ranges, or 0 if it binds none. A host's logical dynamic image/sampler
  /// heap starts at these indices, exactly as it does for buffers.
  uint32_t ReservedImageHeapSize = 0;
  uint32_t ReservedSamplerHeapSize = 0;
  /// Each traditionally-bound range's assignment within the reserved
  /// prefix of the heap its `Class` names.
  std::vector<BoundResourceRange> BoundRanges;

  /// Reads \p EntryName's entry from \p M's `!feme.cpu.resources` metadata,
  /// or `std::nullopt` if that entry (or the node itself) isn't present --
  /// e.g. because \p EntryName's function doesn't access any descriptor-heap
  /// resource, so `ResourceLoweringPass` never rewrote it. Also merges in
  /// \p EntryName's `!feme.cpu.bound_resources` entry, if
  /// `feme::cpu::BoundResourceNormalizationPass` recorded one.
  static std::optional<ResourceInfo> fromModule(const llvm::Module &M,
                                                llvm::StringRef EntryName);
};

/// Read-only execution reflection, borrowing either compiler-owned containers
/// or admitted artifact storage. All referenced storage must outlive the view.
struct ResourceInfoView {
  llvm::StringRef EntryName;
  uint32_t RootConstantSize = 0;
  uint32_t RootConstantSpace = 0;
  uint32_t RootConstantRegister = 0;
  uint32_t RootConstantMinOffset = 0;
  bool UsesSamplerHeap = false;
  llvm::ArrayRef<uint32_t> StaticHeapIndices;
  uint32_t ReservedResourceHeapSize = 0;
  uint32_t ReservedImageHeapSize = 0;
  uint32_t ReservedSamplerHeapSize = 0;
  llvm::ArrayRef<BoundResourceRange> BoundRanges;

  ResourceInfoView() = default;
  ResourceInfoView(const ResourceInfo &Info)
      : EntryName(Info.EntryName), RootConstantSize(Info.RootConstantSize),
        RootConstantSpace(Info.RootConstantSpace),
        RootConstantRegister(Info.RootConstantRegister),
        RootConstantMinOffset(Info.RootConstantMinOffset),
        UsesSamplerHeap(Info.UsesSamplerHeap),
        StaticHeapIndices(Info.StaticHeapIndices),
        ReservedResourceHeapSize(Info.ReservedResourceHeapSize),
        ReservedImageHeapSize(Info.ReservedImageHeapSize),
        ReservedSamplerHeapSize(Info.ReservedSamplerHeapSize),
        BoundRanges(Info.BoundRanges) {}
};

/// The current version of the `StageArtifactInfo` byte layout. Bumped
/// whenever that layout changes incompatibly; `parseArtifact` rejects any
/// other value rather than guessing at a different field order.
///
/// Version 2 (roadmap milestone 11) added `ReservedResourceHeapSize` and the
/// `BoundRanges` counted tail (see "Bound-resource normalization" in
/// feme/docs/FeMeCPUDesign.md): an AOT host materializing a physical
/// resource heap for a bound-resource shader needs both to place its bound
/// descriptors and its logical dynamic heap correctly.
///
/// Version 3 (roadmap R22) generalized the compute-only `ArtifactInfo` into
/// `StageArtifactInfo`, adding `Stage` and `Signature`: a stage-tagged
/// artifact and the entry point's serialized `feme::EntrySignature` (empty
/// for a stage/milestone that does not populate one yet), plus new
/// `Flags` bits summarizing the entry's use of `feme.stage.discard`/
/// `.demote`/`.is_helper`.
///
/// Version 4 (roadmap R25) added `RootConstantSpace`/`RootConstantRegister`:
/// root-constant support now recognizes any single register binding rather
/// than only the default `(b0, space0)`, so a host needs to be told which
/// one a given `RootConstantSize` corresponds to.
///
/// Version 5 (roadmap R30's SPIR-V image/sampler completion) added
/// `ReservedImageHeapSize`/`ReservedSamplerHeapSize` and gave every
/// `BoundResourceRange` a `BoundResourceClass`: a bound sampled image or
/// sampler is assigned a slot in the image or sampler heap, not the
/// buffer-oriented resource heap, so a host cannot place either from the
/// version 4 layout's fields alone.
///
/// Version 6 (roadmap H6u) added `RootConstantMinOffset`: a pipeline-layout
/// push-constant-coverage check reading only `RootConstantSize` cannot tell
/// a shader that accesses `[0, RootConstantSize)` apart from one that
/// accesses only `[RootConstantMinOffset, RootConstantSize)`, wrongly
/// requiring a stage-visible `VkPushConstantRange` to cover bytes the
/// shader never actually reads whenever a SPIR-V push-constant block
/// declares a nonzero leading `layout(offset=N)` (see `ResourceInfo::
/// RootConstantMinOffset`'s own comment).
///
/// Version 7 (roadmap L356) added `FEME_CPU_ARTIFACT_USES_EARLY_FRAGMENT_
/// TESTS` to `ArtifactFlagBits`: whether the entry point's SPIR-V module
/// declared the `EarlyFragmentTests` execution mode (GLSL's `layout(early_
/// fragment_tests) in;`) for it, letting `Executor.cpp`'s `UseEarlyDepth
/// Stencil` tell an *explicit* request (which the spec mandates honoring
/// even when the fragment stage discards or has other observable side
/// effects) apart from its own automatic optimization-only inference
/// (which must still decline whenever either is present, see
/// `UseEarlyDepthStencil`'s own comment).
///
/// Version 8 adds a register namespace to each bound range, so DXIL SRVs
/// and UAVs with equal register numbers cannot alias in host preparation.
/// Version 9 admits descriptor-backed CBVs in their separate namespace.
/// Version 10 adds component mappings to the buffer descriptor layout.
/// Version 11 admits descriptor-controlled saturating integer stores.
/// Version 12 admits SRV/UAV namespaces on image ranges.
/// Version 13 makes single-mip 3D storage accesses honor a depth-slice origin.
/// Version 14 admits format-default channels for Direct3D UAV OOB loads.
/// Version 15 admits format-converted Direct3D RGBA8 UNORM border colors.
/// Version 16 adds an optional executed-access guard to buffer descriptors.
/// Version 17 extends executed-access guards to image descriptors.
/// Version 18 adds optional cooperative compute execution.
/// Version 19 adds opt-in runtime bound-range lookup to compute arguments.
/// Version 21 adds tile residency to buffer and image descriptors, read by
/// residency-status accesses.
constexpr uint32_t ArtifactAbiVersion = 21;

/// Bits of `StageArtifactInfo::Flags`, mirrored in the serialized byte
/// layout.
enum ArtifactFlagBits : uint32_t {
  FEME_CPU_ARTIFACT_USES_SAMPLER_HEAP = 1u << 0,
  /// Set if the entry point calls `feme.stage.discard` anywhere in its
  /// body (see `computeSideEffectFlags`).
  FEME_CPU_ARTIFACT_USES_DISCARD = 1u << 1,
  /// Set if the entry point calls `feme.stage.demote` anywhere in its
  /// body.
  FEME_CPU_ARTIFACT_USES_DEMOTE = 1u << 2,
  /// Set if the entry point calls `feme.stage.is_helper` anywhere in its
  /// body.
  FEME_CPU_ARTIFACT_USES_HELPER = 1u << 3,
  /// Set if the entry point's body contains any `StoreInst`/
  /// `AtomicRMWInst`/`AtomicCmpXchgInst` writing through a pointer that
  /// does not trace back to a local `alloca` (see `computeSideEffectFlags`'s
  /// own comment for why this, specifically, is the signal that
  /// distinguishes an observable memory side effect -- e.g. an SSBO/UAV
  /// buffer or image store, or an atomic against one -- from an ordinary
  /// local-variable spill/scratch write the early depth/stencil-test
  /// optimization can still safely skip).
  FEME_CPU_ARTIFACT_USES_MEMORY_SIDE_EFFECTS = 1u << 4,
  /// Set if the entry point's SPIR-V module declared the
  /// `EarlyFragmentTests` execution mode for it (GLSL's `layout(early_
  /// fragment_tests) in;`), read back off the `feme.fragment.early_
  /// fragment_tests` bare passthrough function attribute
  /// `ConvertSPIRVToLLVMPass.cpp` attaches (roadmap L356). Unlike the
  /// three `feme.stage.*`-derived bits above, this one is not computed
  /// from the function body at all -- it is a verbatim carry of the
  /// SPIR-V module's own explicit declaration, which `Executor.cpp`'s
  /// `UseEarlyDepthStencil` honors unconditionally (per spec, the
  /// application's own explicit request overrides every one of the
  /// automatic-eligibility checks the other `FEME_CPU_ARTIFACT_USES_*`
  /// bits exist to drive, discard/memory-side-effects included).
  FEME_CPU_ARTIFACT_USES_EARLY_FRAGMENT_TESTS = 1u << 5,
};

/// The versioned, object-file-friendly artifact `emitArtifactGlobal` writes
/// and `parseArtifact` reads back (see the file comment above and "Heap
/// usage discovery" in feme/docs/FeMeCPUDesign.md). Every field here is
/// part of the CPU target's AOT ABI, in the same sense
/// feme/include/feme/Target/CPU/RuntimeABI.h's structs are: layout and field
/// order must stay in sync with `serializeArtifact`/`parseArtifact`.
///
/// `WaveSize`, `GroupSize`, `GroupSharedSize` and `GroupSharedAlign` were
/// part of the versioned layout from the start, but left populated with 0
/// until roadmap milestone R22: `feme::cpu::CompiledStage::getArtifactInfo`
/// (the JIT-adjacent path) and `feme::Driver`'s CPU-target retargeting path
/// (the AOT path, ResourceInfo.cpp -> `emitArtifactGlobal`) now both supply
/// them from the same already-resolved wave size/thread-group size and
/// `feme::cpu::getGroupSharedRequirements` (feme/include/feme/Transforms/
/// CPU/GroupSharedInfo.h), so a host sees identical reflection regardless
/// of which path produced the compiled code.
///
/// `Stage` and `Signature` generalize this compute-only structure into a
/// stage-tagged one (roadmap R22); stage-aware `CompiledStage`s populate both,
/// while the compute-only compatibility paths leave the defaults (`Compute` /
/// empty) unless a caller sets them explicitly.
struct StageArtifactInfo {
  ShaderStage Stage = ShaderStage::Compute;
  uint32_t WaveSize = 0;
  uint32_t GroupSize[3] = {0, 0, 0};
  uint32_t GroupSharedSize = 0;
  uint32_t GroupSharedAlign = 0;
  uint32_t RootConstantSize = 0;
  /// See `ResourceInfo::RootConstantSpace`/`RootConstantRegister`.
  uint32_t RootConstantSpace = 0;
  uint32_t RootConstantRegister = 0;
  /// See `ResourceInfo::RootConstantMinOffset`.
  uint32_t RootConstantMinOffset = 0;
  uint32_t Flags = 0;
  std::vector<uint32_t> StaticHeapIndices;
  /// See `ResourceInfo::ReservedResourceHeapSize`/`ReservedImageHeapSize`/
  /// `ReservedSamplerHeapSize`/`BoundRanges`.
  uint32_t ReservedResourceHeapSize = 0;
  uint32_t ReservedImageHeapSize = 0;
  uint32_t ReservedSamplerHeapSize = 0;
  std::vector<BoundResourceRange> BoundRanges;
  /// The entry point's serialized `feme::EntrySignature`
  /// (`feme::serializeSignature`), or empty if none is attached.
  std::vector<uint8_t> Signature;

  /// Builds the execution-shape-agnostic fields of a `StageArtifactInfo`
  /// from \p Info, leaving `Stage` at its default (`Compute`), `Signature`
  /// empty, and `WaveSize`/`GroupSize`/`GroupSharedSize`/`GroupSharedAlign`
  /// at their default (0) -- a caller that also knows the resolved
  /// execution shape (`feme::cpu::CompiledStage::getArtifactInfo`,
  /// `feme::Driver`'s CPU retargeting path) sets those itself afterward.
  static StageArtifactInfo fromResourceInfo(ResourceInfoView Info);
};

/// The AOT artifact symbol name for an entry point named \p EntryName (see
/// "Heap usage discovery"): `feme_cpu_info_<entry>`.
std::string getArtifactSymbolName(llvm::StringRef EntryName);

/// Serializes \p Info to the byte layout `parseArtifact` reads back: a
/// little-endian `ArtifactAbiVersion`, then \p Info's fields in declaration
/// order, then \p Info.StaticHeapIndices's/`BoundRanges`'s/`Signature`'s
/// counts followed by each tail's own contents (see "Heap usage
/// discovery").
std::vector<uint8_t> serializeArtifact(const StageArtifactInfo &Info);

/// Parses \p Bytes as a serialized `StageArtifactInfo`, or an `Error` if it
/// is too short, has a heap-index/bound-range/signature-length count
/// inconsistent with its length, declares an ABI version other than
/// `ArtifactAbiVersion`, or names a `feme::ShaderStage` this build does not
/// know.
llvm::Expected<StageArtifactInfo> parseArtifact(llvm::ArrayRef<uint8_t> Bytes);

/// Emits \p Info as a read-only data global named
/// `getArtifactSymbolName(EntryName)` in \p M, containing
/// `serializeArtifact(Info)`'s bytes. This is what survives compilation to
/// an object file for an AOT host to read back with `parseArtifact`; see
/// the file comment above.
llvm::GlobalVariable *emitArtifactGlobal(llvm::Module &M,
                                         llvm::StringRef EntryName,
                                         const StageArtifactInfo &Info);

/// Reads back the artifact global `emitArtifactGlobal` wrote for
/// \p EntryName in \p M, or `std::nullopt` if no such global exists. This is
/// the JIT-adjacent, still-in-IR analogue of an AOT host reading the symbol
/// out of an object file -- see the file comment above for why both exist.
std::optional<StageArtifactInfo> readArtifactGlobal(const llvm::Module &M,
                                                    llvm::StringRef EntryName);

} // namespace feme::cpu

#endif // FEME_TARGET_CPU_RESOURCEINFO_H
