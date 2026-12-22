# FeMe CPU Target Design

## Status

Roadmap milestone 1 (scaffolding + raised-IR contract + ABI header),
milestone 2 (uniformity analysis), milestone 3 (resource canonicalization +
scalar helper IR), milestone 4 (uniform-control-flow end-to-end at
`W = 4`), milestone 5 (the CFG restructurization test suite), milestone 6
(linearization for divergent diamonds and loops with a divergent exit),
milestone 7 (widening for loops, masked memory ops, and the scalarization
fallback), milestone 8 (wave intrinsic lowering), milestone 9 (barriers
and groupshared memory), milestone 10 (end-to-end HLSL test coverage), and
milestone 11 (traditional bound-resource emulation) are implemented.
`feme::cpu::runPipeline`
(feme/include/feme/Target/CPU/Pipeline.h) factors the
Prepare/BoundResourceNormalization/ResourceLowering/Linearize/SIMDize/
WaveLowering/EntryWrapper sequence out of `feme::cpu::JITEngine::create`
into a function `feme::Driver::run`'s own CPU-target retargeting path
shares, so `feme --target=<a non-DXIL/SPIR-V/AMDGPU triple>` retargets a
raised shader to a real object file the same way `feme
--target=amdgcn-amd-amdhsa` already did for AMDGPU, rather than handing
raised IR straight to a host `TargetMachine` that cannot make sense of it.
This document is a companion to
[Design.md](Design.md) — it
does not restate FeMe's architecture, only the parts that are new for CPU
targets. Read the "Pipeline Abstraction", "Retargeting to Native ISA", and
"Raised LLVM IR -> AMDGPU" sections of that document first; this design is
a sibling of the latter.

Deviation: milestone 1's implementation narrowed a few things described
below; each is called out inline where it's discussed, and summarized here:

- `WaveActiveBallot` raising was deferred. It was grouped, in
  `feme::dxil::OpRaisingPass`'s own scope notes, with `IMul`/`UMul`/
  `UAddc`/`SplitDouble` as ops needing a general multi-return-value
  `extractvalue`-reconstruction mechanism this milestone did not build; it
  is not specific to wave ops and was better done once for all five than
  once for `WaveActiveBallot` alone. Roadmap step R3 added that mechanism
  (`feme::dxil::OpRaisingPass::raiseAggregateCall`) and the CPU-target
  lowering it unblocks (`feme::cpu::WaveCallKind::Ballot`/`lowerBallot` in
  WaveLowering.cpp) -- see the milestone 8 deviation note below and
  `feme/test/Tools/feme-run/HLSL/ballot.hlsl`.
- `checkSupportedRaisedOps` (see "Raised IR prerequisites" below) rejected
  every register-bound resource handle unconditionally, including the one
  the "Root constants" section carves out an exception for, until roadmap
  step R12 implemented that exception (`feme::cpu::RootConstantLoweringPass`,
  matching one `(b0, space0)` binding by default and lowering it to
  bounds-checked root-constant loads instead of rejecting it -- see that
  section's own Deviation note for the narrowing R12 itself introduced).
  Milestone 11 narrows this further still -- see its own Deviation note
  below -- by normalizing every *other*
  register-bound handle into a heap access before this check runs, rather
  than rejecting it.
- `CreateHandleFromHeap` (DXIL opcode 218) and `WaveGetLaneCount` (opcode
  112) needed wiring in `llvm/lib/Target/DirectX/DXIL.td` and
  `IntrinsicsDirectX.td` before `feme::dxil::OpRaisingPass` could raise
  them at all -- both were previously unwired `DXILOpClass`
  placeholders/intrinsics with no opcode connecting them, exactly as the
  "Raised IR prerequisites" section anticipated for `CreateHandleFromHeap`.
  Neither gained a forward-lowering (`DXILOpLowering.cpp`) path, since
  FeMe's raising only needs to parse already-lowered `dx.op.*` calls, not
  produce them.
- Milestone 11's implementation (`feme::cpu::BoundResourceNormalizationPass`)
  narrowed the design in several ways:
  - Only DXIL's `llvm.dx.resource.handlefrombinding` is normalized, and
    only for the two resource kinds `feme::cpu::ResourceLoweringPass`
    itself canonicalizes (`TypedBuffer`/`RawBuffer`). `handlefromimplicitbinding`
    has no in-tree raiser to produce it in the first place, and SPIR-V's
    `spv.resource.handlefrombinding` has no raised bindless-heap
    counterpart (`handlefromheap`) to rewrite into: `SPV_EXT_descriptor_heap`
    remains unraised (see "Resource Model"'s SPIR-V bullet), so SPIR-V
    binding-range preservation is deferred until that lands upstream and
    SPIR-V resource access executes through `feme-run` at all (see
    "Known gap" in Design.md's SPIR-V section).
  - `feme::cpu::checkSupportedRaisedOps` moved to run *after*
    `BoundResourceNormalizationPass` (in both `feme::cpu::runPipeline` and
    `feme::cpu::JITEngine::create`'s `--reference` pipeline) rather than
    before the CPU pipeline runs at all, since a finite, unambiguous
    traditional binding is no longer categorically unsupported. An
    unbounded range, a conflicting re-declaration of the same binding, or
    an unsupported resource kind is left unrewritten and still rejected by
    that check, with an updated diagnostic describing all of these cases.
  - The reserved heap prefix and each accepted range's assignment are
    published through a new `!feme.cpu.bound_resources` module metadata
    node (mirroring `!feme.cpu.resources`) and a `feme::cpu::ArtifactInfo`
    version bump (1 -> 2, adding `ReservedResourceHeapSize`/`BoundRanges`).
  - Physical-heap materialization
    (`feme::cpu::materializeResourceHeap`) lives in a new
    feme/include/feme/Target/CPU/ResourceHeap.h (part of `FeMeTargetCPU`),
    not in `libFeMeRuntimeCPU`'s `FeMeRuntimeCPU.c` as this milestone's own
    roadmap text literally suggests: that file is plain freestanding C
    compiled for the *shader's own* IR (see its file comment), with no
    dynamic allocation and no dependency on FeMe's C++ code, so it cannot
    host a `std::vector`-returning, host-side helper. `feme::cpu::JITEngine`
    and `feme-run` both call this helper instead of duplicating the logic.
  - Root constants remain unimplemented (see the bullet above); a bound
    constant buffer is therefore still an unsupported resource kind, not
    normalized by this pass, matching `feme::cpu::ResourceLoweringPass`'s
    own scope.

Deviation: roadmap step R10 closes the "SPIR-V resource access executes
through `feme-run` at all" gap the milestone 11 bullet above deferred, but
not by teaching `BoundResourceNormalizationPass` itself SPIR-V's binding
form (`SPV_EXT_descriptor_heap`, and with it a raised `spv.resource.
handlefromheap` that pass could rewrite into, remain unraised upstream, so
that deferral still stands as written). Instead, a new
`feme::cpu::SPIRVResourceLoweringPass` normalizes a SPIR-V-sourced bound
`spirv.VulkanBuffer` handle -- the storage-buffer representation
`feme::spirv::convertBufferBlockType` (see the "SPIR-V" section of
Design.md) produces for `RWStructuredBuffer<T>`/`StructuredBuffer<T>` --
directly into the same canonical `feme.cpu.resource.*` calls
`BoundResourceNormalizationPass` + `ResourceLoweringPass` jointly produce
for DXIL, in one pass rather than two: SPIR-V has no bindless heap concept
to normalize *into*, so there is no intermediate `handlefromheap` step to
split around `checkSupportedRaisedOps` the way the DXIL side does. It
covers only a flat (non-aggregate-element) storage buffer access -- a
`getpointer` immediately followed by an ordinary load/store, with no
`getelementptr` navigating the element's own fields -- matching
`ResourceLoweringPass`'s own "typed and raw buffers only" narrowing;
image/sampler resources and a structured buffer's individual fields remain
future work. `feme-run` itself gained `feme::SPIRVImporter` +
`feme::SPIRVToLLVMTranslator` wiring (mirroring its existing DXIL import),
and a small `feme::cpu::SPIRVBuiltinFoldingPass` folds the
`insertelement`-chain-then-`extractelement` idiom
`feme::spirv::createConvertSPIRVToLLVMPass` always materializes a builtin
(thread/group ID) input variable as, back into the single scalar lane a
shader actually reads -- otherwise `feme::cpu::SIMDizePass`'s pattern
matching over a resource store's value operand does not recognize it, even
though DXIL's already-scalar `llvm.dx.thread.id` never needs this. The
completion test is `test/Tools/feme-run/HLSL/front-end-equivalence.hlsl`:
one shader's DXIL and SPIR-V executions checked against the same expected
numbers.

Deviation: roadmap step R26 generalizes `feme::cpu::SPIRVResourceLoweringPass`
from the implicit range-size-1 binding the R10 deviation note above
describes to a real arrayed one, matching
`feme::cpu::BoundResourceNormalizationPass`'s own DXIL array-binding support
(see "Bound-resource normalization" below): `llvm.spv.resource.
handlefrombinding`'s own range-size and (possibly dynamic) array-index
operands are read rather than ignored, each (descriptor set, binding)
identity is assigned a contiguous run of heap slots sized by its declared
range, and an access through it is range-checked and clamped into that run
with the same overflow/out-of-range `UINT32_MAX` sentinel the DXIL pass
uses. An unbounded range (range size 0) is left un-normalized, and two
handles at the same identity disagreeing about the range size are a
conflicting declaration, both mirroring the DXIL pass's own rejections. The
array index is deliberately not cached alongside the handle -- it is
re-read from the handle's own operand at lowering time instead, avoiding
the exact stale-`Argument`-pointer bug the R25 deviation note above
describes fixing in `RootConstantLowering.cpp`, for the same reason
(`addResourceEnvParams` rebuilds the handle's function, RAUWing every
argument and erasing the original). A Vulkan *dynamic* storage/uniform
buffer offset needs no change here at all: per "Memory and Buffers" in
feme/docs/FeMeVulkanDesign.md, it is folded into `FemeDescriptor::Data` when
a host materializes a dispatch's physical heap, exactly like every other
buffer's binding offset, so the existing `BoundResourceRange`/
`materializeResourceHeap` model already carries it. `SPV_EXT_descriptor_heap`
remains unraised, so this is still a separate pass rather than a reuse of
`BoundResourceNormalizationPass`, answering FeMeVulkanDesign.md's open
question 3 in the negative for good. `test/Transforms/CPU/spirv-resource-
lowering-array.ll` covers an arrayed, dynamically-indexed binding;
`spirv-resource-lowering-unsupported.ll`/`-conflicting.ll` gain the
unbounded-range and range-size-conflict cases; and
`unittests/Transforms/CPU/SPIRVResourceLoweringTest.cpp` covers the same at
the pass level.

Deviation: milestone 2's implementation narrowed one thing described in
"Phase 2: Uniformity Analysis" below:

- `WaveTTIImpl::getValueUniformity` classifies divergence sources and
  wave-wide reductions by an explicit, enumerated list of the
  `llvm.{dx,spv}.*` intrinsic IDs FeMe's DXIL/SPIR-V raising already
  produces (see `feme::dxil::OpRaisingPass` and
  `feme::spirv::RaisedLoweringPass`), rather than a more general
  name/attribute-based rule. `WaveReadLaneFirst`
  (`llvm.dx.wave.readlane.first`) is classified `AlwaysUniform`: it
  broadcasts the lowest currently-active lane's value without an explicit
  lane-index operand. `WaveReadLaneAt` remains classified uniform under
  HLSL's uniform-index contract; SPIR-V's varying-index shuffle is separate.
  The list grows as new raised wave intrinsics are
  added; nothing about the classification itself is expected to change.
- The `gtest` coverage this analysis originally got (construct IR, assert
  `isDivergentAtDef` directly against `UniformityInfo`) was replaced with
  `FileCheck` tests against the `print<feme-cpu-uniformity>` printer's
  output instead: asserting on printed `DIVERGENT:` lines is easier to
  read and debug than a table of `EXPECT_TRUE`/`EXPECT_FALSE` calls, and
  it exercises the printer itself as a side effect. See
  `feme/test/Analysis/CPU/uniformity.ll`; there is no longer a
  `WaveUniformityTest.cpp`. The "Test strategy per phase" table below is
  updated accordingly.

Deviation: milestone 3's implementation narrowed several things described
in "Resource Model" below; each is called out inline where it's discussed,
and summarized here:

- `feme::cpu::ResourceLoweringPass` only canonicalizes the two resource
  kinds `feme::dxil::OpRaisingPass` currently reconstructs a
  `handlefromheap` for: `TypedBuffer` and `RawBuffer` (which covers both
  `ByteAddressBuffer` and `StructuredBuffer`; see "Descriptor heaps" for
  how the pass tells them apart). A constant buffer read through the heap
  is left entirely unmodified rather than canonicalized -- roadmap step R3
  added the general multi-return-value `extractvalue` reconstruction
  mechanism the milestone 1 deviation above once deferred `WaveActiveBallot`
  et al. for (`feme::dxil::OpRaisingPass::raiseAggregateCall`), but
  `dx.op.cbufferLoadLegacy` itself is not yet one of that mechanism's
  `RaisableAggregateOp` entries: it returns a whole row of dwords per call
  (a wider, differently-shaped aggregate than `IMul`/`UMul`/`UAddc`/
  `SplitDouble`/`WaveActiveBallot`'s fixed two-or-four-field structs), so
  wiring it up is left for a future change. Sampling remains a non-goal, so
  a sampler heap access is untouched for the same reason
  `feme::dxil::OpRaisingPass` never raises a `handlefromheap` for one.
- SPIR-V's bindless descriptor-heap counterpart (`SPV_EXT_descriptor_heap`)
  has no raised-IR representation yet -- only DXIL defines
  `llvm.dx.resource.handlefromheap` (see "Raised IR prerequisites") -- so
  `ResourceLoweringPass` has nothing to rewrite in a SPIR-V-sourced module
  until that lands upstream.
- The new heap/root-constant parameters `ResourceLoweringPass` appends to a
  rewritten function are threaded through the calls *within* that function
  only. Full inter-procedural threading -- a resource access reached
  through a helper function the entry point calls -- is deferred; a
  function is rewritten only if every resource access it performs is local
  to it. Raised shaders are typically already fully inlined by this point,
  so this has not been a practical limitation yet.
- Root constants were not implemented as of this milestone (this was
  already true as of milestone 1's deviation note above): every
  register-bound handle was rejected unconditionally, `!feme.cpu.
  resources`' `RootConstantSize` field was always 0, and the "Kernel ABI"'s
  `RootConstants`/`RootConstantSize` parameters `ResourceLoweringPass`
  appends were always null/0 at this stage. Roadmap step R12 implemented
  them (`feme::cpu::RootConstantLoweringPass`, see the "Root constants"
  section's own Deviation note for the narrowing it introduced); a shader
  with no other resource access gets `RootConstants`/`RootConstantSize`
  populated by that pass directly, and one that also performs bindless
  resource access gets them populated by `ResourceLoweringPass` instead
  (the two passes' env-parameter names would otherwise collide), but both
  now report a real, non-zero `RootConstantSize` when the shader actually
  reads one.
- The `libFeMeRuntimeCPU` scalar helper source (`feme/runtime/CPU/
  FeMeRuntimeCPU.c`, compiled to bitcode by clang) implements the
  typed-buffer `<4 x float>` view
  (switching between the `R32G32B32A32_FLOAT` identity format and the
  packed `R8G8B8A8_UNORM` format, to establish the format-switch pattern
  concretely and correctly) and the raw/structured `i32`/`float` views.
  Every other view/format "Descriptor formats" lists is a mechanical
  repeat of the same pattern -- "extend one helper implementation rather
  than every access site" -- added on demand as a shader actually needs
  it, rather than spelled out exhaustively up front. Nothing links this
  bitcode into a compiled shader module yet; that lands with the
  widening/entry-wrapper milestones (4, 7) "Descriptor formats" describes
  the linking flow for.
- `feme::cpu::ArtifactInfo`'s versioned byte layout includes the
  execution-shape fields ("Kernel ABI": wave size, thread-group
  dimensions, groupshared size/alignment) from the start, so a later
  milestone that wires wave-size resolution (milestone 4) and groupshared
  allocation (milestone 9) into `ResourceLoweringPass` or a sibling pass
  does not need a new artifact version -- but this milestone always
  populates them with 0. Nothing yet writes this artifact into an actual
  object file either: `emitArtifactGlobal`/`readArtifactGlobal` round-trip
  the format in-module (see feme/include/feme/Target/CPU/ResourceInfo.h),
  which is what "testable at `W`-agnostic scale" means for this piece;
  reading the symbol back out of a real object file is exercised once the
  AOT/JIT milestones produce one.

Deviation: milestone 4's implementation narrowed several things described
in "Phase 4: Widening", "Phase 5: Wave and Builtin Lowering", "Phase 6:
Group Execution and Barriers" and "JIT Flow" below; each is called out
inline where it's discussed, and summarized here:

- `feme::cpu::SIMDizePass` widens acyclic, uniform-control-flow shaders
  only (a CFG with no loop and no divergent branch): the divergence
  transform (Phase 3, milestone 6) does not exist yet, so this pass
  verifies both properties itself and diagnoses (rather than mis-widens) a
  function that has either. Only a subset of "Widening"'s table is
  implemented: elementwise scalar/vector-typed instructions (binary/unary
  ops, casts, `icmp`/`fcmp`, `select`, `phi`), the per-lane-varying
  builtins (thread id family, lane index), and `feme.cpu.resource.*` calls
  (scalarized when any operand is divergent, left scalar when every
  operand is uniform). Masked memory ops, the scalarization fallback for
  arbitrary instructions, atomics, and widening a loop are all milestone 7
  (see its own deviation note for what narrowed there in turn); vector/
  aggregate leaf decomposition is likewise narrower than the design even
  after milestone 7 (see that deviation note for the one shape it does
  cover).
- The per-lane-varying builtins `SIMDizePass` cannot widen with an
  ordinary elementwise rule (thread id, thread id in group, flattened
  thread id in group, lane index) become canonical, wave-size-mangled
  `feme.cpu.builtin.*` calls (see `feme::cpu::BuiltinCalls`), mirroring how
  `feme::cpu::ResourceCalls` separates canonicalization from lowering;
  `feme::cpu::WaveLoweringPass`'s builtin half lowers them into the real
  group-id/wave-index/lane arithmetic. `llvm.{dx,spv}.group.id` is uniform
  and is simply replaced by the corresponding wave-body `GroupID`
  parameter directly in `SIMDizePass`, with no canonical call of its own.
  This is not what the design's Phase 4/5 split originally implied
  (`SIMDizePass` widens a scalar type in place; it does not introduce new
  call kinds), but keeps Phase 4's "everything is `<W x T>`" postcondition
  true without Phase 4 having to know the group/wave-index arithmetic
  Phase 5 owns.
- Roadmap H6n: `llvm.spv.subgroup.id` is likewise uniform and is replaced
  directly by the wave-body's own `WaveIndex` parameter in `SIMDizePass`,
  mirroring `llvm.{dx,spv}.group.id`'s treatment immediately above --
  "which subgroup this is" is exactly "which wave-loop iteration `w` this
  is" (see `group = ceil(GroupSize / W) waves` below), so no new call kind
  or `WaveLoweringPass` support is needed. `llvm.spv.num.subgroups` folds
  to a compile-time `ConstantInt`, `ceil(NumThreads.x*y*z / WaveSize)`,
  computed directly from the entry's own `hlsl.numthreads` attribute and
  the pass's own `WaveSize` parameter -- both known at `SIMDizePass` time,
  so, like a fully-unrolled wave loop's own group/wave-index arithmetic
  above, it constant-folds outright rather than needing any runtime value
  at all.
- Roadmap H6o: `llvm.spv.num.workgroups` is uniform per widened-function
  call the same way `llvm.{dx,spv}.group.id` is, but unlike `NumSubgroups`
  immediately above it is a genuine *runtime* dispatch-time value (the
  dispatch's own grid size, `vkCmdDrawMeshTasksEXT`'s `groupCountX/Y/Z`),
  not derivable at compile time from `hlsl.numthreads` -- so it cannot
  constant-fold. `SIMDizePass` instead substitutes it directly for three
  new wave-body parameters (`wave_group_count_x/y/z`, alongside `WaveBodyEnv`'s
  existing `GroupIDX/Y/Z`), and `feme::cpu::EntryWrapperPass` threads the
  actual per-dispatch value into them from `FemeDispatchArgs::GroupCount`
  (a struct field that already existed, parallel to `GroupID`, but was
  never read before this fix) -- the same "uniform value threaded through
  the wave-body interface, not widened" treatment as `GroupID` itself,
  just sourced from a different `FemeDispatchArgs` field.
- Roadmap H6p: `gl_DrawID` (SPIR-V's `DrawIndex` builtin) is *not* one of
  these uniform-builtin-substitution cases at all -- unlike `GroupID`/
  `NumWorkgroups`/`SubgroupId` above, it is not in
  `SPIRVToLLVMPatterns.cpp`'s `BuiltInMappings` allowlist, so it never
  reaches `SIMDizePass` as a bespoke `llvm.{dx,spv}.*` intrinsic at all: it
  flows through the ordinary stage-IO-global path and canonicalizes into a
  perfectly ordinary `feme.stage.input.load`/`SignatureSystemValue::DrawID`
  call, exactly like any other stage input. A mesh entry's own wave-body
  interface still needed a new uniform parameter for it, though
  (`mesh_draw_id`, sourced from a repurposed `FemeMeshArgs::Reserved32`
  field, threaded by `EntryWrapper.cpp` the same way `GroupCount` is) --
  but the substitution site is `MeshOutputWrapper.cpp`'s
  `lowerMeshStageOps`, not `SIMDizePass`, since the value already reaches
  that pass as an ordinary stage op rather than a bespoke intrinsic. This
  is the same "uniform value threaded through the wave-body interface, not
  widened" treatment as `GroupID`/`NumWorkgroups`, just substituted at the
  mesh-output-wrapper boundary instead of inside `SIMDizePass` itself,
  because the value's *source* representation differs (ordinary stage-IO
  input vs. bespoke intrinsic), not because the value itself is any less
  uniform.
- `feme::cpu::WaveLoweringPass` implements only the builtin half (thread
  and group id arithmetic); the remaining wave intrinsics (`WaveActiveSum`,
  `WaveReadLaneAt`, ...) are milestone 8, matching the design's own "two
  halves, separately usable" note.
- `feme::cpu::EntryWrapperPass` implements only the barrier-free case: the
  wave loop and the exported `feme_cpu_entry_<name>` ABI function. Barrier
  region splitting and groupshared allocation are milestone 9;
  `FemeDispatchArgs::GroupShared` is threaded straight through to the wave
  body unconditionally.
- `feme::cpu::JITEngine::dispatch` runs every group of a dispatch
  sequentially, on the calling thread, rather than across a thread pool:
  `JITOptions::NumThreads` is accepted but not yet consulted. The
  `ObjectCache`-based compiled-shader caching, the escape hatch for a
  driver-style embedder, and the object-file path
  (`feme::TargetMachineBackend` retargeting to the host triple) described
  in "JIT Flow" are not yet wired into this pass; only the JIT path is
  implemented so far.
- `feme-run`'s input must already be idiomatic, raised LLVM IR
  (`.ll`/`.bc`); it does not yet import DXIL or SPIR-V itself the way
  `feme::Driver` does. Its heap YAML format only describes untyped raw/
  structured byte buffers, not the typed-buffer view/format the full
  design's YAML sketch shows -- matching what `libFeMeRuntimeCPU` and
  resource-call scalarization exercise as of this milestone. `--reference`
  execution (the ground truth the CFG restructurization suite, milestone
  5, diffs against) is implemented as of that milestone -- see its own
  Deviation note below.

  Update (roadmap R21, see feme/docs/Roadmap.md): `feme::cpu::JITEngine`'s
  compiled-code ownership is factored out into `feme::cpu::CompiledStage`
  (`feme/include/feme/Target/CPU/CompiledStage.h`), whose `invokeGroup`
  matches this section's own "JIT Flow" design below at the per-group
  granularity, and `dispatch` now runs every group across a real
  `llvm::DefaultThreadPool` sized by `JITOptions::NumThreads` (0 = hardware
  concurrency, 1 = the calling thread with no pool), rather than accepting
  and ignoring it. `ObjectCache`-based caching and the object-file/AOT path
  described in "JIT Flow" remain unwired to this milestone's `create`.

  Update (end-to-end HLSL test coverage, see feme/test/Tools/feme-run/HLSL):
  `feme-run` now also accepts a DXIL bitcode file or `DXContainer` directly,
  running the same import + `feme::dxil::OpRaisingPass`/
  `MetadataRaisingPass` sequence `feme::Driver` runs before any
  target-specific lowering -- closing this note's DXIL half. SPIR-V import
  remains unwired: real Clang-compiled SPIR-V could not even round-trip
  through `feme::SPIRVImporter` for a shader using a resource (an
  `OpCopyObject` this milestone's testing surfaced but does not fix -- see
  "Known gap" in Design.md's SPIR-V section), so there is no bindless-heap
  raised form to feed this tool for that format yet either.

  A second, genuinely new gap this testing surfaced (not previously called
  out anywhere in this document): Clang's own HLSL front end cannot emit
  `ResourceDescriptorHeap`/`SamplerDescriptorHeap` (SM6.6 bindless) access
  at all -- only a register-bound handle -- so a real HLSL shader Clang
  compiles today can never reach the bindless form this CPU target
  otherwise requires (see "Root constants" above), regardless of anything
  in `feme-run` or `feme::Driver`. `feme-run --dxil-bind-register-resources`
  was a narrow, testing-only bridge around exactly that gap: it rewrote a
  raised `llvm.dx.resource.handlefrombinding` call into
  `llvm.dx.resource.handlefromheap`, mapping the register slot directly
  onto the same heap index space `--heap`'s YAML file addressed. It was
  *not* a relaxation of the CPU target's own "no register-bound resource"
  rejection (`feme::cpu::checkSupportedRaisedOps`) -- the bridge ran,
  opt-in only, inside `feme-run` itself, before the module ever reached
  that check. Milestone 11 (below) removed this bridge: a register-bound
  handle Clang's HLSL front end emits is now normalized into the bindless
  heap by the common `feme::cpu::BoundResourceNormalizationPass` path every
  other consumer already uses, rather than by a `feme-run`-only rewrite.

  Relatedly, `feme::dxil::OpRaisingPass` gained `raiseRawBufferStore`/
  `raiseRawBufferLoad` (a single-component `dx.op.rawBufferStore`/
  `rawBufferLoad`, opcodes 140/139): every HLSL end-to-end test that
  reports its result through a `RWStructuredBuffer`/`RWByteAddressBuffer`
  (the idiomatic way to do so; a `RWBuffer<T>` typed buffer, the only kind
  already raised, cannot express an untyped per-thread scalar write)
  depends on this raising existing at all -- it was simply never exercised
  before real HLSL compiled through it.

Deviation: milestone 5's implementation narrowed a few things described in
"CFG restructurization test suite" below; each is called out inline where
it's discussed, and summarized here:

- Building the named-shape corpus surfaced a real gap rather than only
  validating one: `StructurizeCFG`'s own "Flow" blocks (built to merge a
  divergent branch's two arms back together) can leave a critical edge
  behind, which `feme::cpu::verifyStructured`'s "no critical edges" check
  caught on an existing test (`prepare-structurize.ll`). Fixed by adding
  `BreakCriticalEdgesPass` as Phase 1's last step, rather than left as a
  narrowing -- this is the kind of regression the suite exists to catch,
  and it was caught the first time it was exercised.
- The layer 3 generator (`feme-cfg-gen`/`feme::cpu::generateCFGIR`) builds
  its random nesting out of a fixed menu of constructs (`if`/`else`, a
  counted loop with optional break/continue, and the "irreducible-two-entry"
  shape as its one unstructured-edge kind) rather than an unconstrained
  random control-flow graph; every construct still nests to an
  `Opts.MaxDepth`-bounded, arbitrary depth and the corpus this can generate
  is already far larger than anyone would hand-write, but it is not every
  irreducible shape `FixIrreducible` might ever see.
- The differential harness (layer 3's other half, `--reference` diffed
  against the normal pipeline) was scoped, as of this milestone, to the same
  acyclic, uniform-control-flow shapes `feme::cpu::SIMDizePass` widened
  (`feme-cfg-gen --divergent=false --loops=false --unstructured=false`):
  divergent branches and loops are exactly what the linearizer (roadmap
  milestone 6) and the remaining widening work (milestone 7) made
  widenable. Roadmap step R1 (see feme/docs/Roadmap.md) grows the harness's
  default scope to match: `feme/test/Tools/feme-run/differential-harness.test`
  now diffs `--divergent`/`--loops` shapes (several curated seeds, across
  wave sizes 4/8/16/32 and more than one group count) against `--reference`,
  using the `feme-run-differential`/`feme-wave-size-sweep` helpers
  (feme/utils) roadmap step R1 also adds. `--unstructured` shapes are
  exercised against `--reference` alone, not yet the normal pipeline (see
  the next bullet and feme/docs/Roadmap.md's gap inventory for why).
  `--reference` itself (`feme::cpu::ReferenceLoweringPass` +
  `feme::cpu::ReferenceEntryWrapperPass`) has no shape restriction -- it
  runs any shader `feme::cpu::PreparePass` + resource lowering accept,
  rejecting only an actual wave intrinsic use (which has no meaning one
  invocation at a time).
- Enabling `--unstructured` surfaced two real bugs, not just a scope
  narrowing:
  - `feme-cfg-gen`'s own `genIrreducible` construct had no termination
    guarantee: its two mutually-reachable blocks each only left the cycle on
    a `%tid`/`%gid`-derived condition, and neither operand changes across a
    hop between them, so a thread for which both conditions were `false`
    bounced between the two forever. Fixed by bounding every hop with a
    shared counter that forces an exit once a small cap is reached (see
    CFGGen.cpp's `genIrreducible`); the shape stays irreducible (neither
    block dominates the other) but now always terminates.
  - Separately, some `--unstructured`-derived shapes reach the JIT despite
    `feme::cpu::LinearizePass` diagnosing an unlinearized divergent branch
    inside a loop (which the design says should be "diagnosed and left
    completely untouched" -- see this milestone's own note above), producing
    a program that runs forever instead of failing cleanly the way the same
    diagnostic does for a non-`--unstructured` shape (roadmap milestone 6's
    `feme-cpu-simdize` divergent-branch check does not catch every case
    `feme-cpu-linearize` itself already declined to fix). This is a new P0
    gap (see feme/docs/Roadmap.md's gap inventory); it is why this
    milestone's harness growth stops at `--reference`-only coverage for
    `--unstructured` rather than diffing it against the normal pipeline.
- `feme-cpu-restructure-fuzzer` asserts `feme::cpu::verifyStructured`'s
  postconditions (layers 1/2) over generator seeds (layer 3's generator),
  not execution correctness (layer 3's differential harness); it always
  enables `AllowUnstructured`, so it is a structural (not semantic) check
  over the harness's full breadth rather than just its currently-widenable
  subset.

Deviation: milestone 6's implementation narrowed several things described in
"Phase 3: Linearization and Predication" below; each is called out inline
where it's discussed, and summarized here:

- `feme::cpu::LinearizePass` handles exactly two shapes: a **divergent
  diamond** (a two-way branch whose condition is divergent, with a
  reconvergence point) -- which may itself sit entirely inside a loop body,
  as long as neither of its targets is that loop's own back edge or exit
  edge -- and a **loop whose divergent exit check sits directly in its
  header and/or its latch, or in one other block reached from the header
  and reaching the latch each via a plain unconditional chain** (see below).
  Both are validated (and, on a shape this milestone does not recognize,
  diagnosed and left completely untouched) before anything is mutated,
  matching how `feme::cpu::SIMDizePass` already bails rather than mis-widens
  an unsupported CFG.
- **Entirely uniform CFGs need no reconvergence.** When every conditional
  branch is uniform and at least one lacks a real common postdominator,
  the pass preserves the CFG, including non-returning arms and loops.
  Stage operations must be limited to input loads and output stores, so
  no discard/demote/helper state needs merging or carrying across iterations.
  Stores still receive the entry side-effect mask. This does not support a
  divergent branch into a non-returning arm or establish a Vulkan watchdog
  policy; cooperative execution can cancel supported infinite compute loops.
- **Child-loop exits anticipate ancestor resource masking.** A pure arithmetic
  child is not skipped when its bound will become per-lane after an ancestor
  masks a resource/image load. Loops already using combined header/body-exit
  lowering also include that predicted header condition in their masks.
  Forward-relayed headers that name the same branch as the body exit remain
  owned by that one exit handler, never rewritten twice.
- **A sole parent-cycle resource exit is distinct from child checks.**
  Uniform body-exit prediction may ignore nested-cycle checks when there is
  exactly one conditional owned by the current cycle and its predicate
  depends on a resource/image load in that cycle. The complete shared
  conditional inventory remains intact, and multiple same-cycle decisions
  retain their existing whole-body lowering path.
- **Already-predicated output stores retain both masks.** When enclosing
  loop/branch masks are subsequently applied, the store's existing predicate
  is intersected with the current side-effect mask. Neither the original
  branch predicate nor the enclosing iteration predicate may be discarded;
  inactive iterations and helper lanes must not write stage outputs.
- **Pure conditional child entries can become zero-trip exits.** For a leaf
  child with a header check, a divergent entry gate may be folded into that
  check when its bypass contains only single-predecessor branch glue.
  Resource/image-derived gates anticipate enclosing masks, including gates
  in the parent header; the child header may already be divergent. Header
  work must be safe to speculate. Exit selects preserve the bypass's values
  and return-dispatch flags rather than assuming a forced zero-trip exit
  reproduces them. A parent live-out must feed in-loop-only parent-header
  state, and the child's normal zero-trip path must reproduce that state,
  so later inactive parent iterations retain the last value. Other shapes
  retain their existing handling; this does not allow arbitrary internal
  branches around child exits or general body-value live-out capture.
- **Resource/image predicates also retain enclosing masks.** A call already
  predicated by an earlier diamond is intersected with the current live or
  side-effect mask. Preserving its old predicate alone would still allow
  accesses by lanes whose enclosing loop has stopped.
- **Uniform body diamonds may coexist with a resource-dependent exit.** If the
  cycle has no already-divergent internal branch or control derived from
  ordinary memory loads, exit prediction can distinguish its sole body
  exit from ordinary internal diamonds before masking their resource reads
  changes the exit predicate's uniformity. The selected exit must be
  resource-derived and pass the existing exit and pre/post-region checks.
  A leaf's ordinary-memory-dependent prefix may also use this path when
  diamond validation proves a closed region up to its sole body exit,
  without invocation-mask changes, and its continuation passes the uniform
  walk to the latch. The latch condition must remain memory-independent.
  A memory-dependent header must instead join the selected body exit in
  combined exit masking; this also applies to a sole body candidate without
  resource/image calls. Other memory-dependent and already-divergent regions
  retain their whole-body lowering path.
- **A uniform exit may precede a finalized child continuation.** With a
  separate uniform header exit, the sole body exit need not be
  resource-derived when its pre/post-check regions pass the existing
  uniform walks and its continuation contains a child cycle. The pre-check
  walk may use the existing bounded optional-gate/shared-merge recognizer.
  Parent control-taint checks exclude finalized child branches, not the
  parent's own memory-derived decisions. After masking resource reads,
  preserve an originally uniform optional gate with `mask.any` over live
  lanes only; explicitly uniform votes must not be reclassified by walking
  through their masked operands. A nested resource-derived body exit also
  predicts header divergence before parent remasking freezes exited lanes'
  induction/capture state. General divergent gates, unproved child entries
  and arbitrary shared continuations remain outside this extension.
- **Uniform resource exits may precede a divergent exit check.** In a
  pre-check region without invocation-mask changes, preserve an originally
  uniform resource/image-dependent exit that dominates the divergent check.
  After predicating its reads, vote its branch condition over live lanes
  only, selecting false for inactive lanes rather than exposing their
  zero/poison values. Retain the divergent check's sticky captures, including
  constant exit tags, on each such uniform exit relay; a later wave exit
  must not replace an earlier lane's values or exit reason. Other internal
  branches still use the existing diamond and ownership proofs.
- **Uniform gates can bypass an exit check and its checked diamond.**
  The pass-through walk rejects a backedge even when it started at the
  header. A separate uniform header exit may precede the gate. If the
  checked and bypass paths share exactly one two-predecessor block that
  branches directly to the latch, mask and exit-transition PHIs use the
  actual checked predecessor. All other checked-region blocks must be
  dominated by the check. Longer checked arms require an initially uniform
  exit check; mixed-lane exit-reason restoration and multi-block shared
  tails remain unsupported.
- **A loop exit check can precede divergent output diamonds.** When its
  checked continuation is a validated, closed structured region ending at
  the latch, lower that region with the real post-check masks rather than
  an all-active seed. Empty arms and existing store predicates retain their
  normal structured-region handling. An already-masked child loop with one
  exit inside the region whose exits do not change masks is walked through,
  with its entry masks narrowed to the arm reaching it (a ray query's
  candidate branch copying fetched positions in a `for` loop takes this
  shape). Other child/control boundaries, optional
  check bypasses and invocation-mask operations remain excluded from this
  extension. This new checked-body path also preserves constant exit-reason
  tags across a later uniform header exit without manufacturing a
  loop-carried shadow. Other exit paths retain their existing dispatch
  handling; generalizing tag restoration across post-loop child dispatch
  requires separate support.
- **A closed local output diamond may precede an exit check.** If the
  ordinary pre-check pass-through walk fails but its post-check continuation
  is uniform and has no optional bypass, admit simple reconverging diamonds
  with two non-empty unconditional arms in the same cycle. Neither arm may
  cross a child/control boundary, contain the check or escape block, or
  perform discard/demote/helper operations. Uniform prefix paths, including
  finalized child loops, retain their existing handling. After applying the
  real pre-check parent masks, serialize these diamonds and re-narrow their
  already-masked operations per arm. Refresh the check condition from its
  terminator when its merge PHI is replaced. As on the closed post-check
  path, preserve constant captured exit tags across a later uniform header
  exit; do not broaden restoration on unrelated dispatch paths.
- **Serialized integer division and remainder use safe inactive divisors.**
  Predication selects divisor one for inactive live lanes, including
  vector-valued operations. Selecting away an unused result alone is
  insufficient: division by zero and signed division overflow introduce
  undefined behavior before the merge. Active lanes keep their original
  operands.
- **A closed non-returning arm need not reconverge.** At a whole-function
  root outside a cycle, a bounded, single-entry branch tree may end only in
  single-block self-loops, with no shared interior and no remaining
  invocation-mask operations in the function. Within that arm, only stage
  inputs/outputs and pure, memory-free instructions are admitted; opaque calls
  are excluded.
  A wave-uniform `mask.any` enters that arm only if a live lane
  selects it, while every output retains the selected lanes' side-effect
  mask. The other arm keeps ordinary return/cycle-boundary validation.
  An enclosing diamond may reconverge only among returning paths. For this
  analysis, the whole-function walk temporarily redirects recognized
  non-returning edges to their returning sibling, computes a separate
  post-dominator tree and restores every edge before validation or masking.
  Only out-of-cycle fallback reconvergences are retained, with weak handles;
  real post-dominators take precedence. Validation still checks ordinary
  two-predecessor merges, ownership and child-cycle boundaries. The nested
  dispatch retains its enclosing end instead of validating beyond it.
  The self-loops remain non-returning; this adds no watchdog policy or
  synthetic loop exit. Existing opt-in compute cancellation can still
  stop them. Arbitrary non-returning CFGs and discard/demote remain excluded.
- **A discard-only fragment self-loop retires its incoming lanes.** Before
  CFG analysis, redirect a single-block self-edge containing only
  `feme.stage.discard(true)` to a shared return. Require a void fragment
  entry with exactly one existing return, split that return into its own
  block and retain the discard for ordinary diamond mask lowering.
  Discarded lanes clear both masks; returning lanes keep their outputs,
  live masks and helper status. Conditional discards, demotion, extra
  instructions/side effects, general non-returning regions and functions
  without a unique return are not covered. This is invocation retirement,
  not cancellation of a genuinely live infinite shader.
- **Repeated branch conditions can hide impossible backedges.** Before
  CFG analysis, reuse identical, dominating constant-index signature
  input reads within the function. Inputs are immutable within an invocation;
  output reads, resources, dynamic indices and operand-bundled calls do not
  participate. Do not add global memory attributes that could permit reuse
  across invocation contexts.
  Fold an in-cycle conditional branch on the identical SSA condition or a
  scalar comparison used exclusively by flow PHIs when an earlier branch's
  edge dominates it. Comparisons require identical operands and an identical
  or exactly inverse predicate, preserving ordered/unordered floating-point
  semantics. Compute every proof against the original dominator tree
  before replacing values or folding edges, then use the ordinary
  constant-terminator/unreachable-block utilities on affected branches.
  Leave comparison facts feeding direct branch/exit expressions to loop mask
  lowering; propagating them through an exit expression can lose inactive-lane
  entry handling. Existing identical-SSA branch folds are unchanged.
  Dominance of the earlier block alone is insufficient when both arms reach
  the repeated test. Acyclic branch decisions are unchanged. This exposes
  ordinary loop exits without expanding checked-body or invocation-mask lowering.
- **A closed exit-check prefix can serialize nested data/output diamonds.**
  When a divergent header and a separate body exit already use combined
  exit lowering, an otherwise unsupported prefix may be serialized by the
  ordinary loop-body flattener. Require a closed region wholly inside the
  same cycle, without its header/latch, unrecognized child-cycle boundaries
  or an optional-check bypass, and retain the
  existing pass-through continuation. Preserve conditional values and
  output masks, using the prefix's resulting masks at the check. Refresh
  the check's condition after its PHIs become selects. For discard/demote
  in this closed prefix, accumulate invocation state separately from
  natural loop exits. Update only lanes that entered the prefix this
  iteration and preserve the other lanes' previously captured state.
  Apply the accumulated masks at the unique physical exit. Invocation-mask
  changes in the check or continuation remain outside this extension.
  Existing uniform prefixes and simple independent diamonds retain their
  lowering paths.
  The prefix may also traverse finalized direct children dominated by the
  prefix start, with one outside entry predecessor,
  one exit inside the parent (not its header/latch), and surviving live and
  side-effect entry PHIs. Skip each child's entire tree and narrow those
  entry PHIs with the current arm's masks; include the skipped blocks only
  for parent-region coverage, never for re-flattening. Snapshot which cycles
  contain discard/demote/helper operations before child lowering erases them.
  A mask-changing child additionally requires retained cumulative exit
  accumulators and outgoing masks, with every mask-changing direct child
  satisfying the same proof. Narrow accumulator entry seeds alongside active
  entry masks, then resume the caller with the child's outgoing invocation
  state. Reject children without that retained state. Verify that the latch
  is the only reachable exit predecessor using fresh exact reachability;
  orphan relay predecessors do not prevent accumulation.
  Child traversal must recognize the actual header before interpreting its
  terminator: a header can start with a conditional bounds-check prefix
  rather than its own loop-exit check. Validation and flattening agree on
  this shortcut. Generic body walks require surviving entry PHIs before
  skipping such a conditional prefix. If a promoted uniform child folded
  those PHIs away, retain the original prefix walk so the parent's masks
  still reach nested entries and outputs on inactive iterations. Classify
  prefixes with the walker's existing loop-control/relay boundary proof;
  ordinary finalized loop-control headers keep their existing shortcut.
  Checked continuations and optional-check bypasses retain their existing
  restrictions.
- **A loop-body diamond may bypass a shared pure arm.** After relay
  normalization, a conditional branch may enter a shared block, possibly
  after a straight-line single-entry prefix, or an empty single-predecessor
  relay chain. Both paths fall through to a two-predecessor merge. Admit
  exactly one outside predecessor of the shared block, with every affected
  block directly in the same cycle and no cycle-header target.
  The shared block must be memory-free and safely speculatable. Carry the
  branch condition and each available bypass value through PHIs in the
  shared block; the outside entry selects the original shared-arm values.
  Compute merge selects there, then redirect both branch outcomes through
  the shared block. If a prefix exists, preserve its conditional execution:
  join the prefix and bypass before the shared block, carry a taken flag,
  and give shared-block PHIs poison on the new bypass edge. The original
  bypass values, available before the branch, replace the speculative
  values on that edge. The resulting prefix diamond can then be masked
  normally, without speculating its stores or calls. Otherwise retain
  the dead relays as unreachable until cycle analysis no longer owns them.
  This supports deferred discard flags without
  speculating discard, memory or opaque calls. Ordinary diamond validation
  requires its branch to dominate the reconvergence block, and repeated
  local flattening refreshes dominance/post-dominance after each rewrite.
  Effectful/unsafe shared tails and general shared-entry regions remain
  unsupported. This does not lower newly divergent control inside a
  previously uniform child loop.
- **Loop masking can expose another body diamond.** A fresh post-loop
  uniformity analysis revisits acyclic, reconverging body regions containing
  only ordinary masked memory, predicatable integer division/remainder and
  safely speculatable instructions. Existing load/store predicates retain
  the enclosing loop masks and are intersected with the new branch masks.
  Loop-control edges, invocation-mask state changes, other memory accesses
  and opaque side effects remain deferred; this is not general remasking of
  stage/resource calls.
- **A late post-loop dispatch may enclose a finalized masked leaf cycle.**
  Freezing an exit reason can make an originally uniform dispatch divergent
  only after cycle lowering. The out-of-cycle cleanup may skip a child
  whose live and side-effect entry-mask PHIs survive, whose sole external
  entry is dominated by that dispatch, and whose unique exit rejoins the
  ordinary validated diamond. A memory-free body must remain safely
  speculatable apart from uniform mask votes, with uniform physical branches.
  A memory-bearing body admits only ordinary masked loads/stores and
  predicated resource/image calls, and every physical conditional must use a
  direct `mask.any` vote. This stronger control proof remains valid when
  narrowing entry masks changes private-memory values. Narrow the entry masks
  through the existing child callback instead of revisiting the finalized interior.
  Existing merge selects preserve the child's capture and distinct bypass
  values. Late mask-operation discovery skips only these validated,
  mask-preserving children rather than rejecting their already-predicated
  writes. In-cycle cleanup is unchanged. Nested children, erased entry-mask
  PHIs, unmasked memory, opaque calls and invocation-mask operations remain
  excluded from this extension.
- **A checked loop's tainted diamond may enclose a masked leaf child.**
  During parent exit lowering, predicating a resource read can make a
  previously uniform body gate divergent. The existing pre/post-check
  cleanup may skip a finalized direct child with a unique exit, one
  external entry dominated by the gate and surviving live/side-effect
  entry-mask PHIs. Its physical branches must remain uniform, with known
  mask votes authoritative over their divergent operands. Only ordinary
  masked loads/stores, predicated resource/image calls and safely
  speculatable instructions are admitted; opaque or unmasked memory
  operations and invocation-mask changes remain rejected.
  Narrow the retained entry PHIs with the selected arm's masks instead
  of remasking the finalized interior. Existing diamond merge selects
  retain the child's captured values and distinct bypass values. This
  does not admit nested children or erased entry-mask state. Repeat parent
  taint discovery after each batch: flattening a load-dependent branch can
  replace a constants-only PHI with a tainted select used by a later branch.
  Successful flattening removes a conditional branch, bounding this fixpoint.
  Natural header/latch exit checks remain owned by loop exit lowering, not
  rescanned as body diamonds when backedge selects acquire memory taint.
  Newly exposed empty-arm diamonds use the existing masked-memory/speculation
  proof; execute their nonempty arm with the appropriate polarity. Opaque
  calls and invocation-mask changes remain rejected.
  An initially uniform, pure leaf can lack that retained state entirely.
  Before its uniform-loop early bailout, retain entry-mask PHIs when its
  exit check is in the header and a uniform resource/image-dependent gate
  in its direct parent cycle controls its entry. Discover the gate on the
  header's dominator chain and require exactly one gate successor to
  dominate the header. Apart from PHIs and branches, the child must be
  memory-free and safely speculatable. Fold the child's header exit into
  its mask now, so the existing tainted-diamond cleanup can narrow the
  entry later. This predicts a controlling gate dependency, not merely a
  data dependency of the child's exit condition; it does not relax the
  cleanup's child, merge or ownership validation.
- **A stable resource header may gate an internal exit without exiting itself.**
  In a leaf cycle with no divergent exit, recognize the sole internal
  exit check through the existing optional-gate/shared-tail bypass proof.
  The header must be a uniform resource-dependent gate independent of
  loop-carried header PHIs and ordinary loads in the cycle. Require
  maskable memory/resource operations and speculatable instructions
  throughout, with no opaque calls, atomic/volatile ordinary memory or
  invocation-mask changes. The checked arm and bypass must rejoin at
  the proven two-predecessor merge immediately before the latch.
  Preserve the checked and bypass masks and exit captures through that
  merge; a separate uniform latch exit may still bound skipped checks.
  Vote the header's original condition only over live lanes after
  predicating resource reads. A header gate deferred by whole-function
  diamond flattening must also retain its enclosing entry masks even
  though it is not itself a loop-control boundary. This does not admit
  nested children, unstable gates, divergent checked-body branches or
  arbitrary shared merge points.
- **Two uniform resource-dependent exits can short-circuit together.**
  After relay normalization, a loop with a uniform header exit may have
  two adjacent uniform resource/image-dependent checks that exit through
  distinct empty relay chains to the same exit block. Require the second
  check to have just the first as its predecessor and to contain only
  masked read-only resource calls, simple ordinary loads, simple stores
  whose underlying object is a private alloca, and safely speculatable,
  memory-free instructions. Predicate its reads and private writes with
  the first check's continuation condition, select the exit-PHI values on the
  second exit edge, and combine the continuation conditions with a select
  that preserves short-circuit poison behavior. Existing checked-loop
  lowering then handles the single combined check, including finalized
  children before it and enclosing masks. Volatile/atomic memory,
  non-private writes, opaque calls, nonempty exit relays and unavailable
  exit values remain excluded. Other optional-check normalization retains
  its read-only-resource restriction. This does not generalize arbitrary
  multiple-exit loops.
  The first check may also be the header itself. After combining predicates
  and captures, merge its single-predecessor second check into the header,
  retaining the header's exit-check role beside a finalized child's later
  parent exit. Merely making the header-to-check edge unconditional leaves
  that second check liable to be mistaken for a local body diamond.
  A child with a uniform header and a divergent check immediately after it
  must also restore constant exit tags on a later natural header exit, using
  its recorded per-lane exited-via-check flag. Such constants need no value
  shadow. Require an enclosing cycle to consume the child's newly divergent
  exit dispatch; top-level late dispatch, optional gates and general live-out
  restoration remain separately restricted.
- **A private-memory guard may bypass a resource exit and its checked work.**
  Normalize a currently uniform guard/check pair in a leaf loop with a
  uniform header exit and an unconditional backedge. Require exactly those
  two internal conditional branches, a single-entry read-only resource
  check, an empty bypass and a validated straight-line checked arm joining
  at an ordinary two-predecessor merge. Exit PHIs may capture only constants
  or parent-header PHIs. Arms and exit relays are bounded to eight blocks.
  The cycle may contain simple ordinary memory, existing
  masked memory/resource operations and speculatable instructions, but no
  opaque calls, atomic/volatile ordinary memory or invocation-mask changes.
  Predicate the optional reads with the guard and select continuation when
  bypassing the check. Move the guard's body/bypass decision after the exit
  check, flatten that closed region with the existing diamond machinery,
  and intersect its predicates with the later loop masks. Co-lower the
  header exit so a later natural exit cannot replace a retired lane's
  early-exit reason. General memory-dependent exit prediction, nested
  children, branching checked arms and arbitrary shared tails remain
  deferred; existing ownership and relay-peel guards are unchanged.
- **Relay-peel safety probes look through child cycles.** Before redirecting
  constant-valued merge inputs, the sibling-diamond feasibility check follows
  a nested cycle's unique live exit, matching the later body flattener.
  Otherwise a parent diamond appears unsupported before the peel and loses
  its protection against newly shared tails. Also protect a currently uniform
  resource-controlled diamond when the successful pre-peel probe crosses a
  child cycle: enclosing-loop masking can make that condition divergent later.
  Its dominating in-cycle entry checks must be uniform and independent of
  resource/image reads and parent-header PHIs. Resource-controlled headers,
  resource-gated header state, resource-independent uniform gates and resource-exit
  chains without a child retain their existing peeling, which exposes checks
  for combined exit lowering.
  Multiple child exits and overlapping live regions retain their existing
  restrictions; this does not relax region ownership or remove unreachable relays.
- An **empty diamond arm** (a branch whose true or false successor *is* the
  reconvergence block itself, i.e. an `if` with no corresponding body on
  that side) **is now supported** (roadmap `ENV6(a)`): `DiamondFlattener::
  flatten()`'s own `Cur == End` early return already handled this shape
  correctly as a no-op (the arm simply contributes its own unexecuted mask
  pair unchanged via the merge `select`s), so `validate()`'s separate,
  stricter rejection of the same shape was removed as unnecessarily
  conservative rather than a real limitation. Found triaging the single
  shared root cause behind all 210 `dEQP-VK.api.copy_and_blit.*` CTS
  failures: their common MSAA resolve/depth-copy fragment shader's
  `if (earlyOutCondition) { extra store }` has exactly this shape.
- **Early `ret` under a divergent branch** (one arm returns directly instead
  of reconverging) is not supported: in practice this already fails
  `PostDominatorTree`'s "does every path from this branch reach a common
  block" property before this pass's own check even runs, since the
  branch then has no real immediate post-dominator to reconverge at, so it
  is reported as "no reconvergence point" rather than a dedicated
  diagnostic. The mask-update-plus-jump-to-a-unified-exit rewrite "Phase 3"
  describes for this case is still future work.
- The loop linearizer recognizes a divergent exit check directly in the
  header or the latch, **or in a third block reached from the header, and
  reaching the latch, each via a plain unconditional chain** -- the shape
  `StructurizeCFG`'s general "Flow" merge-block scheme restructures even a
  single header/latch loop's exit check into once `feme-cpu-prepare` has
  run (see the `loop-break.ll` shape below), always targeting the loop's
  one shared exit block (guaranteed by `feme::cpu::verifyStructured`'s
  "unique exit block" postcondition). `feme::cpu::DiamondFlattener` was
  generalized alongside this: it now also flattens a plain, non-loop-
  control diamond that sits *inside* a cycle (neither of its targets is
  the cycle's own back edge or exit edge) -- e.g. the diamond
  `StructurizeCFG` builds for a divergent `break` check, which reconverges
  at the "Flow" block holding the real exit decision -- rather than
  stopping at the cycle boundary unconditionally; only a genuine
  loop-control edge is still left to `LoopLinearizer`. `feme::cpu::
  DiamondFlattener` was also generalized to validate/flatten from every
  cycle's exit block, not just the function entry, so a divergent diamond
  *entirely after* a loop -- e.g. a Mandelbrot-style escape-time loop
  followed by a palette lookup branching on whether it converged -- is
  flattened too, instead of being silently left unvisited. A divergent
  check reached through an internal diamond that reconverges back at the
  latch **via an empty arm** (the `loop-continue.ll` named shape, where the
  "continue" arm jumps directly to the reconvergence block with no body of
  its own) is now also supported, for the same reason given above: that is
  `DiamondFlattener`'s own now-removed "empty diamond arm" narrowing (see
  two bullets above), not a loop-linearizer-specific gap.
- (Roadmap ENV6(a)) `LoopLinearizer::findForwardExitCheckBlock` -- which
  chases a plain `UncondBr`-only relay chain forward from a loop header
  that has no exit check of its own, looking for the real one -- now also
  tolerates the header itself (or any block mid-chain) starting a
  **uniform, two-arm diamond that fully reconverges** at one shared block
  before either the loop's latch or exit block, continuing the walk from
  that merge point rather than misreporting the diamond's own branch as
  the loop's real check. All 210 `dEQP-VK.api.copy_and_blit.*` cases route
  their real, uniform `for (sample = 0; ...)` trip-count check through
  exactly one such diamond -- `SPIRVResourceLoweringPass`'s per-load
  root-constant bounds guard -- immediately ahead of the loop header.
- (Roadmap H19k) `StructurizeCFG` unconditionally splits a loop's own
  uniform trip-count check into two `CondBr` blocks whenever that check is
  not already fused with the latch -- the ordinary
  `for (init; cond; ++i) { body }` shape: the check itself, plus a "Flow"
  block re-deriving the identical decision via a `phi` of two compile-time-
  constant `i1`s. `LoopLinearizer` (`Linearize.cpp`) now recognizes and
  folds away exactly this redundant re-derivation (`foldRedundantFlowBlock`,
  called from `linearizeCycle` before the header/latch/exit-check search
  runs) whenever the `CondBr` condition is a `PHINode` in that same block
  with exactly 2 incoming values that are both literal `ConstantInt`s
  selecting the block's two different successors -- a syntactic,
  conservative precondition chosen so it can never fold away a genuine
  divergent decision (whose condition is always a real runtime value, not
  a phi of pure literal constants). This is a narrower, more targeted
  extension than the whole-pipeline `SimplifyCFGPass` insertion first
  attempted for H19k and abandoned (it also unconditionally tail-merges
  same-terminator-type blocks, corrupting the genuinely different
  `loop-early-return.ll` multi-exit shape) -- see "Roadmap H19k: measured
  impact" in `VulkanCTSReport.md`.
  While normalizing an enclosing cycle, retain a block reached from a
  nested cycle but outside that nested cycle. Such an exit is also the
  child's cached reconvergence boundary: bypassing and deleting its
  dispatch splits the child's exit paths and prevents the parent's body
  walker from looking through it. The guard uses live predecessors and
  stable cycle membership, without walking potentially erased cycle blocks.
- **As of this milestone, masking was implemented only for the canonical
  `feme.cpu.resource.*` calls** (which already carry a mask operand -- see
  `feme::cpu::ResourceCalls`), by rewriting that operand from the constant
  `true` `feme::cpu::ResourceLoweringPass` leaves it as to the block's
  actual mask. Ordinary `load`/`store` under a divergent condition were not
  yet rewritten into the `feme.cpu.masked.load`/`.store` intrinsic forms
  "Mask representation between phases" describes -- resource calls were the
  only memory access the pipeline canonicalized and executed end to end at
  this point, so those intrinsics (and the scalarized-active-lane-loop
  lowering Phase 4 gives them) were added once Phase 4 actually needed them
  (roadmap milestone 7, see its own deviation note -- `llvm.masked.gather`/
  `.scatter` rather than the scalarized-active-lane-loop this note
  anticipated). `feme.cpu.mask.any` (needed by the loop linearizer itself,
  unlike the memory intrinsics) is implemented in
  `feme/include/feme/Transforms/CPU/MaskIntrinsics.h`.
- (Roadmap L377) The loop linearizer's body-internal divergent exit check
  (`CheckBlock`) was silently assumed to be the sole entry into its own
  "stay in loop" continuation, so the "active"/"exited via check" mask
  values it computes could be threaded to every later use unconditionally.
  An earlier fold/peel/merge fixed-point step
  (`peelConstantFlowPredecessorsInCycle`/
  `collapseTriviallyRedundantPhisInCycle`/`mergeTrivialRelayBlocksInCycle`)
  can, for a provably-constant edge, redirect some other block directly
  into that same continuation, bypassing `CheckBlock` entirely -- a real
  dominance violation `verifyModule` catches, reproduced from
  `dEQP-VK.pipeline.monolithic.image...127x1_compute`'s own barycentric-
  sampling loop. `LoopLinearizer::linearizeCycle` now recomputes `DT` and
  explicitly checks `DT.dominates(CheckBlock, CheckExit->StayInLoop)`
  immediately after `CheckBlock`/`CheckExit` are established, diagnosing
  this shape as unsupported (consistent with every other not-yet-lowered
  shape in this pass) instead of producing invalid IR.
- (Roadmap L377(a)) The common real-world shape behind the `L377` gap above
  (confirmed via a live IR dump, not just source reasoning) is a second,
  genuinely divergent branch (`ChainGate`) immediately upstream of
  `CheckBlock` -- its sole predecessor -- with one arm going straight to
  `CheckBlock` and the other, via a uniform pass-through chain, bypassing it
  entirely to reach `CheckExit->StayInLoop` directly. This is not a second
  real exit check (`ChainGate` never reaches `ExitBlock` on either arm); it
  is an ordinary "if (c1) continue; else if (c2) continue; else exit;"
  shape that `DiamondFlattener::flattenLoopBodyDiamond` correctly refuses to
  flatten as an ordinary body diamond, because one of `ChainGate`'s arms
  (via `CheckBlock`'s own further branch) still crosses a loop control edge.
  `linearizeCycle` now recognizes this specific shape and repairs it
  instead of diagnosing it: it requires the bypass chain to be pure,
  single-predecessor control-flow glue (no real instructions of its own --
  confirmed true of the actual captured shape), folds `ChainGate`'s own
  condition into a plain `select` merged with `CheckBlock`'s own check
  condition, replaces `ChainGate`'s `CondBr` with a single unconditional
  branch straight into `CheckBlock`, and deletes the now wholly dead bypass
  chain. Physically eliminating `ChainGate`'s divergent branch (not just
  routing both its arms to the same place) is required because
  `feme-cpu-simdize` rejects any surviving divergent terminator regardless
  of where its arms lead. Falls back to the original `L377` diagnostic for
  any bypass chain containing real instructions (a shape not yet confirmed
  to arise in practice, and not safe to silently drop). Verified end-to-end
  against the real `dEQP-VK.pipeline.monolithic.image...127x1_compute`
  case: the pipeline now builds, runs, and produces correct pixels. See
  `feme/docs/Roadmap.md`'s `L377(a)` entry for remaining narrower gaps this
  detection does not yet cover (e.g. a bypass chain with real
  instructions, or more than one bypass predecessor).
- Nested loops (a cycle containing another cycle) are not linearized: only
  a leaf cycle (one with no child cycle) is considered a candidate.
- The "skip a block when all lanes are off" guard described as "not emitted
  in v1" in "Divergent two-way branches become unconditional fallthrough"
  is, as that section says, still not emitted -- this milestone does not
  change that.

Deviation: milestone 7's implementation narrowed several things described in
"Phase 4: Widening" and "Mask representation between phases" below; each is
called out inline where it's discussed, and summarized here:

- **`feme::cpu::SIMDizePass` now widens a loop**, provided
  `feme::cpu::LinearizePass` has already removed every divergent branch from
  it (a loop with one still unlinearized is diagnosed, the same as any other
  unsupported divergent branch): the loop-carried "active" mask becomes a
  widened `phi`, and the mask-gated backedge's `feme.cpu.mask.any` lowers to
  `llvm.vector.reduce.or`. `feme::cpu::LinearizePass`'s `LoopLinearizer` also
  now masks a `feme.cpu.resource.*` call inside a loop body with the
  iteration's active mask (previously only a divergent diamond's arm did).
  Fixing this also required a real bug fix, not just new capability:
  `FunctionWidener::widen`'s final erasure pass used to assume its
  widened function's block *list* order was itself a "uses before defs"
  order, which nothing about LLVM guarantees (only that a def's block
  *dominates* its use's block, regardless of either's position in the
  function's block list) -- a `LinearizePass`-inserted "Flow" merge block
  routinely sorts earlier in the list than a cycle-exit block whose value
  it still uses, once a loop and a diamond after it both need linearizing
  (see `simdize-erasure-order.ll`). Every to-be-erased instruction's uses
  are now severed up front, across the whole to-be-erased set, before any
  of them are actually erased, making every remaining erasure order safe.
  (Roadmap `H107`/`L118`/`L195` later narrowed "severed" further: a
  surviving, non-`ToErase` use of a force-decomposed value whose own
  widened form (`Widened`/`WidenedVectorComponents`) is still known gets a
  real, entry-mask-derived-lane-extracted narrow value instead of blind
  `poison` -- see that erasure loop's own inline comment for why a
  same-signed-lane-0-might-be-inactive fragment-shader helper invocation
  makes lane 0 specifically unsafe to hardcode there -- falling back to
  `poison` only once no widened form is known at all, e.g. a
  `ToErase`-to-`ToErase` edge that is dead code by construction anyway.)
- **Masked memory ops are implemented, but only via `llvm.masked.gather`/
  `.scatter`.** `feme::cpu::LinearizePass` now rewrites a plain, non-atomic,
  non-volatile `load`/`store` inside a masked region into a
  `feme.cpu.masked.load`/`.store` call (closing the milestone 6 deviation
  that only `feme.cpu.resource.*` calls got this treatment), and
  `feme::cpu::SIMDizePass` widens either into `llvm.masked.gather`/
  `.scatter` over a `<W x ptr>` address vector -- correct whether the
  address is genuinely divergent or turns out to be the same pointer
  broadcast into every lane. The finer per-case lowerings "Mask
  representation between phases"'s table describes (a broadcast scalar load
  for a wave-invariant uniform address, a scalarized active-lane store loop
  for a uniform address, a real `llvm.masked.load`/`.store` for a
  *contiguous* divergent address) are deferred, pure performance work --
  see the roadmap's "General performance work" item -- `llvm.masked.gather`/
  `.scatter` is correct, if not optimal, for every case that table
  distinguishes.
- **The scalarization fallback is implemented for any divergent instruction
  with no vector form** (atomics, chiefly, but the fallback is fully
  generic): `FunctionWidener::widenScalarizedFallback` clones the
  instruction once per lane with each operand's extracted scalar value,
  reassembling a result vector when it produces one. As of roadmap step R2
  (feme/docs/Roadmap.md), an `AtomicRMWInst` under a divergent condition no
  longer reaches this generic fallback unmasked: `feme::cpu::LinearizePass`
  now rewrites one the same way it already did a plain `load`/`store`, into
  a `feme.cpu.masked.atomicrmw` call (`feme::cpu::MaskIntrinsics`), and
  `FunctionWidener::widenMaskedAtomicRMW` guards private/physical-address
  atomics in a scalar helper. An inactive lane may hold an invalid physical
  pointer, so an identity operation is not sufficient: no dereference may
  occur. The helper keeps conditional control flow outside the widening
  driver's instruction traversal. Groupshared pointers retain their existing
  identity-based masking (`Xchg` instead writes back the loaded value;
  its concurrency caveat remains unresolved). An
  `AtomicRMWInst` with no divergent operand at all is still always routed
  through this same widening (not left alone as a uniform value would be):
  its side effect accumulates once per lane, so leaving it unwidened would
  silently run it once for the whole wave instead of once per active lane.
  `FunctionWidener::widenScalarizedFallback` itself excludes a generic
  divergent `CallInst` (e.g. an unrecognized math libcall), whose callee
  operand the fallback's per-operand extraction does not know to leave
  alone; such a call remains a diagnosed error.
- **Vector/aggregate leaf decomposition is narrower than the design
  (widened by roadmap steps R12, C3, H6g-b-a-i-a-i-b, and L11).** "Vectors
  become components, not nested vectors" describes splitting *any*
  divergent `<N x T>` (or aggregate) value into `N` separate `<W x T>`
  components, since LLVM has no `<W x <N x T>>`.
  `feme::cpu::SIMDizePass` implements eleven producer shapes: a
  constant-index `insertelement` chain assembling a vector from scalar
  components, the one shape a typed-buffer *store*'s raising actually
  produces (`feme::dxil::OpRaisingPass::raiseTypedBufferStore`); (R12) a
  vector-typed `feme.cpu.resource.*` *load* call (e.g. a typed-buffer
  element read back), decomposed into its `N` components directly as it
  is scalarized rather than a single nested-vector `Widened` entry; (H7o)
  a plain, non-groupshared `LoadInst` of vector type at a divergent
  address (e.g. a per-invocation-divergent index into an ordinary,
  non-groupshared `<4 x float>` array, the classic
  `positions[gl_VertexIndex]` GLSL/HLSL constant-lookup-table idiom),
  decomposed the same way a resource-call load already was; (L11) a
  groupshared `LoadInst` of vector type at a divergent address (e.g.
  reading a whole `float4` row out of a `groupshared float4x4` at a
  per-lane row index), decomposed by `widenGroupSharedLoad`'s own
  per-component `getelementptr`+`llvm.masked.gather` pair -- one per
  vector element, off the same already-widened `<W x ptr>` row address --
  rather than the ordinary-load path's per-lane clone-and-reassemble,
  since a groupshared address is already a real vector-of-pointers value
  and needs no per-lane extraction; and, as of roadmap step C3 (feme/docs/Roadmap.md), a `phi` of vector type
  (the shape a uniform diamond's merge block gives a value reconciled
  across two divergent arms), a `select` of vector type (a scalar `i1`
  condition is shared unchanged by every per-component `select`; a
  per-lane `<N x i1>` condition -- roadmap H6g-b-a-i-a-i-b -- is itself
  decomposed into its own `N` widened components, one used per
  `select`), a `shufflevector` (its mask is always a compile-time
  constant in LLVM IR, so it decomposes with no runtime work at all --
  see "the common HLSL/GLSL swizzle shape" below), ordinary elementwise
  arithmetic/cast (`BinaryOperator`/`UnaryOperator`/`CastInst`) over a
  vector -- the "color = a + b" shape shader code is full of, and by far
  the most common of the nine once it was actually measured against a
  real CTS run (see VulkanCTSReport.md's "Roadmap C3: measured impact") --
  a vector comparison (`fcmp`/`icmp`, H6g-b-a-i-a-i-b), decomposed the
  same way ordinary elementwise arithmetic is: its `<N x i1>` result
  splits into `N` `<W x i1>` components, most commonly consumed by a
  `select`'s own now-per-lane condition -- the common component-wise
  `lessThanEqual`/`greaterThan`-style GLSL comparison feeding a per-lane
  `select`/`mix` -- and (H6g-b-a-i-a-i-b) a vector-typed, homogeneous
  "trivially vectorizable" intrinsic call (`llvm.minnum`/`llvm.maxnum`/
  `llvm.smin`/`llvm.smax`/...) over a vector operand, decomposed the same
  way: one scalar-element intrinsic call per component -- the shape a
  GLSL `min`/`max`/`clamp` builtin over a vec-typed value takes, and,
  measured against a real CTS run, the shape that actually dominates this
  row's own cited `dEQP-VK.mesh_shader.ext.in_out.*` bucket (see
  VulkanCTSReport.md's "Roadmap H6g-b-a-i-a-i-b: measured impact") once
  the row's own `fcmp`/`icmp`/`select`/reduce fixes below let those cases
  progress far enough to reach it.
  Any producer's components may be consumed by another link of an
  insertelement chain, a matched resource-store call's stored-value
  operand, a matched `feme.cpu.masked.store.*` call's stored-value
  operand (H6g-b-a-i-a-i-a: `LinearizePass`'s masked form of an ordinary
  `store` under divergent control flow -- reached, for example, by a mesh
  entry point's `gl_PrimitiveTriangleIndicesEXT[...] = uvec3(...)`, which
  has no canonicalized `feme.stage.*` op of its own to become a resource
  store instead; `FunctionWidener::widenMaskedStore` reassembles each
  lane's vector from its decomposed components and writes it with a
  load-select-store idiom rather than `llvm.masked.scatter`, which cannot
  represent a per-lane vector value), an `extractelement` (C3: a constant
  index reads a component
  directly; a non-constant one now chains `select`s across every component
  instead of being diagnosed -- "a shuffle or a dynamic index becomes
  selects across the components"), a vector-typed `select`'s condition,
  true, or false operand, a `shufflevector`'s vector operand, a
  vector-typed `phi`'s incoming value, an `fcmp`/`icmp` operand
  (H6g-b-a-i-a-i-b), an argument of a `llvm.vector.reduce.*` call
  (H6g-b-a-i-a-i-b: `isSupportedVectorReduceIntrinsic`/`widenVectorReduce`
  -- the shape glslang's `all`/`any`-style GLSL builtins take over a
  component-wise vector comparison, e.g.
  `llvm.vector.reduce.and.v4i1(fcmp ole <4 x float> %a, %b)`; unlike every
  other consumer here, the reduce call's own *result* is not itself
  vector-typed -- it folds a divergent vector's `N` components together
  two at a time with the matching scalar op, landing one lane-wise
  `<W x T>` result in the ordinary `Widened` map instead of
  `WidenedVectorComponents`), an argument of a vector-typed homogeneous
  vectorizable-intrinsic call (H6g-b-a-i-a-i-b, see above), or another
  elementwise arithmetic/cast operand (see
  `FunctionWidener::widenInsertElement`/`widenExtractElement`/
  `widenVectorSelect`/`widenShuffleVector`/`widenVectorElementwise`/
  `widenVectorReduce`/`createWidenedVectorPHIStub`/
  `fillWidenedVectorPHIIncoming`/`checkVectorDecompositionSupported` in
  SIMDize.cpp). A `CastInst` whose operand's element count would not line
  up component-for-component with the result (e.g. `bitcast <4 x i32> to
  <2 x i64>`) remains diagnosed.
  A divergent *aggregate* (struct/array) value gets its own analogous
  decomposition too (roadmap L21): an `insertvalue` chain assembling a
  struct/array from scalar leaves (or from an already-decomposed
  sub-aggregate inserted whole at once), consumed by another
  `insertvalue`'s aggregate-base or inserted-value operand or an
  `extractvalue`'s aggregate operand -- the latter itself a supported
  producer when its own result is a genuine scalar leaf or a nested
  sub-aggregate (`FunctionWidener::checkAggregateValueSupported`/
  `widenInsertValue`/`widenExtractValue`/
  `WidenedAggregateComponents`/`getAggregateComponents` in SIMDize.cpp) --
  the shape `feme::cpu::SPIRVResourceLoweringPass`'s own whole-aggregate
  resource load/store decomposition (roadmap L20) produces once
  reassembled through `feme::cpu::LinearizePass`, confirmed by reducing a
  real `Feature/StructuredBuffer/packed.test` failure. Every leaf this
  decomposition reaches must itself be either a genuine scalar or (roadmap
  L27) a `FixedVectorType` (flattened into that vector's own element count
  worth of flat component slots, since `insertvalue`/`extractvalue` can
  never themselves descend *into* a vector leaf -- only `insertelement`/
  `extractelement` can -- so a whole vector inserted/extracted as one
  struct/array leaf is the smallest granularity `insertvalue`/`extractvalue`
  alone can express for it; `isSupportedAggregateLeafType`/
  `countAggregateLeafScalars`/`flattenAggregateLeafScalarTypes`/
  `getAggregateComponents`/`widenInsertValue`/`widenExtractValue` in
  SIMDize.cpp, confirmed by reducing a real `Feature/Semantics/
  HullSystemValues.test` failure whose hull-stage `InputPatch` control-point
  array holds `float4` leaves), never a nested *aggregate*-of-vector or
  vector-of-aggregate shape (no real case has needed either); a divergent
  aggregate built any
  other way (e.g. an ordinary `LoadInst` of aggregate type, or a
  `PHINode` of aggregate type -- unlike a vector `phi`, no real case has
  needed one yet, since `LinearizePass` fully scalarizes every field of a
  divergent aggregate reassignment into a plain scalar `select` before
  ever rebuilding the struct itself) remains diagnosed rather than
  attempting to build an illegal type; generalizing either further is a
  substantial follow-up of its own, not yet scheduled against a specific
  future milestone. A divergent vector value read back out of such a leaf
  (a vector-typed `extractvalue`) may in turn feed another `insertvalue`'s
  inserted-value operand or an ordinary, non-groupshared `store`'s
  value operand (roadmap L27; `widenGroupSharedStore`'s own analogous
  value-operand widening remains unfixed and is deliberately excluded, as
  no real case yet exercises a divergent vector stored to groupshared
  memory this way).
- **A divergent call to a homogeneous, single-overload-type math intrinsic
  widens directly to its vector-typed overload**, rather than being
  rejected: this covers both `llvm::isTriviallyVectorizable`'s
  target-independent intrinsics (`llvm.sqrt.f32`, `llvm.log2.f32`, ...) and
  the handful of `LLVMMatchType`-shaped DXIL/SPIR-V math intrinsics
  `feme::dxil::OpRaisingPass`'s `DirectOps` table raises that utility
  doesn't itself know about (`llvm.dx.frac`/`.rsqrt`/`.saturate` and their
  `spv` counterparts -- see `isElementwiseVectorizableIntrinsic` in
  SIMDize.cpp). A divergent call whose operands aren't all the same type as
  its result (e.g. `llvm.powi`'s integer exponent) remains a diagnosed
  error, same as any other unrecognized divergent call.

Deviation: milestone 8's implementation narrowed several things described in
"Phase 5: Wave and Builtin Lowering" below; each is called out inline where
it's discussed, and summarized here:

- **Only the wave intrinsics DXIL raising already produces are lowered**:
  `WaveGetLaneCount`, `WaveIsFirstLane`, `WaveActiveAnyTrue`/`AllTrue`,
  `WaveActiveAllEqual`, `WaveReadLaneAt`, `WaveReadLaneFirst`, `WaveAllBitCount`
  (`wave.active.countbits`), `WavePrefixBitCount`, (roadmap step R3)
  `WaveActiveBallot`, and (roadmap step R4) `WaveActiveSum`/`Product`/
  `Min`/`Max`/`BitAnd`/`Or`/`Xor` and `WavePrefixSum`/`Product`. `QuadOp`'s
  `llvm.dx.quad.read.*` family is raised (roadmap step R4) but still not
  lowered here: quad ops need a fixed lane-to-quad mapping this target
  does not yet implement, an explicit v1 non-goal (see "Non-Goals" above).
  `WaveReadLaneFirst` uses a uniform `feme.cpu.wave.readfirst` call,
  selecting the first active lane under the entry/divergence mask. Scalar
  and vector operands preserve their element bit patterns; an empty mask
  returns zero without an out-of-range extraction or poison propagation.
- **`feme::cpu::WaveCalls` introduces the `feme.cpu.wave.*` canonical calls**
  this milestone needs, mirroring how `feme::cpu::ResourceCalls`/
  `BuiltinCalls` split canonicalization (`feme::cpu::SIMDizePass`, which
  widens each wave intrinsic's operand(s) and attaches the wave's entry
  mask) from lowering (`feme::cpu::WaveLoweringPass`, which builds the real
  reduction/scan/broadcast arithmetic) -- not a deviation from the design's
  intent, but an implementation detail the design's own text did not
  anticipate needing a name for.
- **`WaveReadLaneAt`'s lane operand assumed uniform (closed by roadmap step
  R12).** The design's lowering table describes both a uniform-index fast
  path (guarded extract and broadcast) and a varying-index case (one
  guarded extract per result lane); milestone 8 implemented only the
  former, matching the HLSL source language's own requirement that the
  lane argument be uniform across the wave. R12 implemented the
  varying-index case too: `feme::cpu::WaveLowering.cpp`'s `lowerReadLane`
  now builds a genuine per-lane gather (an unrolled lane loop, like
  `WavePrefixBitCount` below) rather than extracting only lane 0 of the
  index and broadcasting it -- a uniform index still produces the correct
  answer, since every lane's gather then happens to read the same source
  lane. `feme::cpu::WaveTTIImpl::getValueUniformity` keeps DXIL's
  `wave.readlane` classified `AlwaysUniform` unconditionally (HLSL's
  language rule guarantees it, and this lets a uniformly-indexed read of
  an otherwise-divergent value stay uniform, e.g. reading a divergent
  per-lane accumulation at a fixed lane), but SPIR-V's broader
  `OpGroupNonUniformShuffle` semantics (which this also lowers, and which
  permit a genuinely varying index) are left at the generic
  operand-divergence rule instead -- conservative (a uniform-index read of
  a divergent value is classified divergent too, since nothing
  distinguishes which operand's divergence matters for an ordinary call),
  but sound, and `feme::cpu::FunctionWidener::widenWaveCall` narrows a
  call the analysis did classify uniform back to a scalar for its callers
  regardless of which format raised it.
- **`WavePrefixBitCount` scans with an unrolled lane loop**, not the
  log2(`W`)-step shuffle scan the design's table offers as an alternative:
  `WaveSize` is a compile-time constant bounded by `feme::cpu::MaxWaveSize`,
  so the unrolled loop (extract, add, insert, once per lane) is a small,
  fixed-size, easy-to-verify-correct instruction sequence, matching the
  scalarization-style unrolled loops elsewhere in this target
  (`FunctionWidener::widenResourceCall`/`widenScalarizedFallback`). A
  shuffle-based scan is pure performance work that can replace it later
  without changing `feme.cpu.wave.*`'s canonical shape.

Deviation: milestone 9's implementation narrowed several things described in
"Phase 6: Group Execution and Barriers" below; each is called out inline
where it's discussed, and summarized here (roadmap step R5,
feme/docs/Roadmap.md, closed the first two; step R24 closed the rest of
the first two's own remaining narrowings):

- **Region splitting supports a straight-line wave body, a single uniform
  loop, or a single uniform branch.** When a non-linear shape cannot be
  split but the entire workgroup fits in one wave, the wrapper keeps its CFG
  and lowers group-sync calls to in-place acquire-release fences with the
  original memory scope. Lockstep active lanes need no inter-wave rendezvous.
  Other unsupported nonlinear multi-wave shapes use the continuation fallback
  described below; the restrictions below describe specialized splitting.
  A `..._with_group_sync` barrier
  inside the design's own worked example -- a uniform loop, keeping the
  iteration outside the region/wave loops -- is recognized by
  `feme::cpu::matchLoopShape` and split by
  `feme::cpu::buildWrapperForLoop`: the loop's header/latch (a pure,
  side-effect-free scalar recurrence -- e.g. a stride-halving reduction's
  own induction variable) are cloned directly into the wrapper as an
  ordinary scalar loop, run once per iteration rather than once per wave.
  Two deviations from that "pure scalar recurrence" model are supported
  (roadmap H159), because a real DXC-compiled loop body routinely mixes
  uniform iteration bookkeeping with genuinely per-lane state:
  a latch containing wave-lane-specific code (a groupshared access, a
  mask, a value defined in the loop's own barrier region) is *outlined*
  as the loop body's own last per-wave region instead of being cloned
  (`LoopShape::LatchIsWaveRegion`); and a header phi whose recurrence is
  computed inside one of those per-wave regions -- a per-lane value that
  could never drive the loop's uniform scalar trip-count condition
  anyway -- is carried in its own slot of the `[WavesPerGroup x SpillTy]`
  per-wave spill array instead of a cloned scalar phi
  (`feme::cpu::WavePersistentValue`). That array is allocated in the
  wrapper's entry block, outside the scalar loop, so a slot in it already
  persists across the loop's backedge: the loop's prefix region seeds it
  once per wave, each use inside a region becomes a reload, and the
  recurrence is stored straight back. Since a slot holds one value at a
  time, every use of such an induction must precede its own recurrence;
  a shape reading it afterwards is diagnosed rather than mis-compiled.
  Roadmap H163 relaxed that last restriction and filled in three gaps it
  exposed. A wave-persistent induction is reloaded at the *top of the
  use's own barrier region* rather than at the use itself, so a use that
  follows the recurrence textually still observes this iteration's value;
  what must be diagnosed is therefore narrower -- a use separated from
  the recurrence by a group-sync barrier -- and a use in the loop's
  post-loop suffix chain is always safe, since the slot then holds
  exactly the value the header phi would carry on the exiting edge. A
  wave body's prefix, loop and suffix chains are outlined into separate
  functions, so a chain boundary is a region boundary even with no
  barrier on it, and the cross-barrier spilling is driven by a list of
  boundaries that includes those two alongside the barriers. Finally,
  outlining the latch can strand a genuinely uniform scalar recurrence
  (a trip counter) inside a per-wave region, where it is neither usable
  by the wrapper nor eligible to be wave-persistent, since the header
  reads it; such a recurrence is instead *cloned* into the wrapper's own
  latch, which is sound exactly when it is side-effect-free, reads no
  memory, and depends only on constants and the loop's own header phis.
  Its operands are snapshotted before the outlined regions' parameter
  rewriting redirects the original copy at its region's argument.
  Only the recognized header induction phis may be cloned as scalar phis:
  a latch merge phi retains predecessor-specific data/control flow and
  makes that latch a per-wave region, even if its other instructions are
  pure. Direct scalar header-phi uses in the post-loop suffix receive the
  same trailing `loopvarN` parameters as body uses, preserving the final
  value across suffix barriers rather than referencing the deleted header.

  A barrier inside a uniform two-way *branch* (as opposed to a loop) is
  recognized by `feme::cpu::matchBranchShape` and split by
  `feme::cpu::buildWrapperForBranch` the same way: the branch's own
  condition (pure, referencing only uniform parameters) is cloned into the
  wrapper as an ordinary scalar `br`, run once for the whole group, and
  each arm's barrier-split regions run through the usual per-wave
  `buildWaveLoop` -- every branch a divergent-control-flow barrier could
  have introduced is already gone by this point
  (`feme::cpu::LinearizePass`), so this shape only needs to handle a
  barrier that survives inside genuinely uniform (e.g. group-id-derived)
  branchy control flow. A merge block with a phi (a value one arm computes
  differently from the other) uses the continuation fallback rather than
  hoisting the branch. A value live across a barrier *within* one arm remains
  out of scope for the specialized branch path (each arm is
  barrier-split independently, and `feme::cpu::EntryWrapperPass` allocates
  only one `barrier_spill` buffer per wrapper, which two independently
  split arms cannot safely share) and is still diagnosed. (Roadmap L45)
  These narrowings apply only to a branch
  `matchBranchShape` chooses to *hoist* out of the region (its own
  condition cloned into the wrapper and run once for the whole group); a
  uniform branch that is instead *barrier-free in both arms*, entirely
  contained within whichever single barrier-delimited region already
  contains it, is left as ordinary intra-region control flow -- condition,
  both arms, and any merge-block phi included, since none of it ever
  needs to be threaded across a barrier or a hoisted branch choice.
  `feme::cpu::isLinearChain`'s own `walkBarrierFreeArm` recognizes this
  "safe diamond" shape and keeps it inside its region rather than
  declining outright on any surviving conditional branch, the way it did
  before this roadmap step. Roadmap H158 extended the same treatment to a
  diamond inside a loop *body*, and H163 generalized the shape itself:
  `feme::cpu::matchBarrierFreeRegion` matches any acyclic, barrier-free,
  single-entry single-exit region, absorbing blocks in topological order
  and stopping when exactly one block with all predecessors in-region
  remains, which is what DXC emits for a run of source-level `if`s. The
  reasoning that makes this safe is the same in every case and does not
  depend on the region's internal shape: with no barrier anywhere inside
  it, such a region can only ever land whole inside one region function,
  so it never needs to be split and the existing linear block-moving
  logic already handles it once the walk's order includes every block. A
  backedge, a non-branch terminator, or a barrier declines the match, so
  that property continues to hold. The one non-obvious guard is that a
  "diamond" inside a loop whose two arms reconverge at the loop *header*
  is really the loop's own closing branch, not a mid-body diamond, and
  must be left to the barrier-free-loop path.
- **A wave body carrying a parameter this pass cannot supply is
  diagnosed, not `llvm_unreachable`'d.** A shader entry point takes no
  parameters of its own -- its inputs arrive through stage-IO or resource
  accesses -- so every parameter of the widened wave body belongs to the
  `feme::cpu::WaveBodyEnv` ABI `feme::cpu::SIMDizePass` appends, plus the
  `loopvarN` scalars `buildWrapperForLoop` adds, and `buildWaveLoop`
  dispatches on those names to build its call. An entry point that
  reached `SIMDizePass` still carrying a parameter of its own keeps it
  ahead of the ABI ones, which that dispatch has no argument for. An
  unexpected *input* shape is not an unreachable state, so `buildWrapper`
  now checks the wave body's parameter names up front and reports an
  unrecognized one through the module's diagnostic handler --
  `feme::cpu::runPipeline`'s `ErrorDiagnosticGuard` turns that into a
  clean pipeline failure -- matching this pass's two existing diagnostics
  rather than crashing the process.
- **Values live across a `..._with_group_sync` barrier, including a
  `phi`, are spilled.** Any SSA value -- a `phi` included -- defined in
  one barrier-split region and used by a later one is spilled into a
  per-wave context array (`feme::cpu::spillValuesLiveAcrossBarriers`) --
  `[WavesPerGroup x SpillTy]`, allocated by the wrapper alongside
  groupshared memory and indexed by the wave loop's `w` -- exactly the
  design's own "context" allocation. A spilled `phi`'s store goes after
  its own block's last phi rather than immediately after itself, since
  every phi in a block must stay grouped at its top. A loop-carried value
  other than the loop's own (uniform) induction variable -- one that would
  need spilling *across the loop's own backedge*, not just across a
  barrier within one iteration -- remains unsupported (`feme::cpu::LoopShape`
  requires every header phi's recurrence to be a pure, uniform
  computation).
- **Only a uniform, unconditionally-executed groupshared access is
  canonicalized -- closed by roadmap step R23.** Three shapes used to
  scalarize into one `getelementptr`/broadcast clone per lane before
  `feme::cpu::rewriteGroupSharedGlobals` ever saw them, diagnosed rather
  than rewired: a divergent (per-lane-varying) index -- the common
  `groupshared[threadIdInGroup]` pattern (`feme::cpu::FunctionWidener::
  widenGroupSharedGEP` now widens it into a real vector-of-pointers
  `getelementptr` instead, which `widenGroupSharedLoad`/`widenGroupSharedStore`
  turn into `llvm.masked.gather`/`.scatter` over the flat buffer); an
  access reached through a `getelementptr` at all, even a uniform one, an
  `atomicrmw` in particular (`widenGroupSharedAtomicRMW` reuses the
  uniform `getelementptr` directly per lane instead of broadcasting it);
  and a *masked* store -- one only some lanes execute, e.g. `if (tid.x ==
  0) Shared[0] = ...` -- even at a uniform address, since
  `feme::cpu::LinearizePass` lowers that into a `feme.cpu.masked.store`
  call that always widens to a real `llvm.masked.scatter`
  (`rewriteGroupSharedGlobals` now retargets the resulting same-value
  broadcast too, whether it is `ConstantFolder`'s fold-then-
  re-materialize of a direct global reference or `getWidened`'s ordinary
  broadcast of a uniform `getelementptr`). A *nested* `getelementptr` (a
  groupshared array of arrays/structs, more than one level deep) was
  originally unsupported in general -- except (roadmap L11) the one
  specific shape `widenGroupSharedLoad`'s vector-typed-result case itself
  produces: a second-level, per-component `getelementptr` off an
  already-divergent, already-widened first-level `<W x ptr>` row address.
  Roadmap L274 closed the remaining gap: `rewriteGroupSharedGlobals`'s
  validation had never been widened past that single divergent-row case,
  even though its own rewriting logic (`retargetGroupSharedProducer`)
  already recursed through a nested `getelementptr` chain of arbitrary
  depth unconditionally. `isSupportedGroupSharedNestedGEPUser` replaces
  the old single-level, vector-typed-only check with a fully general,
  depth- and type-unrestricted recursive one, so an ordinary *uniform*
  nested array-of-array/struct-of-array chain -- e.g. glslang's own
  whole-`AtomicStruct`-field struct-copy pattern, once its per-member
  `CompositeExtract`/`CompositeInsert` further decomposes an array field
  into one access per element -- is now accepted too, alongside the
  pre-existing divergent-row case. Roadmap L430 closed a further gap in
  the same validation: a groupshared pointer *merge* (`PHINode`/
  `SelectInst`, e.g. a conditional `cond ? bufA : bufB` across two
  different groupshared globals, or a loop-carried pointer iterator's own
  self-referential backedge) and a direct pointer *compare* (`icmp eq`/
  `icmp ne` of two groupshared pointers, `OpPtrEqual`/`OpPtrNotEqual`'s
  own lowering) were previously rejected outright, even though both are
  exactly as retargetable onto the flat groupshared buffer as any other
  rooted pointer -- `isSupportedGroupSharedMergeUser`/
  `isSupportedGroupSharedCompareUser` now validate them and
  `retargetGroupSharedMergesAndCompares` resolves a merge's legs eagerly
  against the already-known buffer layout, so a merge's two legs may even
  come from two different globals without any per-global iteration-order
  dependency.
- **`Device` and `All` memory scope are not distinguished.** Both get a
  `fence` visible across host threads (`SyncScope::System`); the design
  only requires the CPU target's memory model, not DXIL's/SPIR-V's finer
  distinction between them, to be sound. A `Group`-only barrier gets
  `SyncScope::SingleThread` instead, since every wave of one group already
  runs on the same host thread in program order.
- **A real SPIR-V import's own `spirv.ControlBarrier` now converts
  directly to one of the two `_with_group_sync` `llvm.spv.*` intrinsics**
  (`feme::(anonymous namespace)::ControlBarrierConversionPattern`,
  `feme/lib/Conversion/SPIRVToLLVM/SPIRVToLLVMPatterns.cpp`, roadmap
  L44) -- rather than falling through to MLIR upstream's own default
  `ControlBarrierPattern`, which lowers it to a call to a mangled,
  `spir_func`-calling-convention external declaration
  (`_Z22__spirv_ControlBarrieriii`) this target has no runtime symbol or
  calling-convention support for at all, aborting the whole JIT process.
  Which of the two intrinsics is picked is decided by `memory_scope`
  alone (`Workgroup` -> `group`, everything broader -> `all`, per the
  bullet above); `memory_semantics`'s own individual ordering bits are
  not parsed further, mirroring roadmap H4b's own
  `isSPIRVGroupSyncBarrier`. This resolves (for `spirv.ControlBarrier`
  specifically) the "No SPIR-V raising produces any of the six barrier
  intrinsics yet" gap the next bullet still describes for every other
  SPIR-V barrier-shaped op.
- **No other SPIR-V raising produces any of the six barrier intrinsics
  yet** (`feme::cpu::matchBarrierCall` recognizes both spellings, matching
  every other raised-op classification in this target, but nothing raises
  the plain `spv.*MemoryBarrier`-shaped ones today, only
  `spirv.ControlBarrier` per the bullet above) -- the same "Raised IR
  prerequisites" gap milestone 3's deviation note already flagged for
  SPIR-V's descriptor-heap extension.

## Summary

FeMe can already import DXIL and SPIR-V, raise both into a common,
format-agnostic "raised" LLVM IR, and retarget that IR to AMDGPU or back to
DXIL/SPIR-V. This document proposes a fourth destination: **the host CPU**,
executed either as an object file or through an in-process **JIT**.

A GPU shader is an SPMD program: the source describes the behaviour of a
single invocation ("lane"), and the machine supplies the parallelism. A CPU
has no such machine. Something has to *choose* how many invocations execute
per hardware thread and rewrite the program accordingly. That choice is this
design's central knob: a **wave size** `W`, chosen by the user, by the
shader, or (failing both) from the host's vector width. The program is
transformed from "one lane per program" into "`W` lanes per program", with
every lane-varying value widened to a `<W x T>` vector, every divergent
branch replaced by an execution mask, and the shader's own wave intrinsics
(`WaveActiveSum`, `WaveReadLaneAt`, ...) lowered to ordinary vector
operations over that mask.

Three pieces are needed beyond the transform itself:

1. A **resource model** — a shader refers to its resources indirectly; a CPU
   program has to get real pointers from somewhere. The execution pipeline
   accepts only **dynamic descriptor heaps** (DXIL SM 6.6+
   `ResourceDescriptorHeap`, SPIR-V's `SPV_EXT_descriptor_heap`), but a
   normalization pass maps traditional bound resources into reserved ranges
   of those same heaps before execution. This keeps the executable ABI and
   every access helper shader-independent rather than introducing the
   one-pointer-argument-per-binding scheme
   `feme::amdgpu::ResourceLoweringPass` uses. Every access through a
   descriptor is bounds-checked.
2. A small **runtime support library** for the operations that do not lower
   to plain IR (typed-buffer format conversion, atomics on formats, and the
   host-side dispatch loop).
3. A **JIT flow** built on ORC, following FeMe's no-global-state rule, so a
   host process can compile and dispatch a shader without touching the file
   system.

## Motivation

- **Reference/fallback execution.** Running a shader without a GPU (or
  without a *conformant* GPU) is how correctness questions get answered:
  WARP, `lavapipe`, and SwiftShader all exist for this reason. FeMe already
  has the front half of such a tool; the CPU target is the back half.
- **Testing FeMe itself.** Every test FeMe has today checks *IR shape*: that
  a `dx.op.*` call became the right intrinsic, that a handle got the right
  target type. None of them check that the translated program *computes the
  right answer*, because there is no way to run it in `lit`. A CPU target
  plus a tiny dispatch tool turns "did we translate this correctly?" into an
  executable question, on any CI machine, with no GPU and no driver.
- **Shader debugging and analysis.** Once a shader is ordinary host code,
  ordinary host tools apply: debuggers, sanitizers, profilers.
- **Compute offload.** A host that already has a DXIL/SPIR-V compute kernel
  and no GPU to run it on can run it on the CPU rather than maintaining a
  second, hand-written implementation.

The first two are the ones driving this design; the second in particular is
what makes the JIT flow a v1 deliverable rather than a follow-up.

## Goals

- Retarget an already-raised `llvm::Module` (from either DXIL or SPIR-V
  import) to the host CPU, as a `feme::Backend` selected the same way every
  other target is (`--target=<host triple>`), reusing
  `feme::TargetMachineBackend` for the final codegen step. **Everything in
  this design operates on `llvm::Module`** — no phase is DXIL- or
  SPIR-V-specific, so the two inputs share the entire pipeline (see
  "Format-Agnostic Operation").
- Support a **wave size** `W` ∈ {4, 8, 16, 32, 64, 128} — every power of two
  in `[4, 128]` — independent of the host's native vector width, selected
  from the user's request, the shader's own declaration, or a host-derived
  default, in that order of authority (see "Wave Size Selection").
- Preserve the semantics of the wave/quad intrinsics FeMe already raises,
  relative to that wave size.
- Define a dynamic resource ABI (a descriptor heap) that survives the shader
  being recompiled at a different wave size and through which every access is
  bounds-checked. Accept both native dynamic resources and finite traditional
  binding ranges by normalizing the latter into that ABI and publishing the
  resulting binding-to-heap map.
- Provide an in-process JIT (`feme::cpu::JITEngine`) that owns dispatch
  management — compilation, the group loop, and the thread pool it runs on —
  `feme::Context`-scoped and free of process-wide mutable state.
- Be testable phase by phase: each transform is an individually
  `feme-opt`-runnable pass with its own `lit` tests, and the whole thing is
  additionally testable by *running* shaders and checking their output
  buffers.

## Non-Goals (for now)

- **Performance parity with a hand-written CPU rasterizer/kernel.** The
  target is correct, reasonably vectorized code, not beating ISPC. Notably,
  this design does no lane-reordering, no repacking of divergent work, and
  no dynamic wave compaction.
- **Graphics pipeline stages, for this document's own v1.** Compute
  (`hlsl.shader = "compute"` / SPIR-V `GLCompute`) is the stage this design's
  eleven milestones above build and test end to end; vertex/pixel shaders need
  a pipeline around them (rasterization, interpolation, blending) that is out
  of scope *here*. That pipeline is no longer hypothetical: it is designed and
  landing in [FeMeGraphicsDesign.md](FeMeGraphicsDesign.md) and
  [Roadmap.md](Roadmap.md)'s R-series (stage-aware `StageCompileOptions`,
  `VertexWrapperPass`/`FragmentWrapperPass`, and the `CompiledStage`
  vertex/fragment entry points are done as of roadmap R27/R28), directly on
  top of the stage-agnostic phases 2-5 this document owns. The transform was
  kept stage-agnostic, and the *wrapper* and resource model were kept
  extensible, for exactly this reason — see "Accounting for Graphics"
  below for what changed and what did not once graphics work actually started,
  and do not read this bullet as FeMe having a compute-only scope: the CPU
  target's planned scope is every graphics stage Vulkan/Direct3D require, with
  compute simply first through this document's own milestones.
- **Unbounded traditional binding ranges.** A finite register/set binding or
  binding array is emulated through a reserved descriptor-heap range. An
  unbounded range has no finite prefix to reserve and must use the source
  format's native dynamic-resource representation instead. See "Resource
  Model".
- **Texture sampling.** Filtering, addressing modes, mip selection and
  format decode are a large body of work with no representation in FeMe's
  raised IR yet (`feme::amdgpu::ResourceLoweringPass` explicitly doesn't
  handle texture handles either). Typed/structured/raw buffers and constant
  buffers only.
- **Derivatives / quad ops** (`ddx`, `ddy`, `QuadReadAcross*`): not
  implemented in v1, but the lane arrangement they need *is* fixed now.
  `W` is a multiple of 4 and lanes are quad-tiled (see "Lane
  linearization"), so in any group whose `X` and `Y` dimensions are even —
  the groups in which quads are defined at all — lanes `4k..4k+3` are a 2x2
  quad in a defined order, and adding these operations later is a matter of
  emitting the shuffles rather than renumbering lanes.
- **Indirect calls and recursion.** Neither appears in DXIL or in the
  SPIR-V subset FeMe imports today.
- **Debug info fidelity.** Preserving line tables through the SIMD-izer is
  desirable and cheap for straight-line code; guaranteeing anything about
  variable locations after widening is not attempted.

## Prior Art

This is a well-trodden problem; the design deliberately follows the
established solutions rather than inventing.

| System | Approach | What this design takes from it |
|---|---|---|
| Whole-Function Vectorization (Karrenberg & Hack, 2011) and the Region Vectorizer | Divergence analysis → CFG linearization with masks → value widening | The overall three-phase shape, and the "analyze, linearize, widen" separation into distinct passes |
| ISPC | SPMD-on-SIMD with a fixed program count ("gang size"), mask stack | Wave size as an explicit compile-time constant; masked memory ops; "all lanes off" branch skipping |
| POCL, Intel's OpenCL CPU runtime | Work-item loops, barrier-delimited regions | The barrier model: split the kernel at barriers into regions, wrap each region in a loop over the waves of a group |
| llvmpipe / SwiftShader | JIT shaders to host code behind a driver | The JIT/ORC flow and the "compile once, dispatch many" split |
| LLVM in-tree | `UniformityInfo`, `StructurizeCFG`, `FixIrreducible`, `UnifyLoopExits`, masked load/store/gather/scatter intrinsics, ORC | Essentially all of the machinery — see below |

The single most important consequence: **almost none of the hard analysis is
new code**. LLVM's `GenericUniformityInfo` already implements
divergence/sync-dependence over an arbitrary "is this value lane-varying?"
predicate, and `StructurizeCFG` already turns reducible divergent control
flow into the structured form a mask-based linearizer wants.

## Execution Model

A dispatch is a 3D grid of **thread groups**; each group is a 3D block of
**invocations** whose dimensions come from `hlsl.numthreads` (recovered by
`feme::dxil::MetadataRaisingPass` for DXIL, and by FeMe's SPIR-V → `llvm`
dialect conversion for SPIR-V — see Design.md). This design adds two levels
between "group" and "invocation":

```
dispatch  = grid of groups                     (host loop, parallel)
group     = ceil(GroupSize / W) waves          (host loop or wave loop, sequential per group)
wave      = W lanes, one SIMD program          (the transformed function)
lane      = one original shader invocation     (one element of every <W x T>)
```

**Lane linearization.** Lane `i` of wave `w` is the invocation at
**quad-tiled index** `w * W + i`. The quad-tiled index tiles the group's
`(x, y)` plane into 2x2 blocks and numbers each block's four invocations
consecutively:

```
QuadTiled(x, y, z) = z * X * Y
                   + ((y / 2) * (X / 2) + (x / 2)) * 4
                   + (y % 2) * 2 + (x % 2)
```

where `X`, `Y` are the group's `hlsl.numthreads` dimensions. Lanes
`4k..4k+3` are therefore a 2x2 quad, in the order
`(x, y)`, `(x+1, y)`, `(x, y+1)`, `(x+1, y+1)` — the arrangement SM 6.6
compute-shader derivatives and pixel shaders both assume.

The tiling only means anything when both `X` and `Y` are even, so when
either is odd the mapping falls back to plain `SV_GroupIndex` order and
quad operations are undefined — matching SM 6.6, which requires even group
dimensions for compute derivatives.

A 1D group (`Y == 1`) is that fallback case, so its mapping is exactly `x`,
i.e. HLSL's `SV_GroupIndex` / SPIR-V's `LocalInvocationIndex` ordering, and
`llvm.dx.flattened.thread.id.in.group` is `splat(w * W) + iota` — the
cheapest possible thing. For an even-dimensioned 2D or 3D group it is that
same vector run through a fixed, compile-time-known permutation, which is a
handful of vector integer ops on constants (`X` and `Y` are constants, and
`w` is the wave loop's index), and constant-folds outright when the wave
loop is unrolled. Every other builtin is derived from the flattened index
as before.

Neither source model specifies which invocation lands in which lane, so
this is FeMe's choice to make; making it a quad-consistent one costs
almost nothing (see "Decisions made now to keep it cheap later") and is
what lets quad ops and derivatives be added later without renumbering
lanes underneath shaders that already observe `WaveGetLaneIndex()`.

Deviation (roadmap L69(a)): the as-implemented `WaveLowering.cpp` does
*not* apply this quad-tiled numbering unconditionally the way this section
originally specified. It uses the plain row-major `flat = w * W + i`,
`x = flat % X`, ... numbering for every entry point by default, and only
reinterprets the physical lane index through the quad-tiled formula above
for a compute entry point that declares `DerivativeGroupQuadsKHR` (a new
`"feme.compute.derivative.group"="quads"` function attribute,
`Vulkan/Pipeline.cpp`, read by `SIMDize.cpp` and threaded to
`WaveLoweringPass` as a per-call operand rather than applied globally).
This narrows the original "quads always, whenever `X`/`Y` are even" intent
to "quads only when a shader actually asked for them," to avoid changing
every existing (non-derivative) compute shader's observed lane-to-
invocation mapping -- and by extension every existing lit/unit test that
hard-codes the row-major formula's expected output -- as a side effect of
a fix scoped only to `DerivativeGroupQuadsKHR` support. `WaveGetLaneIndex`/
`SV_GroupIndex` therefore still observe plain row-major order for every
shader that does not opt into this mode, not the quad-tiled order this
section describes as the default; `DerivativeGroupLinearKHR` (roadmap
L69) needs no such reinterpretation at all, since its own spec-defined
grouping (any 4 consecutive `LocalInvocationIndex` values) already matches
row-major order unconditionally.

Deviation (roadmap L76(b)): every CPU-pipeline pass this section (and the
ones around it) describes -- `SIMDizePass`, `LinearizePass`,
`WaveLoweringPass`, `ResourceLoweringPass`, every stage `*WrapperPass` --
was, as originally implemented, silently scoped to walk only the one
`llvm::Function` `feme::isShaderEntryPoint` flags, on the unstated
assumption that a shader module always has exactly one non-declaration
function to begin with. That assumption holds for every HLSL/DXIL-sourced
module (`dxc` always fully inlines a user-defined helper function into its
entry point before ever emitting DXIL/SPIR-V), but not for a GLSL/glslang-
compiled one: a non-trivial GLSL helper function routinely survives as its
own separate `OpFunction`/`OpFunctionCall` pair, reaching this pipeline as
a genuinely separate, uninlined `llvm::Function` the entry-point-only walk
in every pass above never even visits. The observed symptom was silent
wrong-data corruption, not a diagnosed rejection: the *call site* inside
the (SIMD-widened) entry function fed the untouched, still-scalar callee
an argument only correct for one lane, so every invocation's own output
silently became the one lane's value the callee's own body happened to
read at whatever SIMD offset the vectorized IR left in that argument
register (a uniform broadcast of one lane in the simplest case) --
compounded into outright `NaN` once the callee's own body also divided by
a bound-resource-loaded value that was, for the same reason, itself
subtly wrong for every lane but one. `feme::cpu::InlineHelperFunctionsPass`
closes this gap by restoring the "exactly one non-declaration function per
shader stage" invariant explicitly, as this pipeline's own new first step
(before even `SPIRVBuiltinFoldingPass`): it marks every function
`feme::isShaderEntryPoint` does not flag `alwaysinline` and `internal`,
runs `llvm::AlwaysInlinerPass`, then `llvm::GlobalDCEPass` to remove the
resulting callerless helper bodies -- a no-op (skipped outright) for the
common case of a module with no such helper function to begin with, which
includes every HLSL/DXIL-sourced module and the majority of prior GLSL
test coverage that happened not to exercise a non-trivial helper. See
InlineHelperFunctions.h's file comment for the full analysis, and
VulkanCTSReport.md's L76(b) entry for the real CTS-level repro
(`dEQP-VK.texture.filtering.2d_array.combinations.linear_mipmap_linear.
linear.*_compute`, a compute-shader test harness shared across thousands
of other `dEQP-VK.texture.filtering.*_compute` cases that calls a helper
function performing a perspective-correct barycentric interpolation to
manually reconstruct per-invocation texture coordinates and derivatives)
that led to this finding.

**Partial waves.** `GroupSize` need not be a multiple of `W`. The final wave
of a group runs with an entry mask that has the out-of-range lanes off,
rather than the kernel being specialized per group. When
`GroupSize % W == 0` (the common case) the entry mask is all-ones and every
mask expression folds away.

**Wave size semantics.** `W` is what the shader observes:
`WaveGetLaneCount()` returns `W`, `WaveGetLaneIndex()` returns the lane's
index in `[0, W)`, and every `WaveActive*` reduction reduces over exactly
those `W` lanes, honouring the current execution mask (inactive lanes do not
contribute, matching both DXIL's and SPIR-V's definitions).

### Wave Size Selection

`W` must be a power of two in `[4, 128]`: `{4, 8, 16, 32, 64, 128}`. The
lower bound is the quad (`2x2`) granularity every source model assumes
exists; the upper bound is where the legalized vector code stops being
plausible on any host FeMe targets. There is no scalar (`W = 1`)
configuration: a one-lane wave cannot express quad ops, makes
`WaveGetLaneCount() == 1` visible to shaders that were not written for it,
and is not a wave size any real target reports.

Two independent parties can express an opinion about `W`:

- **The user**, via `--wave-size=N` (`feme`), `-feme-wave-size=N`
  (`feme-opt`), or `JITOptions::WaveSize`.
- **The shader**, via a required wave size: HLSL `[WaveSize(n)]`, which SM
  6.6 encodes as a single value and SM 6.8 as a `(min, max, preferred)`
  range in `!dx.entryPoints` — both of which
  `feme::dxil::MetadataRaisingPass` already normalizes into the
  `"hlsl.wavesize"="min,max,preferred"` function attribute, widening the
  single-value form to `"n,0,0"` — or SPIR-V's
  `SubgroupSize`/`RequiredSubgroupSizeKHR` execution mode.

The resolution rules are:

| User | Shader | Result |
|---|---|---|
| unset | unset | `max(4, HostVectorBits / 32)`, rounded down to a power of two and clamped to 128 |
| unset | set | the shader's value (its preferred size, else the low end of its range) |
| set | unset | the user's value |
| set | set, equal (or user's value inside the shader's range) | that value |
| set | set, different | **error** |

A zero component of `hlsl.wavesize` means "unspecified", so the SM 6.6
spelling `"n,0,0"` reads as a required `n`, not as a range whose preferred
size is zero.

The host-derived default divides by 32 because 32-bit is the width of the
overwhelming majority of lane-varying values in shader code; `max(4, ...)`
keeps a host with no vector unit at all from producing an illegal `W`. A
value outside `[4, 128]` or not a power of two is an error wherever it comes
from, including from the shader — a shader declaring `[WaveSize(3)]` is
malformed, not a request FeMe rounds up.

The conflict case is a hard error rather than a warning-plus-override
because a shader that declares a required wave size is asserting that its
algorithm depends on that size, and silently running it at another one
produces wrong answers with no diagnostic — the exact failure mode a
reference implementation exists to catch. The resolved `W` is recorded on
the compiled artifact so a host never has to re-derive it.

**Independence from host vector width.** `W` is a *semantic* choice, not a
codegen one: `<32 x float>` on a host with 128-bit vectors is legal, and
LLVM's type legalizer splits it into 8 operations. The host-derived default
exists because it is the performance-sensible choice when nothing else has
an opinion, but correctness never depends on it, and the ability to compile
at the wave size a shader was *written* for (e.g. 32, for a shader whose
algorithm assumes `WaveGetLaneCount() == 32`) matters more than the codegen
quality.

## Pipeline Overview

```mermaid
flowchart TD
    DXIL[DXIL] -- Importer + OpRaising + MetadataRaising --> R[raised llvm::Module<br/>llvm.dx.* / llvm.spv.*]
    SPV[SPIR-V] -- Importer + SPIRVToLLVM --> R
    R --> PREP[feme-cpu-prepare<br/>canonicalize + structurize CFG]
    PREP --> BIND[feme-cpu-normalize-bound-resources<br/>bound ranges -> dynamic heap indices]
    BIND --> RES[feme-cpu-lower-resources<br/>canonical resource calls]
    RES --> LIN[feme-cpu-linearize<br/>divergence -> masks]
    LIN --> SIMD[feme-cpu-simdize<br/>widen to &lt;W x T&gt;]
    SIMD --> WAVE[feme-cpu-lower-wave<br/>wave/builtin intrinsics]
    WAVE --> WRAP[feme-cpu-wrap-entry<br/>group/wave loops, barriers]
    WRAP --> RL[link libFeMeRuntimeCPU bitcode<br/>then optimize]
    RL --> TM[TargetMachineBackend<br/>host triple]
    RL --> JIT[feme::cpu::JITEngine<br/>ORC]
```

The numbered phases below are the *transforms* the SPMD model needs: Phase 2
is the uniformity analysis, which is not a box here because it produces no
IR, and bound-resource normalization and resource lowering have no numbers
of their own — they run where the diagram shows them, after Phase 1 and
before Phase 3. Every reference to a numbered phase in this document means
the numbered heading, never a box in this diagram.

Each box is a separate pass with its own `feme-opt` name and its own `lit`
tests, following the precedent set by `feme-dxil-raise-ops` /
`feme-amdgpu-lower-{raised,resources}`. The split points are chosen so that
each pass's input and output are both *printable, checkable* LLVM IR:

- After `feme-cpu-lower-resources`, source-format handles and accesses are
  canonical `feme.cpu.resource.*` calls carrying explicit heap indices; no
  descriptor has been loaded and no format-specific control flow has been
  introduced — checkable without reasoning about masks or vectors.
- After `feme-cpu-linearize`, control flow is (almost) straight-line and
  masks are explicit `i1` values on `feme.cpu.masked.*` calls — checkable
  without reasoning about vectors.
- After `feme-cpu-simdize`, everything is `<W x T>` — checkable without
  reasoning about the group wrapper.

Bound-resource normalization and resource canonicalization run *before*
linearization/widening deliberately: the first reduces both source binding
models to dynamic heap indices, and the second records what each access means
without choosing how a wave executes it. Phase 3 can therefore predicate
resource calls like any other side effect, and Phase 4 can scalarize a
varying call over active lanes without ever forming a vector of descriptor
aggregates. The scalar helper definitions are linked only after SIMDization,
so their internal format dispatch is ordinary host control flow that never
passes through the shader linearizer.

### Raised IR prerequisites

The CPU pipeline begins only after the source front end has raised every
shader operation it needs into the shared `llvm.{dx,spv}.*` vocabulary. In
particular, both input paths must represent dynamic and bound handle creation,
including binding range length and dynamic array index;
typed/structured/raw/constant-buffer accesses; barrier scope and memory
semantics; and every supported wave operation. DXIL op raising and SPIR-V
conversion do not cover all of those operations today; closing those gaps is
an explicit prerequisite, not work hidden inside a CPU pass.

The CPU target depends on the descriptor-heap extensions named in the
Resource Model even when the corresponding support has not yet landed in
LLVM's SPIR-V reader or backend. FeMe adds the importer/conversion support it
needs. Any operation that remains source-specific or whose semantics the CPU
pipeline does not support is diagnosed before preparation, rather than
surviving until host instruction selection.

#### Shader model 6.9 and 6.10 operations

DXIL 1.9 and 1.10 operations are raised in `OpRaising.cpp` into the same
vocabulary, so the CPU passes see no new operation kinds:

- **Long vectors.** DXIL 1.9 vectors of up to 1024 elements are ordinary
  LLVM vectors, and the elementwise intrinsics already handle any width.
- **`RawBufferVectorLoad` and `RawBufferVectorStore` (303, 304).** These
  are split into consecutive `llvm.dx.resource.{load,store}.rawbuffer`
  accesses. Each access holds at most four 16- or 32-bit components, or two
  64-bit ones, which is what the raw-buffer helpers implement. The load's
  status reports the first access's residency.
- **`VectorReduceAnd` and `VectorReduceOr` (309, 310).** These become
  LLVM's `vector.reduce.{and,or}`.
- **`FDot` (311).** It already raised to the vector dot product.
- **`GetGroupWaveIndex` and `GetGroupWaveCount` (312, 313).** A group's waves
  hold consecutive flattened thread indices. The index is the flattened
  thread index divided by the lane count, and the count is the group size
  divided by the lane count, rounded up. This matches stock WARP. Calls
  outside an entry point with a known group size stay unraised and are
  diagnosed.
- **`DebugBreak` and `IsDebuggingEnabled` (343, 344).** These are a no-op
  and `false`. Stock WARP's default conditional mode breaks only when a
  debugger is attached, and no debugger is attached to FeMe's JIT code.
- **Ray tracing additions.** See [DXIL mapping](#dxil-mapping).
- **Linear algebra (322-342).** These raise to `feme.linalg.*` calls. See
  [Linear algebra](#linear-algebra).

- **Shader execution reordering (262-289, 317, 321).** See
  [Hit objects](#hit-objects).

Ops 305-308 are reserved, and stock leaves them unimplemented. They are left
unraised and fail with a diagnostic that names the op.

#### Linear algebra

The SM 6.10 linear algebra ops follow the preview stock WARP's semantics.
Its handlers (`Implement_DXIL_LinAlg*`) are the reference; FeMe derives the
behavior from them and does not share code.

- **Raising.** `OpRaising.cpp` turns ops 322-342 into `feme.linalg.*` calls
  (`feme/Transforms/DXIL/LinAlgOps.h`). A matrix stays an opaque
  `%dx.types.LinAlgMatrix*` value whose type name encodes the component
  type, M, N, use and scope.
- **Storage.** `feme-cpu-linalg-lowering` (`LinAlgLowering.cpp`) runs before
  the linearizer. It gives every matrix value its own entry-block `alloca`
  of W lanes x S 32-bit slots, with no aliasing between values. A float
  element (f32, f16 or f8) holds its f32 value. An integer element holds its
  sign- or zero-extended value. In memory, f8 matrices use f16 elements, as
  stock's do.
  - A thread-scope matrix keeps all M x N elements, row-major, in each lane.
  - Wave and threadgroup scope use stock's wave layout. Use A spreads rows
    over the lanes and use B and accumulators spread columns, each lane
    holding `ceil(dim / W)` rows or columns. Rows or columns past M or N are
    padding slots. Like stock, loads and stores still address padding
    slots, so a wave wider than a dimension stores its padding elements
    past the matrix's last row or column. Threadgroup scope computes the
    whole matrix in every wave, as stock does.
  - A shader whose matrices need more than 1 MiB of storage per wave is
    rejected at compile time.
- **Control flow.** A matrix `phi` becomes copies at the end of each
  incoming edge, after splitting critical edges. A backedge copy on an empty
  relay block moves into the relay's exiting predecessor, so the linearizer
  can still promote the relay as the loop latch. `MatrixLength` lowers to
  the constant S, and its users and the branches they feed are folded, so a
  `Length() != 0` loop guard is not a divergent exit.
- **Masks.** Each lowered `feme.cpu.linalg.*` call carries a mask operand
  that the linearizer narrows. Stores and accumulations run under the side
  effect mask. `SIMDizePass` spills per-lane operands to W-element arrays
  and calls the `feme.cpu.rt.linalg.*` runtime entry points with the mask
  and the wave width. Thread-scope operations run only the masked lanes.
  Wave- and group-scope operations are collective: they compute for every
  lane when any lane executes them, but stores and accumulations write only
  the executing lanes' elements.
- **Runtime.** `FeMeRuntimeCPU.c` holds the entry points, which are
  `noinline`. The scalar conversion, f8 and matrix multiply helpers take a
  generic matrix description, so other matrix front ends (for example
  SPIR-V cooperative matrices) can share them. Their rules, from stock:
  - float narrowing rounds to nearest even, and float to integer behaves
    like `cvtps2dq` (NaN and out-of-range values become `INT32_MIN`);
  - f8 is e4m3fn, which saturates to 448 and has no infinity, or e5m2;
  - a NaN narrowed to f16 or e5m2 keeps a payload folded from its fraction,
    and one narrowed to e4m3fn becomes its only NaN, `0x7F`;
  - products accumulate in order and unfused in f32, and integer results
    wrap;
  - the optimal layouts use stock's `align4(bytes * N)` row stride, and only
    thread-scope matrices accept them.
- **Bounds.** Descriptor offsets and strides use stock's wrapping 32-bit
  arithmetic, then a 64-bit bounds check. Out-of-bounds loads read zero and
  out-of-bounds stores and accumulations are dropped. Groupshared indices
  wrap to the array's size. 8-bit elements are not accumulated, as stock
  requires 16-bit or wider accumulation.

## Format-Agnostic Operation

Everything from `feme-cpu-prepare` onwards operates on `llvm::Module`, and
no phase knows whether the module came from DXIL or from SPIR-V. This is a
requirement, not an accident of the implementation:

- **DXIL is a first-class input.** The reference-execution and
  FeMe-self-testing use cases that motivate this design are mostly about
  DXIL today, so "SPIR-V works and DXIL mostly works" is not an acceptable
  outcome. Every DXIL compute shader using supported resource operations and
  either native dynamic resources or finite bound ranges must run.
- **One pipeline, two front ends.** DXIL and SPIR-V converge at raised IR
  (see Design.md); putting the CPU pipeline entirely after that point means
  the divergence analysis, linearizer, widener, wave lowering and wrapper
  are written and tested once. The alternative — SIMD-izing in MLIR on the
  `spirv` or `vector` dialect — would be more expressive but would keep the
  two inputs apart until much later and leave DXIL with a second
  implementation of the same transform.

Raised IR still carries the two parallel intrinsic spellings —
`llvm.dx.thread.id` and `llvm.spv.thread.id`, and so on — because raising
preserves the source's own vocabulary rather than inventing a third. The CPU
passes therefore match on the *pair*, exactly as
`feme::amdgpu::RaisedLoweringPass` already does, through one shared
classification helper rather than a `dx`/`spv` switch per pass. That helper
and `BoundResourceNormalizationPass`'s binding-identity decoder are the only
places in the CPU pipeline where the input format is visible, and their tests
are the only tests that need writing twice. Normalization erases that last
resource-addressing distinction before `ResourceLoweringPass`.

Two consequences for the phase descriptions below:

- Phase 1 is where the format-specific cleanup lives:
  `feme::dxil::IntrinsicExpansionPass` for the DXIL-only intrinsics, and CFG
  structurization, which DXIL input needs and SPIR-V input has already had.
  After Phase 1 and bound-resource normalization the module is uniform in
  shape regardless of origin.
- Every `lit` test for a later phase is written against raised IR directly,
  so it does not care which importer produced it; the end-to-end tests are
  run from both a DXIL and a SPIR-V input of the same shader, which is what
  actually proves the claim.

## Phase 1: Preparation (`feme::cpu::PreparePass`)

Gets the raised module into the shape the later phases assume:

- **`feme::dxil::IntrinsicExpansionPass`** (already exists) for the DXIL-only
  intrinsics with no direct CPU equivalent.
- **Unify divergent exit nodes** (`feme::cpu::unifyDivergentExitNodes`,
  roadmap L71): merges every `ret` block in the function into one shared
  one *before* structurizing, converting a GLSL/HLSL early-return bounds
  check (`if (cond) return;`, very common in a compute shader with no
  other bounds enforcement) into an ordinary reconverging `if` --
  `StructurizeCFG` cannot represent a branch to a `ret` block as a normal
  reconverging arm at all, so without this step such a function reaches
  `feme::cpu::verifyStructured`'s "every divergent branch has a
  reconvergence point" postcondition already violated. Always unifies
  unconditionally rather than only when a branch is actually reached
  divergently (a `UniformityInfo` analysis this step deliberately skips):
  this project's own SPMD execution model (`feme::cpu::WaveTTIImpl`)
  treats every branch as potentially divergent, so the analysis would
  never actually save unifying anything in practice. Mirrors AMDGPU's own
  `AMDGPUUnifyDivergentExitNodes`, an in-tree precedent for exactly this
  `StructurizeCFG` limitation.
- **Structurize control flow**: `FixIrreducible` then `StructurizeCFG` (both
  in-tree, both target-independent). SPIR-V input already went through
  MLIR's structurizer during import; DXIL input has not and can be
  arbitrarily unstructured. `UnifyLoopExits` runs alongside, as
  `StructurizeCFG` requires it. Because DXIL is a first-class input, a CFG
  these passes handle badly is a bug to fix here, not an input to reject.
  `BreakCriticalEdges` runs immediately after: `StructurizeCFG`'s own "Flow"
  blocks (built to merge a divergent branch's two arms back together) can
  leave a critical edge behind, which the linearizer's mask-merging cannot
  be built on top of (see `feme::cpu::verifyStructured`'s "no critical
  edges" postcondition, roadmap milestone 5's "CFG restructurization test
  suite").
- **`LowerSwitch`**: the linearizer handles two-way branches only.
- **Promote what can be promoted** (`mem2reg`/SROA): an `alloca` that stays
  in memory becomes a per-lane array in Phase 4 (see below), which is
  correct but much worse code, so it is worth running SROA first.
- **Simplify tiny compute loops**: after SROA, promotion and `LowerSwitch`,
  compute entries run LLVM's loop unroller with a full-unroll maximum of
  two header trips and upper-bound reasoning enabled, only when scalar
  evolution proves at least one such tiny loop exists. Entries without
  eligible loops retain their CFGs. LLVM's normal cost
  model remains in force; partial/runtime unrolling and peeling are
  disabled. A following `SimplifyCFG` removes dead edges before exit
  unification and structurization obscure the original induction proofs.
  This handles single-body-iteration loops with conditional early exits
  (including unreachable barrier paths), without adding graphics unroll
  requests or claiming support for general nested/divergent barriers.
- **Canonicalize entry points**: exactly one entry point of the requested
  `feme::ShaderStage` -- `Compute` unless a caller asks otherwise -- is
  selected (by name, from options; see "Stage identity" in
  FeMeGraphicsDesign.md, and `feme::getShaderStage` for the
  `feme.shader.stage`/`hlsl.shader` attributes it reads). Retain its reachable internal
  call graph, remove other entry points and unreachable definitions, and
  diagnose a call graph that cannot be isolated. Every retained definition
  goes through the CPU pipeline; the wrapper in Phase 6 needs a single root.

Nothing here is FeMe-specific except the pass ordering and the entry point
selection, so this pass is mostly a pipeline builder.

## Phase 2: Uniformity Analysis (`feme::cpu::computeWaveUniformity`)

Widening every value to `<W x T>` would be correct and slow. The interesting
question is which values are *lane-varying* (divergent) and which are
uniform across the wave; uniform values stay scalar, uniform branches stay
branches.

LLVM's `llvm::UniformityInfo` (`GenericUniformityInfo<SSAContext>`) already
implements exactly this analysis, including the hard part (sync dependence:
which values become divergent because of *where* control flow reconverged).
It is driven entirely through `TargetTransformInfo`:
`hasBranchDivergence()` and `getValueUniformity()`. Neither the
`DirectX` nor the `SPIRV` target implements those hooks, and the host target
(x86, AArch64) answers "no divergence" — so FeMe supplies its own:

```c++
/// A TargetTransformInfo implementation describing the SPMD execution model
/// of a raised shader, independent of the host it will run on: branches are
/// divergent, and the lane-varying builtins are the sources of divergence.
class WaveTTIImpl : public llvm::TargetTransformInfoImplBase { ... };

/// Computes UniformityInfo for `F` under the SPMD model.
llvm::UniformityInfo computeWaveUniformity(llvm::Function &F,
                                           llvm::DominatorTree &DT,
                                           llvm::CycleInfo &CI);
```

Divergence sources are the lane-varying builtins FeMe already raises:
`llvm.{dx,spv}.thread.id`, `.thread.id.in.group`,
`.flattened.thread.id.in.group`, `llvm.dx.wave.getlaneindex`, and every wave
op whose result is per-lane (`WavePrefix*`, `WaveReadLaneFirst` is *uniform*,
etc.). Group ids and constants are uniform. A load through a uniform address
is uniform only when the memory value is proven invariant across the wave;
otherwise it remains lane-observable and is scalarized in Phase 4. A
`feme.cpu.masked.atomicrmw.*` call (`feme::cpu::MaskIntrinsics`) -- and a
plain, not-yet-lowered `llvm::AtomicRMWInst` (the shape this analysis
actually sees whenever it runs before `feme::cpu::DiamondFlattener`'s own
`applyStageMasks` has had a chance to convert one into that call form;
roadmap milestone L43) -- is likewise
always a divergence source, *even when every one of its own operands is
uniform*: it stands in for one genuine, real per-lane atomic
read-modify-write (Phase 4's `widenMaskedAtomicRMW`), whose result differs
by lane by construction (e.g. every lane racing to increment one shared
counter via a uniform pointer, value and mask still gets a genuinely
different pre-increment value back) -- the ordinary operand-driven default
rule would otherwise call it uniform whenever its operands happen to be,
leaving a real consumer branch unwidened and silently reading `poison`
(roadmap milestone L41's JIT-link crash) or left entirely unflattened by
`DiamondFlattener` (roadmap milestone L43).

Task-payload atomic read-modify-write and compare-exchange results are also
divergence sources, both as `feme.stage.task.payload.*` calls and after
linearization rewrites them to `feme.cpu.masked.task.payload.atomicrmw.*` or
`feme.cpu.masked.task.payload.cmpxchg.*`. Uniform offsets, operands and masks
do not make their results uniform. Phase 4 must preserve each invocation's
returned value when deriving an output slot or deciding which invocation
won a compare-exchange.

This result guides Phase 3 but is not retained across that pass: CFG
linearization replaces phis, creates masks and rewrites calls, invalidating
an ordinary `UniformityInfo`. Phase 4 recomputes uniformity over the
linearized function, treating the explicit mask operations and canonical
resource calls as divergence sources where appropriate. For internal calls,
the CPU pipeline computes a fixed-point summary of which formal parameters
are varying across all call sites; a function is cloned when different call
sites require incompatible uniform/varying specializations.

This is an analysis, not a transform, and gets coverage entirely through a
`feme-opt -passes='print<feme-cpu-uniformity>'` printer, so `lit` tests can
check it the way `print<uniformity>` does upstream: `FileCheck`-ing the
printer's `DIVERGENT:` output is easier to read and debug than asserting
`isDivergentAtDef` calls directly against `UniformityInfo` in a `gtest`
(see the Status section's milestone 2 deviation note).

**Alternative considered:** teaching the in-tree `DirectX`/`SPIRV` TTIs
these hooks upstream, so `UniformityInfoAnalysis` works out of the box.
That's arguably where this belongs long-term, and is a strictly larger
change (it affects those targets' own pipelines); FeMe's own TTI is not
mutually exclusive with it and can be deleted later.

## Phase 3: Linearization and Predication (`feme::cpu::LinearizePass`)

Turns divergent control flow into data flow over an explicit execution mask,
before any widening happens. Working on scalar IR here (masks are `i1`, not
`<W x i1>`) keeps this pass's tests readable and its logic independent of
`W`.

- Each block gets an **entry mask** value: the disjunction of the edge masks
  reaching it, where an edge mask is the predecessor's mask conjoined with
  the (possibly negated) branch condition.
- **Divergent two-way branches** become unconditional fallthrough; both
  sides execute under their masks. Blocks are visited in a topological order
  of the structurized CFG, so a mask is always available when needed.
- **Divergent `phi`s** become `select`s of the incoming edge masks.
- **Loops with divergent exits** keep their backedge, but the latch's
  condition becomes "any lane still active", and the loop body runs under a
  per-iteration active mask (lanes that exited are masked off for the
  remaining iterations). Values live out of the loop are captured under the
  exit mask into a loop-carried value.
- **Uniform branches stay branches.** This is the entire payoff of Phase 2,
  and also the mechanism for the "skip a block when all lanes are off"
  optimization: a *divergent* branch whose taken block is expensive can be
  guarded by a uniform `if (mask != 0)` test (`feme.cpu.mask.any` below).
  That guard is not emitted in v1 — it trades a branch misprediction for
  skipped work, so which blocks deserve it is a heuristic that wants
  measurements rather than a rule, and it is part of the performance work
  the roadmap defers until correctness is established.
- **Early `ret`** under divergence becomes a mask update plus a jump to a
  unified exit; the shader's "still running" mask is conjoined into every
  subsequent block's mask.
- **Side-effecting operations** (stores, atomics, resource writes) are *not*
  predicated by control flow any more, so they are rewritten into the
  **masked intrinsic forms** described below, which carry their governing
  mask as an explicit `i1` operand. Loads from addresses that could be
  lane-varying get the same treatment: an unmasked gather can fault on a
  lane that was never supposed to execute.
- **Canonical resource calls** are similarly rewritten to masked forms. A
  resource helper is never invoked for an inactive lane, so its descriptor
  and resource bounds checks cannot touch memory on behalf of control flow
  the source program did not execute.

### Exit captures and nested-cycle uniformity

Every nonconstant value captured at a divergent exit check uses a sticky
loop-carried shadow, before merging with either a header exit capture or a
natural latch exit value. This also applies when the final latch-to-exit
edge is newly introduced. Constants do not need shadows: poison-initialized
shadows of constant exit tags can make an enclosing dispatch spuriously
divergent. Equal raw header/check captures still need the natural header
value on lanes that never take the check exit.

For folded header exits, install the new latch-to-exit edge before building
exit-value PHIs, so those captures include every final predecessor. Freeze
captured values before completing and simplifying the active-mask PHIs.
Otherwise an inner loop's final counter can disappear when its old header
exit relay becomes unreachable, corrupting an enclosing loop's induction.

The cycle traversal retains its original cycle information and uniformity
snapshot. After new captures and the current cycle's mask backedges are
complete, a separate dominator tree and freshly computed cycle information
support a temporary uniformity analysis. Only captured values and their
users that this fresh analysis proves divergent have their old uniform
verdicts invalidated. The original, partially mutated cycle information
must never be used for this reanalysis. Diamond flattening queries the
current condition's value verdict rather than a stale block-keyed
terminator verdict. This preserves uniform nested trip-count checks while
allowing a newly divergent captured exit tag to be lowered by its parent.

### Mask representation between phases

Masks are carried in the IR, in a family of FeMe-internal intrinsics that
mirror LLVM's `llvm.masked.*` intrinsics but with a scalar `i1` mask, so
that everything Phase 3 produces is printable IR a `lit` test can match and
`feme-opt` can round-trip:

```llvm
declare float @feme.cpu.masked.load.f32(ptr %p, i32 immarg %align,
                                        i1 %mask, float %passthru)
declare void  @feme.cpu.masked.store.f32(float %val, ptr %p,
                                         i32 immarg %align, i1 %mask)
declare i32   @feme.cpu.masked.atomicrmw.add.i32(ptr %p, i32 %val, i1 %mask,
                                                 i32 immarg %ordering)
declare { i32, i1 } @feme.cpu.masked.cmpxchg.i32(ptr %p, i32 %cmp, i32 %new,
                                                 i1 %mask, i32 immarg %ordering)
declare i1    @feme.cpu.mask.any(i1 %mask)
```

- **The name prefix is `feme.cpu.`, not `llvm.feme.cpu.`.** `llvm.`-prefixed
  names are reserved for
  in-tree intrinsics: LLVM would treat such a declaration as an intrinsic
  with no known ID, which loses attribute handling and is not something
  out-of-tree code should rely on. `feme.cpu.*` functions are ordinary
  declarations with the right attributes applied explicitly
  (`nounwind willreturn`, plus `memory(argmem: read)` /
  `memory(argmem: readwrite)` as appropriate), so the optimizer treats them
  no worse than it treats an opaque call, and no better than it should.
- **Names are type-mangled** in the `.f32` / `.v4i32` style, and are
  created and recognized through one helper header
  (`Transforms/CPU/MaskIntrinsics.h`) rather than by string matching at
  each use.
- **The wave's entry mask is a trailing `i1` parameter** on the function
  Phase 3 rewrites, not a magic call. Phase 4 widens it to `<W x i1>` like
  any other value, and Phase 6's wrapper supplies it — all-ones except for
  a group's final partial wave.
- **`feme.cpu.mask.any`** exists so the "skip this region when every lane is
  off" guard is expressible before widening; Phase 4 turns it into
  `llvm.vector.reduce.or` over the widened mask.

Phase 4 consumes every one of these — a `feme.cpu.masked.*` or
`feme.cpu.mask.*` call surviving into Phase 5 is an assertion failure, not a
call the backend will attempt — lowering them to the real thing. The
`feme.cpu.resource.*` calls are the exception: Phase 4 rewrites them into
per-lane calls to the same declarations, which stay unresolved until the
runtime bitcode link supplies their definitions.

| Phase 3 form | Phase 4 lowering |
|---|---|
| `feme.cpu.masked.load` at a uniform address, memory proven wave-invariant | one guarded scalar `load`, broadcast to active lanes |
| `feme.cpu.masked.load` at a uniform address, memory lane-observable | scalarized active-lane loop |
| `feme.cpu.masked.load` at a contiguous divergent address | `llvm.masked.load` |
| `feme.cpu.masked.load` at an arbitrary divergent address | `llvm.masked.gather` |
| `feme.cpu.masked.store` to a uniform address | scalarized active-lane loop, in ascending lane order |
| `feme.cpu.masked.store` to a contiguous/arbitrary divergent address | `llvm.masked.store` / `llvm.masked.scatter` |
| `feme.cpu.masked.atomicrmw` / `.cmpxchg` | scalarized lane loop guarded by the widened mask |
| masked `feme.cpu.resource.*` call | scalar helper call in an active-lane loop |
| `feme.cpu.mask.any` | `llvm.vector.reduce.or` |

**Alternatives considered.** Operand bundles on the instruction survive
printing too, but bundles on non-call instructions are not a thing LLVM
supports, so every masked `load`/`store` would have had to become a call
anyway — at which point it may as well be a call with a name that says what
it means. An out-of-IR side table (a `DenseMap` from instruction to mask,
computed by Phase 3 and consumed by Phase 4) keeps the intermediate IR
clean, but makes the two phases inseparable: Phase 4 could not be run on
hand-written IR in a `lit` test, and Phase 3's output could not be checked
without a printer that reinvents this representation anyway. That conflicts
directly with this design's per-phase testing goal, which is the deciding
factor.

## Phase 4: Widening (`feme::cpu::SIMDizePass`)

Rewrites the linearized function to operate on `W` lanes. The pass takes `W`
as an explicit option (`feme-opt -passes=feme-cpu-simdize -feme-wave-size=8`).

| Construct | Widened form |
|---|---|
| Divergent value of scalar type `T` | `<W x T>` |
| Divergent value of vector type `<N x T>` | `N` separate `<W x T>` values, one per component |
| Divergent value of aggregate type | one widened value per scalar leaf, by the same two rules |
| Uniform value | unchanged (broadcast at use sites that mix) |
| Elementwise op | same op on `<W x T>` |
| `select`/mask | `<W x i1>` |
| Uniform-address `load`/`store` | load stays scalar and broadcasts when the memory is wave-invariant; otherwise a scalarized active-lane loop, stores in ascending lane order (see "Mask representation between phases") |
| Divergent-address `load`/`store` | `llvm.masked.gather` / `llvm.masked.scatter` |
| Contiguous divergent address (address = base + lane*stride, stride == size) | `llvm.masked.load` / `llvm.masked.store` — worth detecting, it's the common case for `buf[tid]` |
| `alloca T` | Implemented (roadmap L84), but scoped narrowly: only for an `alloca` that `feme::cpu::LinearizePass`'s masking (`feme.cpu.masked.load.*`/`.store.*`) has already flagged as holding a per-lane-divergent *value* despite a compile-time-uniform *address* (the case a uniformity analysis can never detect on its own, since it tracks an access's address operand, not the history of which divergently-executed store last wrote through it) -- see `FunctionWidener::widenMaskedAlloca`/`widenMaskedAllocaGEP` in `SIMDize.cpp`. Widens to `alloca [W x T]`, indexed by lane, with a real `<W x ptr>` of distinct per-lane slot addresses; a plain uniformly-accessed `alloca` outside this set is left completely untouched (correct as-is, no widening needed). Roadmap H111(b): a *plain, unconditional* store into such an `alloca` (e.g. a local constant lookup table's own single whole-array initializer, never itself a masked call since it always executes) also needs `widenMaskedAllocaStore` to replicate it once per lane into that lane's own real address -- left as "uniform: unchanged" instead, only one lane's copy ever got initialized, corrupting every other lane's later masked read of it. SROA-back-into-vectors for the uniform case remains unimplemented. |
| Call to a non-entry internal function | widen the callee too (whole-function vectorization of the call graph, bottom-up), passing the mask as an extra argument |
| Call to a math libcall (`llvm.sin.f32`, ...) | vector-typed intrinsic call, letting the host's vector library / scalarizer handle it |
| Atomic RMW / cmpxchg | scalarized lane loop (see below) |
| `feme.cpu.masked.*` call from Phase 3 | the corresponding `llvm.masked.*` intrinsic (see "Mask representation between phases") |
| masked `feme.cpu.resource.*` call | scalar helper call for each active lane; results are reassembled into the widened value |

**Scalarization fallback.** Any operation with no vector form is emitted as
a `W`-iteration loop (or unrolled sequence) over the lanes, guarded by the
mask. Atomics are the main user; correctness of ordering between lanes of a
wave is preserved because the lanes are genuinely sequential on a CPU.
Having this fallback is what lets the pass be *total* — it never has to bail
out on an unsupported opcode, which matters a lot for a target whose job is
"run any shader".

**Vectors become components, not nested vectors.** LLVM has no `<W x <4 x
float>>`, and shader code is full of `float4`s, so a divergent value of
vector type is split into one widened value per component — the
structure-of-arrays form a GPU register file has anyway. A
`<4 x float>` typed-buffer load through a resource call therefore produces
four `<W x float>` values, `extractelement`/`insertelement` at a constant
index become value selection at no cost, and a shuffle or a dynamic index
becomes selects across the components. Aggregates decompose the same way,
which is also what makes the `alloca` row above work for a `struct` that
SROA did not promote.

**Uniform-value hoisting.** This pass recomputes uniformity on Phase 3's
linearized IR and never widens a value that result calls uniform. It may
reuse Phase 2's call-graph summaries, but not its invalidated per-value
analysis result.

**Wave-body interface.** Phase 4 gives the SIMDized body an explicit internal
signature containing the group id, wave index, entry mask, both descriptor
heap pointers and counts, the root constant pointer and size, and the
groupshared pointer — the parameters resource lowering and Phase 3 accreted,
now widened where widening applies. Phase 5 lowers
builtins from these parameters; Phase 6 constructs the loops that supply
them. This internal interface is not the exported kernel ABI.

## Phase 5: Wave and Builtin Lowering (`feme::cpu::WaveLoweringPass`)

Once everything is `<W x ...>`, the wave intrinsics are ordinary vector
operations. This is the phase that most justifies the whole approach — a
wave op on a GPU is a cross-lane hardware instruction, and on a CPU it's a
reduction over a vector register:

| Intrinsic | Lowering (`M` = execution mask) |
|---|---|
| `wave.getlaneindex` | `iota` (constant `<W x i32>`) |
| `WaveGetLaneCount` | constant `W` |
| `wave.is.first.lane` | `M != 0 && lane == cttz(bitcast M to iW, false)` |
| `wave.any` / `wave.all` | `reduce.or(M & X)` / `reduce.and(M ? X : true)` |
| `wave.all.equal` | guarded broadcast of the first active lane, compared under `M` |
| `wave.readlane(X, i)` | uniform `i`: guarded extract and broadcast; varying `i`: one guarded extract per result lane, or -- once `W` reaches `feme::cpu`'s `ReadLaneMemoryGatherMinWaveSize` -- one guarded `getelementptr`/`load` per result lane out of entry-block scratch memory |
| `WaveReadLaneFirst` | guarded extract at `cttz(M, false)`, broadcast back |
| `WaveActiveBallot` | `bitcast (M & X) to iW`, split and zero-pad into the source ABI's 32-bit result words |
| `wave.active.countbits` | `ctpop(bitcast (M & X))` |
| `WaveActiveSum/Product/Min/Max/BitAnd/...` | `llvm.vector.reduce.*` over `select(M, X, identity)` |
| `WavePrefix*` | inclusive/exclusive scan; log2(W)-step shuffle scan, or a lane loop for large `W` |
| Thread/group ids | derived from Phase 4's group-id and wave-index parameters |

Every row here is a small, independently testable rewrite, which is how this
phase's `lit` tests are organized (one `CHECK` function per intrinsic, at a
couple of wave sizes).

**Two halves, separately usable.** The last row is not a wave operation: the
thread and group id builtins are lane arithmetic on the wave-body parameters
and have a meaning for any execution, wave-shaped or not. The pass therefore
lowers builtins and wave ops as two independently runnable halves. Milestone
4 needs only the builtin half to run its first shader, and `feme-run
--reference` runs the builtin half over single invocations while rejecting
wave ops outright (see "CFG restructurization test suite"). Milestone 8 adds
the wave op half; see the Status section's milestone 8 deviation note for
which rows of the table above it implements and which it leaves for later
(`WaveReadLaneFirst` has no dedicated raised intrinsic to lower at all, and
`QuadOp`'s row is raised but not lowered -- quad/derivative support is an
explicit v1 non-goal).

No lowering may create poison merely because `M` is all-zero: Phase 3 does
not initially skip all-off regions, so such operations can be evaluated even
though no source lane observes their result. Where a source specification
leaves a read from an inactive or out-of-range lane undefined, FeMe chooses
zero for deterministic reference execution. Ballots always use the source
ABI's full result shape (`i64` or `<4 x i32>`), zeroing words and high bits
beyond `W`.

**A wide wave's varying-index `readlane` gathers through memory, not through
the vector.** The natural expression of "output lane `L` reads source lane
`I[L]`" is a `<W x T>` `extractelement` at a dynamic index, and that is what
this row lowers to for a narrow wave. It does not scale: `SelectionDAG` can
only lower a dynamically indexed vector extract by spilling the whole
already-type-legalized vector -- `W`/native-width registers wide -- to the
stack and reloading one element, and it does so once per output lane,
re-spilling the identical vector `W` times. The cost is quadratic in `W`, and
at this target's `MaxWaveSize` of 128 it turns one `wave.readlane` into
roughly ten thousand machine instructions in a single scheduling region,
which the backend's list scheduler then handles superlinearly on top (roadmap
milestone L89b measured a real CTS case at ~296 seconds of pipeline creation
because of this). At or above `ReadLaneMemoryGatherMinWaveSize` the same
gather is therefore built through three entry-block scratch arrays -- mask,
source and destination -- storing each wide vector once and giving every lane
a real `getelementptr`/`load` at its own index, which is `O(W)` machine
instructions rather than `O(W^2)`. An `i1` (the mask, or an `i1`-typed
operand) is widened to a byte per lane, because `<W x i1>`'s in-memory form is
bit-packed and so has no byte-addressable per-lane element; and each source
index is masked to `W - 1`, because an out-of-range `extractelement` merely
yields `poison` (already permitted by the zero-for-undefined rule above)
whereas an out-of-range load would be a genuine out-of-bounds access. Below
the threshold a `<W x T>` value occupies one or two registers, the spill is
correspondingly cheap, and the scratch traffic would be pure overhead, so the
straight-line vector form is kept.

## Phase 6: Group Execution and Barriers (`feme::cpu::EntryWrapperPass`)

The SIMD-ized function computes one wave. Something has to run all the waves
of a group, provide the ids they ask for, and honour barriers. This pass
produces a **wrapper function** with the fixed ABI below, containing:

```c
for (w = 0; w < WavesPerGroup; ++w)      // the "wave loop"
  wave_body(group_id, w, entry_mask(w), heaps, root_constants,
            root_constant_size, groupshared);
```

**Barriers.** `GroupMemoryBarrierWithGroupSync` (DXIL `Barrier`, SPIR-V
`OpControlBarrier`) requires every invocation in the group to arrive before
any proceeds — but the wave loop runs waves one at a time to completion. The
standard fix (POCL, Intel's CPU OpenCL) is **barrier splitting**: cut the
kernel at each barrier into regions, and wrap *each region* in its own wave
loop:

```c
for (w = ...) region0(w);   // up to the barrier
for (w = ...) region1(w);   // after it
```

Values live across a barrier must be spilled to a per-wave array indexed by
`w` (a "context" allocation), since they no longer live in registers across
the split. Barriers inside divergent control flow are undefined behaviour in
both source models, so only barriers in *uniform* control flow need
handling. A barrier inside a uniform loop keeps the loop iteration outside
the region and wave loops:

```c
for (iteration = ...) {
  for (w = ...) region_before_barrier(iteration, w);
  for (w = ...) region_after_barrier(iteration, w);
}
```

Fissioning the whole loop into one all-iterations "before" loop and one
all-iterations "after" loop is not equivalent.

When a workgroup fits entirely in one SIMD wave, there is no second wave
to synchronize. For otherwise unsupported non-linear barrier shapes, the
wrapper retains the wave body's CFG and SSA values and emits in-place
acquire-release fences instead of splitting it. Group memory retains
`singlethread` scope; device/all memory retains system scope. This includes
partial waves: inactive SIMD lanes are not workgroup invocations. Existing
supported splitting paths remain unchanged.

Nonlinear multi-wave bodies that do not match the specialized splitting
shapes use **barrier continuations**. Each wave has a context holding a resume
point, cross-block SSA values, and fixed-size entry-block private allocations.
The wrapper runs every wave until its next barrier or return, then starts
another round only if a wave yielded. Resume dispatch skips initialization
already performed in earlier rounds; completed waves remain completed.
PHIs and cross-block registers are demoted using LLVM's reg2mem utilities
before adding resume edges, preserving simultaneous recurrences. Private
storage and every context-array element retain their required alignment;
their lifetimes extend across re-entry rather than ending at a yield.
Each yield retains the source barrier's acquire-release fence and scope,
and the group-wide round boundary fences at the strongest required scope.
Function memory/synchronization attributes account for the new context
accesses and fences, and even a non-returning shader's continuation can yield.

This fallback preserves the original wave-body control flow, including
nested loops and branch merges, instead of trying to clone resource-dependent
decisions into a scalar wrapper. It still assumes source-valid workgroup
barrier convergence; it does not legalize divergent source barriers or
provide concurrent progress for a barrier-free cross-wave spin wait.
Dynamic or non-entry private allocations are diagnosed rather than
recreated on resume. Existing specialized branch-arm spilling restrictions,
the separate hull-stage multiphase barrier work, and device-loss/watchdog
policy remain outstanding.

Barrier raising preserves execution scope, memory scope, affected memory
classes and ordering rather than collapsing every source operation into one
generic barrier. V1 supports workgroup execution barriers, workgroup and
device memory scopes, and the acquire/release/acquire-release semantics
needed by DXIL barriers and SPIR-V `OpControlBarrier`. Region splitting
implements workgroup execution convergence; the wrapper emits the
corresponding LLVM fences for memory ordering. Device memory scope does not
turn a workgroup barrier into synchronization between groups. Unsupported
execution scopes or memory semantics are diagnosed before wrapper creation.

**Alternative considered:** fibers/coroutines — give each wave a stack and
switch at barriers (SwiftShader does a variant of this). It handles
arbitrary barrier placement and avoids liveness spilling, but costs a
context switch per barrier per wave and drags in a coroutine/stack-switching
runtime. Barrier splitting is more code in the compiler and less at run
time, which is the right trade for FeMe. LLVM coroutines are a plausible
implementation of the fiber approach if splitting proves insufficient.

**Groupshared memory** (`addrspace(3)` in raised IR) becomes a buffer
allocated per group by the wrapper (or supplied by the caller through the
dispatch arguments if it is too large for the stack), with the address space
cast away. It is shared by all waves of the group, which is exactly right —
the wave loop is sequential, so no synchronization is needed beyond the
barrier semantics above. A SPIR-V `Workgroup`-storage-class global (a GLSL
`shared`/HLSL `groupshared` variable declared directly in SPIR-V, rather
than raised from DXIL) is imported into the identical `addrspace(3)`
convention by `feme::spirv::WorkgroupGlobalVariablePattern`
(SPIRVToLLVMPatterns.cpp), so this section's own layout/allocation
machinery needs no SPIR-V-specific case of its own (roadmap milestone E13).
`VK_KHR_zero_initialize_workgroup_memory`'s own zero-initializer -- a SPIR-V
`OpConstantNull` Initializer, only ever legal for this storage class --
becomes the imported global's own `#llvm.zero` initializer; the wrapper
`memset`s the whole flat groupshared buffer to zero, once per group, right
after allocating/loading it whenever any groupshared global in the module
requested one (`GroupSharedLayout::NeedsZeroInit`), rather than tracking
each flagged global's own byte range individually.

**Group loops.** Whether the wrapper iterates groups too, or the host does,
is an ABI decision: this design puts *one group* per wrapper call and lets
the host parallelize across groups (see JIT flow below), because that's the
level where a thread pool wants to hand out work.

**Cross-reference: hull-stage (tessellation-control) barriers.** This
phase's region-splitting/`barrier_spill`-context machinery is the design
this file's own compute-shader wrapper uses, and it is *also* the
documented-but-not-yet-built right answer for a barrier inside a hull
control-point phase (`feme::cpu::HullWrapperPass`, `HullWrapper.cpp`'s own
file comment) -- `barrier.{in_if,in_switch,in_loop}` in the Vulkan CTS
corpus (roadmap `ENV5(c)(7)(b)`) all need a barrier guarding a genuinely
per-control-point continuation, which `CanonicalizeStage.cpp`'s current
`splitTessellationControlEntry` (a single non-batched, lane-0-only
patch-constant phase split) cannot express correctly. `HullWrapperPass`'s
batch-over-output-control-points ABI (`FemePatchArgs`) already structurally
mirrors this phase's batch-of-waves abstraction, so the fix is generalizing
`buildWaveLoop`/`matchBarrierFreeRegion`/the spill-context bookkeeping above
to be ABI-parameterized rather than compute-specific -- not a new design,
just a currently-undone generalization (estimated ~1000 lines of machinery
to adapt; see roadmap `ENV5(c)(7)(b)` for the fuller breakdown).

## Resource Model

**The CPU execution model is dynamic-resource-only, but the CPU target also
accepts traditional bound resources by normalizing them into dynamic
resources.** After normalization every shader addresses resources through a
descriptor heap:

- **DXIL**: Shader Model 6.6+ dynamic resource indexing —
  `ResourceDescriptorHeap[i]` / `SamplerDescriptorHeap[i]`, which is
  `dx.op.createHandleFromHeap` in DXIL and `llvm.dx.resource.handlefromheap`
  after raising. That intrinsic does not exist in LLVM yet — in-tree DirectX
  has the `createHandleFromHeap` op class but only
  `llvm.dx.resource.handlefrombinding` and `handlefromimplicitbinding` on
  the raised side — so defining it, and its `llvm.spv.*` counterpart, is
  part of the raised-IR prerequisite above rather than something the CPU
  passes can assume.
- **SPIR-V**: the `SPV_EXT_descriptor_heap` extension (the SPIR-V half of
  `VK_EXT_descriptor_heap`), which expresses the same thing: an
  application-managed heap of descriptors indexed by the shader.
- **Traditional bindings**: DXIL
  `llvm.dx.resource.handlefrombinding`/`handlefromimplicitbinding` and SPIR-V
  descriptor set/binding resources are assigned fixed ranges in the same
  resource or sampler heap, then rewritten to the corresponding
  `handlefromheap` operation before resource lowering.

The normalization is intentionally outside the execution pipeline. Neither
`feme::cpu::ResourceLoweringPass`, the SIMDizer, the runtime resource helpers,
nor the kernel ABI gains a bound-resource case: each sees only a heap index.
The designated root-constant binding is recognized first and keeps the
special lowering described below; every other supported bound resource goes
through heap emulation.

### Bound-resource normalization

`feme::cpu::BoundResourceNormalizationPass`
(`feme-cpu-normalize-bound-resources`) runs immediately before
`feme::cpu::ResourceLoweringPass`. It performs the following independently
for the resource, image and sampler heaps:

1. Collect each finite bound range used by the selected entry point and its
   retained call graph. A range is identified by source model, register
   space/descriptor set, base register/binding, resource class, and array
   length. Duplicate uses of the same range share one assignment; conflicting
   declarations of the same binding are diagnosed.
2. Sort ranges by that identity and assign them contiguous slots in a reserved
   heap prefix. Array element `j` of a range assigned base `B` maps to `B + j`.
   This ordering is deterministic but is not itself an ABI: the published
   `ResourceInfo` map is the contract a host consumes.
3. Rewrite each bound handle into a range-checked
   `handlefromheap(B + dynamic_array_index)`. A scalar binding has a zero
   array index. An index outside the declared range, or an overflow while
   forming the physical index, selects `UINT32_MAX` as an out-of-heap
   sentinel; the ordinary heap bounds check then returns zero or drops the
   write. This per-range check is required so an invalid index cannot alias
   the next bound range.
4. Add the reserved-prefix size to every *native* dynamic heap index in the
   shader, with overflow likewise selecting the out-of-heap sentinel. This
   makes a shader that mixes traditional and bindless resources unambiguous:
   logical dynamic slot 0 still names the caller's slot 0 after the runtime
   prepends the emulated bindings.

Only finite ranges receive compile-time slots. By default, an unbounded
traditional range is diagnosed with guidance to use native dynamic resources.
Compute modules opting into `feme.cpu.unbounded_bindings = 1` instead resolve
zero/UINT32_MAX ranges through the dispatch's physical range table. Their
metadata HeapBase is the reflection index, not a physical slot. Resource kinds
that `ResourceLoweringPass` does not yet canonicalize remain unsupported regardless of whether their source
handle was bound or dynamic; normalization changes addressing, not the set of
implemented resource operations.

DXIL normalization now covers `dx.Texture`, `dx.MSTexture` and `dx.Sampler`
alongside buffers. SRV/UAV image namespaces remain separate, while samplers
occupy their own class with an unspecified namespace. Prefix accumulation and
native dynamic-index rebasing are class-specific. Non-opt-in zero/UINT32_MAX
ranges, overflowing finite register extents, conflicting declarations and
overflowing class-specific prefixes remain unnormalized for admission to reject. An
overflowing image prefix does not consume buffer or sampler slots. The
normalizer changes addressing, not which texture operations are executable.

`feme::cpu::BoundResourceNormalizationPass` itself implements this shape for
DXIL only (SPIR-V has no raised bindless-heap counterpart to rewrite
`handlefrombinding` into -- see the SPIR-V bullet above). SPIR-V gets the
same shape from a separate pass instead: `feme::cpu::SPIRVResourceLoweringPass`
(roadmap steps R10, R26) normalizes and lowers a bound `spirv.VulkanBuffer`
handle in one step rather than two, using SPIR-V's (descriptor set, binding)
pair in the same role as DXIL's (register space, register) and its own
range-size/array-index operands for steps 1–3 above; it has no bindless-heap
step 4 of its own to perform, since there is no SPIR-V shader mixing
traditional and bindless resources to make unambiguous. Roadmap R30 extended
it to bound 2D sampled images and samplers as well: those are assigned slots
in the *image* and *sampler* heaps, which step 2 numbers independently of
the resource heap and of each other, so `ResourceInfo` reports one
`BoundResourceClass` per range alongside its heap base (see "Heap usage
discovery") and a host materializes each heap from the ranges of its own
class. See that pass's header comment for its exact scope.

Before graphics-stage canonicalization, `feme::graphics::
UnrollConstantTripCountStageLoopsPass` fully unrolls vertex/fragment loops
with proven exact constant trip counts up to 64. When early exits prevent
an exact count, a ScalarEvolution-proven constant maximum up to eight
instead receives `llvm.loop.unroll.enable`: the existing full unroller
retains the conditional exits while removing the bounded backedge.
Only add these upper-bound requests when every loop in the entry has a
proven bound and the product of bounds along each nesting path is at most
eight. This includes exact bounds when assessing growth, without changing
the prior exact-count-only unrolling policy. Individually small nested
bounds multiply code growth. Partially unrolling around a surviving
loop can expose new shared regions unsupported by later mask lowering;
such entries retain the prior exact-count-only policy.
Unknown/larger bounds are not forced, and other stages are unchanged.
This keeps small early-exit loops out of later structurization and mask
lowering without relaxing their ownership or general loop-exit checks.

`feme::cpu::SPIRVUnmergeResourceLoadsPass`
(`feme-cpu-spirv-unmerge-resource-loads`, roadmap L174) runs immediately
before `PreparePass` (specifically, before `PreparePass`'s own
`LowerSwitchPass`, which would otherwise rebuild a `switch`'s single flat
merge block into a nested tree of icmp-chain diamonds before this pass
ever sees it -- see this pass's own header comment for why running order
matters). It exists because `SPIRVResourceLoweringPass`'s own matchers
require a `llvm.spv.resource.getpointer` call's result to be used
directly by a `load`/`store` in the `getpointer` call's own block, never
indirected through a `PHINode` -- a requirement an otherwise-ordinary
upstream `InstCombinePass` run (`feme::graphics::
UnrollConstantTripCountStageLoopsPass`, a graphics-stage-only pass that
runs before this pipeline is ever invoked) can silently violate by
folding a `load` of a `PHINode` of per-branch `getpointer` results into a
`PHINode` of the *pointers* instead, with one shared `load` at the merge
point (`InstCombinePHI.cpp`'s `foldPHIArgLoadIntoPHI`). This pass detects
exactly that shape and undoes it, restoring the "flat access" invariant
`SPIRVResourceLoweringPass` depends on before it ever runs. A no-op for
any module that never had this shape to begin with, in particular every
`compute`-stage module (nothing upstream of this pipeline ever runs
`InstCombinePass` over one).

This pass rewrites the shape whether the `load` reading through the
pointer `PHINode` lives in that `PHINode`'s own parent block, or has been
sunk into a later, conditionally reached block by an earlier pass (which
happens whenever additional divergent control flow sits downstream of
the merge and only uses the loaded value along one path — the shape
roadmap L175 found in the `vertex_fragment` combined-stage
binding_model.shader_access tests, where the fragment stage's own extra
`if (quadrant_id < 2) ...` diamond after the switch's merge causes
exactly this). Rewriting a sunk `load` is only sound when its block is
reachable from the merge block via a single, unbranched chain of blocks
(each having exactly one predecessor) — this proves the merge block
dominates it — and no instruction along that one path could write to the
resource/image heap a resource pointer addresses, so the new
value-`PHINode` this pass builds at the merge block (in the old
pointer-`phi`'s own position) already dominates the sunk `load`'s site and
can simply replace it directly, without needing to rebuild any further
merge along the way (roadmap L176). That write-safety check does *not*
use plain `Instruction::mayWriteToMemory()` verbatim: a `feme.stage.*`
call (e.g. `feme.stage.input.load`, `feme::isStageOpCall`) carries no LLVM
`memory(...)` attribute yet at the point in the pipeline this pass runs,
so a blanket `mayWriteToMemory()` check treats every one of them as an
unknown, possibly-heap-writing call — but a `feme.stage.*` call is, by
construction (see "Canonical stage operations" above), scoped entirely to
a shader's own per-invocation signature/state, group-shared/task-payload
memory, or execution-mask bookkeeping, never the resource/image heap a
resource pointer addresses. The pass therefore recognizes any
`feme::isStageOpCall` as never disqualifying a chain, falling back to
`mayWriteToMemory()` for everything else. This distinction is what
`vertex_fragment.single_descriptor.2d`'s real-world shape needed: its
fragment-stage module computes the very branch condition leading to the
sunk `load` with a `feme.stage.input.load` call sitting directly between
the merge phi and the block's terminator, which an earlier revision of
this write-safety check (correctly, but overly conservatively) treated as
disqualifying, leaving that case — and the whole `vertex_fragment.*`
`binding_model.shader_access` cluster alongside it — failing
`vkCreateGraphicsPipelines` even though the chain-rewrite logic itself
was already correct. A `load` reachable only via more than one
control-flow path (a second, independent join point downstream of the
first) is left untouched — this pass has no way to re-merge a value at
that second join point too; an earlier revision of this pass naively
reused the `PHINode`'s incoming-block list at any sunk load's site
regardless of reachability shape, producing a `PHINode` whose incoming
blocks no longer matched its own parent's real CFG predecessors — invalid
IR that silently mis-rendered on real hardware rather than failing
loudly (see roadmap L175's own discovery of this).

This arrangement preserves the useful properties of the dynamic-only
execution model:

- The kernel ABI becomes completely shader-independent. There is no slot
  assignment in the ABI and no pointer argument per binding; one dispatch
  path works for every shader.
- Dynamically indexed resources — the case
  `feme::amdgpu::ResourceLoweringPass` explicitly gives up on — are the
  canonical case here, so nothing downstream needs a special bound-resource
  path.
- Both source models converge on the same shape, so the pass is one rewrite
  rather than separate execution implementations per binding model.
- Rebinding changes only the descriptors materialized for a dispatch; no
  shader recompilation is required while the binding layout is unchanged.

### Descriptor heaps

```c
typedef struct {
  int32_t (*Validate)(void *Context, uint64_t Offset, uint64_t Size,
                      uint32_t Flags);
  void (*RecordFailure)(void *Context, int32_t Result);
  void *Context;
} FemeResourceAccessGuard;

/// One descriptor. Layout is part of the CPU target ABI; see
/// feme/include/feme/Target/CPU/RuntimeABI.h.
typedef struct {
  void    *Data;        // base pointer to the resource's storage
  uint64_t SizeInBytes; // for bounds checking
  uint32_t Stride;      // element stride (structured/typed buffers)
  uint32_t Format;      // feme::cpu::ResourceFormat, for typed buffers
  uint32_t Kind;        // typed / structured / raw / cbuffer / none
  uint32_t Flags;       // UAV vs SRV, ROV, counter present, trusted, ...
  void    *Counter;     // append/consume/counter UAV, else null
  uint32_t Swizzle;     // typed-load component mapping, zero is identity
  const FemeResourceAccessGuard *AccessGuard; // optional executed-access guard
} FemeDescriptor;
```

Artifact ABI17 appends the same default-null `AccessGuard` pointer to
`FemeImageDescriptor` (image stride80 to88 bytes on ARM64). Executed texel
loads/stores/samples/atomics validate after bounds/masks; metadata, OOB/null and
border-only paths do not call the guard. Failed validation records an explicit
frontend-owned error and suppresses the denied data access. ABI17 requires
rebuilding older hosts/artifacts; default-null Vulkan descriptors preserve
existing behavior.

The opt-in `FEME_IMAGE_READ_CALLBACK` image flag selects
`FemeImageReadAccessGuard`, whose first member is the unchanged three-field
`FemeResourceAccessGuard` and whose final field is
`int32_t (*Read)(void *Context, uint64_t Offset, uint64_t Size, void *Output)`.
`AccessGuard` points to the first member. After bounds/masks and successful
validation, an active image read asks the callback for exactly one packed
texel, then uses ordinary format unpacking and swizzles. Callback failures use
the same explicit `RecordFailure` path; they cannot become successful dispatches.
Metadata, OOB/null, inactive and border-only paths do not call `Read`. Writes
are not redirected. Without the flag, neither descriptor nor guard layout
changes, and reads use their original direct-storage path.

Native guarded BC images use logical packed layouts without allocating a
decoded image or per-image block cache. Each executed texel validates its
original compressed block, decodes into a fixed 128-byte stack block and
copies the requested packed texel into runtime scratch (at most 16 bytes).
This preserves existing BC precision and format behavior while avoiding an
image-sized late execution allocation. Scratch remains in the executing call
frame rather than a new heap allocation; existing queue-stack admission is
unchanged. Dispatch descriptor/context arrays, other execution workspace and
remaining worker infrastructure still need their own admission. No
pending/inactive source is decoded. Unguarded compiler clients retain eager
decoding. This opt-in adds no fields to the existing descriptor or ordinary
guard ABI. Repeated reads may decode the same block again: bounded storage
takes priority over persistent cache reuse, without changing worker policy.

The executable receives two physical heaps — the resource heap and the
sampler heap — as flat arrays of `FemeDescriptor` with explicit counts. The
sampler heap is part of the ABI from the start even though sampling is a
non-goal, so that adding it later does not change the ABI. A descriptor the
host has not written is zero-filled (`Kind = None`, `SizeInBytes = 0`), which
the bounds-checking rules below turn into "reads zero, writes ignored" rather
than into undefined behaviour.

For a native-dynamic-only shader, the caller's heaps are already the physical
heaps and can be passed through without copying. When emulated bindings are
present, the runtime adapter materializes each physical heap as:

```
[descriptors for reserved bound ranges][caller's logical dynamic heap]
```

It fills the prefix from binding records supplied for this dispatch, leaves
an unbound slot as the zero descriptor, appends the caller's dynamic heap,
and passes only the resulting ordinary heap to `FemeDispatchArgs`. The
compiled entry point and every helper therefore remain unaware that any
descriptor originated from a traditional binding. A host using the direct
AOT entry symbol may perform the same materialization through
`libFeMeRuntimeCPU`; passing the entry point a logical, unprefixed heap is an
ABI error rather than a second interpretation of `FemeDispatchArgs`.

`PreparedDispatch::createChecked` validates all three physical heap extents,
finite prefix bounds and root-constant byte counts before allocating heaps or
copying descriptor inputs. JIT dispatch propagates these errors; the retained
low-level preparation/materialization APIs treat invalid inputs as contract
errors. Finite-only dispatches retain their existing layout and do not allocate
a runtime range table.

For a reflected `UINT32_MAX` range, host preparation now copies exactly the
matching binding's supplied descriptor count, after the finite prefix and
logical dynamic heap. Multiple variable ranges across buffers, images and
samplers have independent physical extents; finite padding and native dynamic
indices remain unchanged. Empty/missing variable bindings consume no slots.
The dispatch owns descriptor copies and a `PreparedBoundResourceRange` table
indexed by reflection order, including finite ranges whenever variable ranges
exist. Register-space and total-heap overflow and ambiguous variable bindings
are errors, not truncation or guessed sizes.

Artifact19 consumes two reserved compute argument slots for the range pointer
and count without changing the argument byte size, shared graphics resources,
or preceding offsets. Opt-in normalization emits fixed reflection-index
lookups; SIMDize resolves each lane against the table/count and actual range
extent, with checked addition and UINT32_MAX for OOB indices. Consumer chains
remain lane-aware even for uniform source indices. Null/OOB buffer/image and
default-nearest OOB sampler behavior remain the existing runtime semantics.
CompiledStage rejects malformed flags, reference/noncompute opt-ins and missing
range tables. Native bridge16 enables it for unbounded compute declarations
with explicit borrowed dense extents; bridge17 connects owned live root-heap
extents and accessed-descriptor validation. Default CPU/Vulkan admission and
advertisements remain unchanged.

Artifact20 appends optional `ValidateDescriptor(Context, Class, Index)` to
`FemeExecutionGuard`, without changing compute argument byte size or offsets.
Only cooperative compute consumes the callback. Class0/1/2 denotes the physical
buffer/image/sampler heap after bound-range resolution. SIMDize supplies the
guard argument before lowering operations; EntryWrapper reuses it for polling.
Every active in-heap operation validates before descriptor metadata or data
reads, including otherwise uniform operations and unmasked image queries.
Dormant handles, inactive lanes and OOB indices do not validate; an OOB image
also cannot trigger sampler validation. OOB samplers retain their valid runtime
default. Null optional callbacks preserve existing behavior. Validation failure
calls the required recorder and substitutes an OOB index/false operation mask,
preventing descriptor/data reads. Both validation callbacks must keep reporting
the retained first error. CompiledStage's cooperative invocation still returns
normally; its frontend must propagate the recorded failure. Default CPU/Vulkan
modules do not acquire descriptor-validation hooks. Older artifacts and hosts
embedding live execution guards must be rebuilt. Bridge17's optional native
callback receives original class-specific input indices, resolved from the
physical heap/range table and sorted input identities. It requires cooperative
execution and translates nonzero success codes to E_UNEXPECTED. Owned native
preparation retains explicit errors for dormant mixed/uninitialized slots;
accessed invalid slots fail rather than becoming accepted null descriptors.
Bridge18 additionally carries original DXIL texture kinds through native
requirements/snapshots and rejects accessed base-dimension mismatches before
native image metadata preparation. It does not change CPU runtime artifact20,
Vulkan behavior or establish arrayness/component/plane/MSAA acceptance.
Bridge19 retains native shader sampler comparison mode and validates accessed
runtime slots before dispatch uses their state. Ordinary min/max reductions
remain distinct from comparison; this does not change CPU artifact20.
Native finite tables also connect the same optional descriptor callback,
retaining errors for dormant mixed/uninitialized slots and validating actual
accesses. This does not change default CPU/Vulkan admission or direct roots.
Bridge20 additionally retains original typed buffer/image component classes
and checks live native view formats before preparing descriptors. Dormant
wrong-component slots retain explicit errors until access; unknown/typeless
formats are not defaulted to float. Raw/structured rules, artifact20 and
default CPU/Vulkan admission remain unchanged.
Native image-kind validation additionally rejects multilayer/multicube views
for nonarray/single-cube shaders while preserving legal singleton-array views
whose public arrayness is erased by the DDI. This check is native preparation,
not a change to CPU/Vulkan image descriptors or artifact20.
Bridge21 admits borrowed2DMS/2DMSArray SRVs through the existing
`SampleCount`/`SampleStride` runtime fields. Tightly interleaved samples are
included in checked row/slice/allocation geometry. Original SM6.0 resource
metadata now reconstructs MSTexture handles with the declared sample count,
reusing existing load.ms and dimension lowering. Native MSAA allocation/views
and public quality levels remain separate; artifact20 and Vulkan behavior
are unchanged.
The counter-update helper validates actual operations on non-null structured
UAVs before testing for missing counter storage. Optional frontend guards can
then report invalid counter use without rejecting dormant branches or ordinary
loads/stores. Null/OOB/inactive operations remain unpolled and unguarded callers
retain zero/no-op behavior. No runtime layout or artifact20 change is required.

Artifact ABI16 adds the optional buffer/counter access guard and changes
descriptor stride; older artifacts and embedding hosts must be rebuilt.
A null guard preserves ordinary behavior, including Vulkan. A live guard must
provide both callbacks and retain its context through the borrowed dispatch.
Validation runs only after kind/bounds/active-lane/write-permission checks,
with flag bit0 selecting counter storage. Metadata-only dimensions and
OOB/null/inactive accesses do not invoke it. Nonzero validation results call
the required failure recorder and suppress the invalid memory access.
The invoking frontend must propagate the recorded error: the native WARP
bridge returns the first failure after the group and stops later groups.
Rejected accesses must not become successful zero-result dispatches.

### Lowering (`feme::cpu::ResourceLoweringPass`, `feme-cpu-lower-resources`)

DXIL raw/structured stores now raise contiguous masks 3/7/15 into packed
two/three/four-component i32/FP32 values for the existing vector helpers.
Scalar mask-1 behavior is unchanged; sparse/dynamic/oversized masks,
packed non-32-bit types and mixed active fields remain unraised. Raw
addresses zero-extend to i64; structured indices multiply by the preserved
stride before adding the intra-element byte offset. The packed operation
retains full-width bounds: partly out-of-bounds writes commit no words,
and three-component helpers write 12 bytes, not padded 16-byte vectors.
Native SDK DXC SM6.6 heap and SM6.0 bound compute tests pass normal waves
4/8, reference and ARM64 AOT-object execution with exact bits, divergent
masks, five lanes, per-width/per-record guards and two checked repeats.
Legacy AOT uses an explicit physical heap; object binding-prefix
reflection/materialization is not added. Runtime/SPIR-V implementation,
status handling, artifact ABI 8 and argument layouts are unchanged.

Packed loads also raise to the existing i32/FP32 vector helpers. Modern
opcode 139 uses contiguous masks 1/3/7/15 and retains the explicit width
for partial result uses; legacy opcode 68 requires a complete leading
run of component extracts to infer width. Scalar types remain supported.
Invalid masks, sparse/isolated-later legacy uses, packed non-32-bit/mixed
types, insufficient return fields, status/aggregate uses and unused calls
stay unraised. Portable tests cover all FP32 widths, result rewriting and
idempotence. Native SM6.6/SM6.0 tests verify `Load2`/`Load3`/`Load4`,
structured uint4/float3 fields, exact bits, divergent uses and every word
of a guarded 784-byte output twice in normal waves 4/8, reference and
ARM64 AOT modes. Last-valid vectors succeed; partial/large-address vectors
read all zero. A separate tail descriptor avoids coalescing differently
sized legacy source loads at one address; general legacy partial/
coalesced-width semantics are not established. Runtime/SPIR-V code and
ABI 8 remain unchanged.

Native FP32 structured-buffer coverage now includes float2/float3/float4
loads and stores at offset 4 with strides 12/16/20 in both SM6.6 heap and
SM6.0 bound shaders across the same CPU modes. Negative zero, signed
subnormals/infinities/quiet-NaN payloads and adjacent values near one
preserve exact bits in copies without arithmetic. Four complete input
records precede a fifth missing its last component: partial/invalid-index
vectors read all zero, and partial/invalid writes leave inputs unchanged.
Five lanes, divergent copies, fifteen output records per width, every word
of 732 output bytes and record/trailing guards pass twice, including
12-byte float3 stores. This is native copy/bounds evidence, not a runtime
change, general FP32 arithmetic conformance or broader legacy admission.

Native raw/structured i32 resource atomics also exercise opcode 78
add/and/or/xor, signed/unsigned min/max and exchange, and opcode 79
successful/failed compare-exchange. Existing getpointer plus monotonic
atomicrmw/cmpxchg lower through the CPU atomic helpers, preserving stride
12 and field sub-offsets 4/8. Native SM6.6 heap and SM6.0 bound shaders
run in normal waves 4/8, reference and ARM64 AOT modes. Five lanes own
independently initialized state on every repeat; exact old values, high
bits, UINT_MAX + 1 wraparound, divergent increments, invalid-address
zero/no-op behavior and all state/output guards pass twice. This is
native i32 buffer evidence, not new runtime code, contention/memory-order/
barrier conformance, typed/image/int64 breadth or ABI changes.

Native R32_SINT/R32_UINT typed-buffer atomics additionally check all nine
binary operations across the two formats, compare-exchange success/failure,
exact old values, high bits, UINT_MAX + 1 wraparound, divergent increments
and element-index zero/no-op bounds across the same CPU modes. Modern
scalar and legacy atomic-only four-component fallback handles retain
signedness; existing typed helpers use R32 descriptor formats. Atomic
exchange initializes each lane's elements on each repeat; all guarded
28-byte state/464-byte output words pass twice. This atomic fixture does
not change legacy width inference, runtime code, contention/order/barrier
policy, other-format/image/int64 atomic breadth or ABI.

Full-mask typed-store raising now closes that probe's scalar-store gap.
Opcode 69 mask-15 i32/FP32 payloads through one/two/three-component
handles remain four-channel vector stores; handle width/signedness are
preserved. Scalar helpers would fill other channels 0/0/1, losing native
payload on wide descriptors, so existing v4 helpers receive all four
values and use the bound format's texel size. Active types are checked
before mutation; invalid/nonmatching partial masks, mixed types and
non-32-bit promotion stay unraised. Portable raising/CPU and forward/
raise tests preserve width/order, element indices and idempotence.
Native SM6.6/SM6.0 scalar SINT/UINT/FP32 stores pass R32/RGBA32 cases
across the same CPU modes, checking every broadcast channel, exact bits,
divergent stores, invalid indices, texel guards and two repeats.
Runtime/SPIR-V code, loads/status, atomics and ABI remain unchanged;
general masked/other-format/non-32-bit typed closure is not added.

Native four-component typed-load coverage additionally executes SDK DXC
SM6.6 heap and SM6.0 bound SINT/UINT/FP32 SRV/UAV shaders on nine R32/
RGB32/RGBA32 formats across the same CPU modes. Existing opcode-68/vector
helpers preserve exact bits and physical element stride. Valid R32 loads
return zero G/B and numeric alpha one; valid RGB32 loads use 12-byte texels
and numeric alpha one. Incomplete RGB32/RGBA32 texels and upper/negative-
bit-pattern indices return all zero, including alpha. Distinct SRV/UAV inputs at
identical logical registers prove namespace separation. Legacy AOT takes
physical heaps in space/register/namespace order, interleaving the views.
Valid-end accesses, divergent use, every input/output word, guards and two
repeats pass. This is CPU bounds-policy evidence, not D3D12 view construction
or general typed closure; admission, status, runtime/SPIR-V code and ABI
remain unchanged.

Native scalar/vector-two typed-load coverage now exercises SDK DXC
SM6.6/SM6.0 SINT/UINT/FP32 SRV/UAV shaders on matched R32/RG32
formats and wider RGB32 descriptors at both widths across the same CPU
modes. Modern properties and legacy uses recover narrow handles; existing
scalar/vector-two helpers retain exact bits and physical element stride.
RGB32 remains a 12-byte texel. Incomplete RG32/RGB32 elements return zero;
missing RGB32 Z invalidates the whole texel even when R/G fit. Upper/
negative indices return zero at both widths.
Distinct inputs prove namespace separation; AOT uses space/register/
namespace-ordered physical heaps. Valid-end accesses, divergent copies,
every input/output word, guards and two repeats pass. This adds narrow
native CPU bounds evidence, not D3D12 view construction or general typed
closure; admission, status, runtime/SPIR-V code and ABI remain unchanged.

Typed-buffer opcode-72 field-zero queries now raise to
`llvm.dx.resource.getdimensions.x` and lower to the existing
`feme.cpu.resource.getdimensions.typed.i32` helper. This call has no
element-index operand: it counts complete physical texels from descriptor
byte size/format, without reading texel data. Inactive/unbound/invalid
descriptors still return zero. Only unused/zero mip operands and field-zero
extracts are raised; mixed fields, aggregate uses and meaningful mips
remain outside this path. Queries and loads
through the same typed handle lower together without changing the ABI.
Non-uniform typed and raw dimension queries now participate in canonical
resource-call recognition, linearization and per-lane scalarization. Typed
queries omit the offset; raw queries retain both stride and array-prefix
operands, including a divergent prefix. Each lane combines the query's mask
with the entry mask, including constant-false masks. Descriptor/runtime ABI
and uniform-query behavior are unchanged.
Native SDK DXC SM6.6/SM6.0 SINT/UINT/FP32 SRV/UAV queries pass RGB32
and mixed R32/RG32/RGBA32 layouts in normal waves 4/8, reference and
ARM64 AOT. Partial/too-short views, namespaces, divergence, guards and
repeats pass. Runtime/SPIR-V code, ABI 8 and argument layouts remain;
no stores, format advertisements or owned-device closure are added.

Byte-address field-zero queries now also raise to the scalar dimension
intrinsic and lower to `feme.cpu.resource.getdimensions.raw.i32` with
literal stride one and prefix zero. This returns declared bytes, not
DWORDs or structured elements. Only canonical i8 raw handles are admitted
by this byte-address path; buffer xy queries remain unsupported.
The existing helper reads metadata, not data: an odd 17-byte
range returns 17, while inactive/unbound/invalid descriptors return zero.
Prefix/stride helper behavior and SPIR-V array-length controls remain
unchanged. Native SDK DXC SM6.6/SM6.0 SRV/UAV queries pass namespace
separation, divergence, output query/store coexistence, guards and repeats
in waves 4/8, reference and ARM64 AOT. No runtime/SPIR-V code, ABI 8,
argument layout, advertisement or descriptor-materialization changes.

Structured field-zero queries now raise to the scalar dimension intrinsic
and lower through the same raw metadata helper with the handle's declared
structure size as stride and prefix zero. Counts are complete elements,
not bytes/DWORDs or descriptor `Stride` values. Queries and ordinary
accesses share the existing handle-stride calculation. Zero-size, scalable
or greater-than-32-bit structure sizes are left unsupported by buffer
dimension lowering. Native DXC supplies the HLSL stride output as a constant;
it is preserved, not reinterpreted as a second DXIL dimension field.
SDK DXC SM6.6/SM6.0 SRV/UAV queries pass 12/20-byte stride cases,
partial/too-short views, namespaces, divergence, guards and repeats in
waves 4/8, reference and ARM64 AOT. Runtime metadata tests use an
unreadable pointer and deliberately different descriptor stride to verify
the helper uses the declared stride operand without reading data.
Buffer xy/aggregate fields and meaningful mips remain unsupported.
Runtime/SPIR-V code, ABI 8, argument layouts and advertisements remain
unchanged; no owned-device closure is established.

Heap-backed plain 2D texture `getdimensions.x/xy` now lowers to
`feme.cpu.image.getdimensions.2d.v2i32` in any stage. The scalar form
extracts width; height-only and paired queries retain the pair intrinsic's
component selection. Scalar/vector FP32/i32 declarations up to four
components, sampled or writable, share an admission/lowering predicate.
No sampler, derivatives or texel data are needed. Queries and loads through
the same handle lower together, unused handles are removed and repeated
lowering is idempotent. Non-heap and non-32-bit
declarations remain unsupported with explicit normal/reference/AOT
admission diagnostics. Base scalar/pair intrinsics carry no mip; sampled
1D-array/plain 2D explicit mips/counts use the separate paths below. Other texture
shapes use the separate paths below; aggregate uses remain unraised.
Native SDK DXC SM6.6 passes normal waves 4/8, reference and ARM64 AOT:
5x3 with three mips reports the base extent, a UINT UAV reports width 3
and a SINT SRV reports height 4. Divergent unbound indices return zeros;
query/load coexistence, sentinels, all words, guards and two repeats pass.
A runtime unit verifies sampled/storage metadata-only queries using an
unreadable pointer, plus inactive/unbound/out-of-range zeros without
touching invalid heaps. Runtime/SPIR-V code, buffer dimensions, load/
store/status/atomic policy, ABI 8, argument layouts and advertisements
remain unchanged. No bound/static images or owned-device closure is added.

Heap-backed 1D/array texture dimensions now share that admission/lowering
predicate for scalar/vector FP32/i32 SRV/UAV declarations up to four
components. Plain 1D accepts scalar width only; array 1D accepts scalar
width or a width/layer-count pair. Existing `getdimensions.lod.1d.i32`/
`getdimensions.lod.1darray.v2i32` helpers receive literal mip zero; the
array scalar form extracts width from the pair. No sampler or derivatives
are needed. Query/load coexistence, fragment layer-derived coordinates,
handle cleanup and idempotence have portable tests; plain 1D pair
queries reject explicitly in normal/reference/AOT admission.
Native SDK DXC SM6.6 passes waves 4/8, reference and ARM64 AOT:
three-mip plain/array SRVs report base widths 5/7, a plain UAV reports
width 3 and an array UAV reports width 2/layers 3 versus SRV layers 2.
Divergent/unbound indices, exact integer query/load results, sentinels,
all words, guards and two repeats pass. Two runtime units use unreadable
data pointers to check sampled/storage metadata, inactive/unbound/zero-
mip/invalid-index zeros and fixed layers while helper LOD shrinks width.
The helper LOD tests preserve shared SPIR-V behavior; base native queries
pass zero. Sampled 1D-array explicit queries use the path described below.
Raising, runtime/SPIR-V code, existing load/store/status/atomic policy,
ABI 8, layouts and advertisements remain unchanged. Other shapes/fields,
bound/static images and owned-device execution remain open.

Sampled plain 2D explicit dimensions now use the existing
`getdimensions.levels.xy` intrinsic for width, height and total mip count.
Raising preserves a live i32 mip and maps DXIL field 3 to vector element 2;
LLVM forward lowering now provides the symmetric mapping. Unused native
mips in count queries become zero. CPU admission/lowering share the
existing dimension predicate, restricting this form to heap-backed sampled
plain 2D FP32/i32 declarations with a defined i32 mip, in any stage.
Width/height use `getdimensions.lod.2d.v2i32` with the live mip; total
count uses `querylevels.i32` and does not shrink with mip. No sampler,
derivatives, runtime helper or ABI change is needed. Native SDK DXC
SM6.6 passes waves 4/8, reference and ARM64 AOT, distinguishing
7x3/3x1/1x1 and 5x2/2x1/1x1 extents, fixed counts, divergent/unbound
indices and query-derived exact SINT loads. The prior extent-only native
variant now executes rather than rejecting when count is unused.
Portable forward/reverse, idempotence, fragment count-only and rejection
controls pass. Canonical writable/unsupported-shape/undefined-mip forms reject;
depth/aggregate uses stay unraised. Runtime units verify metadata-only
extents and total counts using unreadable pointers, inactive size queries,
unbound/zero-mip descriptors and invalid heaps/indices. Shared helper mip
clamping remains unchanged; only valid-mip native results are measured,
not D3D out-of-range-mip behavior. Runtime/SPIR-V code, existing load/
store/status/atomic policy, ABI 8, layouts and advertisements remain
unchanged. Bound/static images and owned-device closure remain open.

Sampled 1D-array explicit queries now use the same three-component
intrinsic and shared eligibility predicate for heap-backed FP32/i32
declarations with defined i32 mips. CPU lowering selects
`getdimensions.lod.1darray.v2i32` for width/layers and `querylevels.i32`
for total mip count. Layer count does not shrink with mip. No sampler or
derivatives are needed, including fragment queries. Native SDK DXC
SM6.6 passes waves 4/8, reference and ARM64 AOT for widths 7/3/1,
two layers/three mips and widths 5/2, three layers/two mips. Exact
query-derived SINT loads, divergent/unbound indices, skipped stores,
every word, guards and two repeats pass. Count-unused queries also execute.
The existing array metadata unit now checks mip one as well as zero/two.
Writable explicit queries remain unsupported.
Only valid-mip native results are measured; shared helper clamping,
runtime/SPIR-V code, ABI 8, layouts and owned-device boundaries are unchanged.

Sampled plain 1D explicit queries now use `getdimensions.levels.x`,
returning width/total mip count as two i32 elements. LLVM forward
lowering and FeMe raising map DXIL fields 0/3 to elements 0/1, retaining
the live mip; an unused native mip in a count query becomes zero.
The shared admission/lowering predicate requires a heap-backed sampled
FP32/i32 1D declaration and defined i32 mip. CPU lowering uses
`getdimensions.lod.1d.i32` plus `querylevels.i32` without samplers or
derivatives in any stage. Native SM6.6 covers widths 7/3/1 with three
mips and widths 5/2 with two mips, exact query-derived SINT loads,
divergent/unbound indices, skipped stores, every word, guards and repeats
in waves 4/8, reference and ARM64 AOT. Count-unused queries execute;
portable fragment count-only queries and idempotence are tested.
Writable, undefined-mip and mismatched-shape canonical queries reject;
base plain 1D pairs remain unsupported. Only valid native mips are
measured. Helper clamping, runtime/SPIR-V code, ABI 8, layouts,
advertisements and owned-device boundaries remain unchanged.

Heap-backed sampled plain-cube FP32/i32 dimensions now share the same
eligibility predicate. Scalar/pair base queries use
`getdimensions.lod.2d.v2i32` with literal mip zero; explicit
`getdimensions.levels.xy` queries use that helper with the live mip and
`querylevels.i32` for total count. A face's width/height shrink, not a
six-face count. Raising preserves DXIL fields 0/1/3 as vector elements
0/1/2; existing LLVM forward lowering is reused. No sampler or derivatives
are needed in any stage. Native SM6.6 passes waves 4/8, reference and
ARM64 AOT without a sampler heap and with query-derived explicit-LOD
sampling, checking base 4x4, valid 4x4/2x2/1x1 mips, counts three versus
two, divergent/unbound indices, skipped stores, every word, guards and
repeats. Portable width-/height-/count-only queries, fragment queries,
idempotence and rejection controls pass. A metadata-only unit uses an
unreadable data pointer to distinguish face extents/counts from six layers.
Writable cubes and undefined-mip canonical forms reject.
Only valid native mips are measured; helper clamping, runtime/SPIR-V
code, ABI 8, layouts and owned-device boundaries remain unchanged.

Heap-backed FP32/i32 2D-array dimensions now accept base x/xy/xyz SRV/
UAV queries and sampled `getdimensions.levels.xyz` queries with defined
i32 mips. New xyz/levels.xyz intrinsic forms map DXIL fields 0/1/2 to
width/height/layers and field 3 to total mip count through symmetric LLVM
forward lowering and FeMe raising. CPU lowering reuses
`getdimensions.lod.2darray.v3i32` (mip zero for base queries) plus
`querylevels.i32`, narrowing base scalar/pair results as needed. No sampler
or derivatives are needed in any stage. Native SM6.6 passes waves 4/8,
reference and ARM64 AOT for base 7x3/layers 2, valid 7x3/3x1/1x1 with
three mips, SINT 5x2/2x1 with three layers/two mips and UINT UAV
2x1/layers 4. Query-derived exact SINT loads, divergence/unbound zeros,
skipped stores, all words, guards and repeats pass. Portable fragment
layer-/count-only projections and idempotence pass. A metadata-only unit
checks fixed layers, sampled/storage queries and inactive/unbound/bounds
zeros using unreadable data. Writable explicit, undefined-mip and
mismatched-shape canonical forms reject; MS dimensions use the path below.
Only valid native mips are measured. Helper clamping,
runtime/SPIR-V code, ABI 8, layouts and owned-device boundaries are unchanged.

Heap-backed FP32/i32 3D dimensions accept base x/xy/xyz SRV/UAV queries
and sampled `getdimensions.levels.xyz` with defined i32 mips. Raising and
existing LLVM forward lowering preserve width/height/depth in fields 0/1/2
and total mip count in field 3. CPU lowering reuses
`getdimensions.lod.3d.v3i32` (mip zero for base queries) and `querylevels.i32`,
narrowing scalar/pair results. Unlike array layers, depth shrinks with
width/height. Queries need no sampler/derivatives in any stage. Native
SM6.6 passes waves 4/8, reference and ARM64 AOT, each repeated twice,
checking all 916 bytes, exact query-derived SINT loads, divergence/unbound
zeros, skipped stores and guards. Portable fragment depth-/count-only,
round-trip and idempotence checks pass. An unreadable-data metadata unit
checks shrinking depth, unrelated array-layer metadata, storage base,
inactive/unbound/zero-mip/bounds zeros. Writable explicit, undefined-mip
and wrong result-form queries reject. Only valid native mips are measured;
runtime/SPIR-V code, helper clamping, ABI 8 and layouts remain unchanged.

Heap-backed sampled FP32/i32 cube-array dimensions accept base x/xy/xyz
and `getdimensions.levels.xyz` with defined i32 mips. Symmetric
forward/reverse mapping preserves face width/height, cube element count
and a separate total mip count. CPU lowering reuses
`getdimensions.lod.cubearray.v3i32` (mip zero for base queries) and
`querylevels.i32`, narrowing scalar/pair results. The fixed cube count is
`ArrayLayers / 6`, not face count. Queries need no sampler/derivatives in
any stage. Native query-only and sampling variants pass waves 4/8,
reference and ARM64 AOT, each repeated twice, checking all 656/736 bytes,
divergence/unbound zeros, skipped stores and guards. Queried cube count
selects the last cube's +X face; queried mip count reverses two real mips.
Portable fragment cube-/count-only projections, round trips and idempotence
pass. An unreadable-data metadata unit checks cube counts, mip extents,
distinct total levels and inactive/unbound/zero-mip/bounds zeros.
Writable cube arrays, undefined mips and wrong result forms reject.
Only valid native mips are measured; runtime/SPIR-V code, helper clamping,
ABI 8 and layouts remain unchanged.

Heap-backed sampled FP32/i32 2DMS accepts x/xy/samples.xy; 2DMS-array
accepts x/xy/xyz/samples.xyz. New samples forms return width/height,
optional fixed layers and sample count without a mip operand. Symmetric
LLVM forward lowering and FeMe raising preserve DXIL field 3 as sample
count rather than total mip count; field 2 is array layers only. CPU
lowering reuses `getdimensions.2d.v2i32`, the array size-at-LOD helper at
zero and `querysamples.i32`, without sampler/derivatives in any stage.
Native SM6.6 passes waves 4/8, reference and ARM64 AOT, each repeated
twice, checking all 332 bytes, query-derived FP32/exact SINT sample loads,
divergence/unbound zeros, skipped stores and guards. Portable checks cover
scalar/pair narrowing, fragment layer-/sample-only queries, field mappings,
round trips, idempotence and nonzero native mip/invalid field preservation.
An unreadable-data metadata unit varies sample counts independently of
extents, layers and mip metadata, checking inactive/unbound/bounds zeros.
Writable/non-heap/non-32-bit, wrong result forms, samples-on-non-MS and
levels-on-MS queries reject. Runtime/SPIR-V code, load/store/status/atomic
policy, ABI 8 and layouts remain unchanged; resolve is outside this slice.

Three-component i32/FP32 typed loads now use existing vector-four helpers,
then select XYZ through the shared texel-result narrowing helper. This
avoids nonexistent typed `v3` entry points; physical descriptor formats
still determine stride and complete-texel bounds, so RGB32 loads remain
12-byte accesses. Portable FP32/signed/unsigned i32 tests check XYZ order,
zero-extension, cleanup and idempotence with unchanged raw/half controls.
Native SM6.6/SM6.0 FP32 SRV/UAV loads execute RGB32/RGBA32 across the
same CPU modes. Complete RGBA32 W is discarded, but missing W makes
the entire CPU texel invalid even when XYZ fits; missing RGB32 Z and
upper/negative indices likewise return all zero. Namespace separation,
exact bits, valid-end accesses, divergence, every input/output word, guards
and two repeats pass. General typed-format closure is not established;
raising, stores, status, runtime/SPIR-V code
and ABI remain unchanged.

Native integer-three coverage now executes SDK DXC SM6.6/SM6.0 `int3`/
`uint3` SRV/UAV loads on RGB32/RGBA32 SINT/UINT across the same CPU
modes. The shared runtime now recognizes RGB32 integer formats as 12-byte
texels and copies exactly three integer words with alpha one, without
floating conversion. Scalar/vector-two/vector-four typed reads and integer
image loads share this decoding; the RGB component mask also keeps border
alpha fixed at one. Typed dimensions count only complete texels and still
return zero for inactive/unbound resources. Existing vector-four helpers/
XYZ selection preserve exact bits and discard alpha/distinct RGBA32 W.
Missing-Z RGB32/missing-W RGBA32 and upper/negative loads read all zero.
Namespace separation, divergence, guards and repeats pass natively.
RGB32 integer typed stores remain tested no-ops. No Vulkan advertisement,
lowering policy, SPIR-V code, status, ABI 8 or argument layout changes;
general typed-format and owned-device closure remain open.

- `llvm.dx.resource.handlefromheap(index)` (and its SPIR-V equivalent)
  remains an explicit heap index rather than becoming a loaded
  `FemeDescriptor`. A non-uniform index is spelled upstream by wrapping the
  index operand in `llvm.dx.resource.nonuniformindex`; that marker is a GPU
  codegen hint, so `ResourceLoweringPass` strips it (replacing each call with
  its own operand) before lowering. Normal uniformity analysis determines
  whether the index varies by lane.
- Each operation through that handle becomes a scalar, type-mangled
  `feme.cpu.resource.*` call carrying the heap pointer and count, descriptor
  index, element or byte offset, and source-level view type. For example:

  ```llvm
  declare <4 x float> @feme.cpu.resource.load.typed.v4f32(
      ptr %heap, i32 %heap_count, i32 %descriptor_index,
      i64 %element_index, i1 %mask)
  declare void @feme.cpu.resource.store.typed.v4f32(
      ptr %heap, i32 %heap_count, i32 %descriptor_index,
      i64 %element_index, <4 x float> %value, i1 %mask)
  ```

  Structured and raw-buffer calls carry byte offsets and alignment instead;
  constant-buffer calls are read-only. Counter UAV calls name the atomic
  operation explicitly. `dx.op.bufferUpdateCounter` raises to
  `llvm.dx.resource.updatecounter` and lowers to
  `feme.cpu.resource.atomic.updatecounter.i32(heap, count, descriptor, 0,
  delta, mask)`, where delta is +1 or -1. The increment returns the old
  counter value; the decrement returns the new value, with unsigned 32-bit
  wraparound. The reserved offset must be zero. The runtime requires a
  structured UAV with `FEME_DESCRIPTOR_HAS_COUNTER` and an aligned non-null
  counter pointer. Masked/invalid accesses are no-ops returning zero, as for
  other resource helpers. Atomic classification preserves per-active-lane
  execution even when every argument is uniform. This reuses the existing
  descriptor counter field without changing the runtime ABI. The Windows
  frontend now materializes checked four-byte counters through bridge ABI 3.
- **The mask is a trailing `i1` operand**, as it is on the
  `feme.cpu.masked.*` intrinsics, rather than a second family of names. This
  pass emits `true` for it; Phase 3 replaces that with the governing mask
  where the access was predicated, so "masked `feme.cpu.resource.*` call"
  below means the same call with a mask that is no longer a constant. Phase
  4's lowering is one rule either way — call the helper for each active lane
  — which is what lets a shader with no divergent control flow run before
  the linearizer exists (roadmap milestone 4).
- **The heap operands come from new function parameters.** A raised shader
  function has no way to name the heap, so this pass appends the resource
  heap pointer and count, the sampler heap pointer and count, and the root
  constant pointer and size to every function it rewrites, and threads them
  through the calls between them. Phase 3's entry mask joins that parameter
  list, Phase 4 carries it into the wave-body signature, and Phase 6's
  wrapper supplies all of it from `FemeDispatchArgs`. Passing them rather
  than reading a global keeps the transformed module free of mutable global
  state, per Design.md, and lets two dispatches run against different heaps
  concurrently.
- These are ordinary declarations with attributes describing their memory
  effects, created and recognized through one helper rather than ad hoc name
  matching. Phase 4 emits a scalar helper
  call for each active lane and reconstructs the widened result; a
  lane-varying descriptor is therefore just a lane-varying integer index,
  never an invalid vector of descriptor structures.
- A **descriptor kind mismatch** — a shader reading a `Kind = CBuffer`
  descriptor through a structured buffer handle, say — is undefined in both
  source models. FeMe treats it as an out-of-bounds access (zeros/ignored)
  rather than reinterpreting the pointer, so a mistyped heap cannot be
  turned into an arbitrary host memory access.

### Descriptor formats

Artifact ABI **10** adds `FemeDescriptor::Swizzle`, using the existing
`packImageSwizzle` encoding. Typed scalar/two/four-component FP32 and integer
loads apply the mapping after physical-format decoding/default-component
padding and before narrowing the shader result. Zero preserves identity.
Masked, null and out-of-bounds accesses still return zero before swizzling,
so a forced-one component cannot turn an invalid access into a nonzero result.
Stores, raw/structured accesses and counter operations are unchanged.
Artifacts from earlier descriptor layouts are rejected. Windows bridge ABI 4
validates D3D component encodings for typed SRVs and materializes this mapping
from live owned descriptors at ordered execution.

Artifact ABI **11** retains the 48-byte descriptor layout and adds
`FEME_DESCRIPTOR_SATURATE_INTEGER_STORES` (flag bit 4). With that flag set,
scalar/two/four-component typed integer buffer stores clamp signed/unsigned
8-/16-bit components to their destination range before packing, as required by
Direct3D integer conversion (D3D11.3 functional specification, section
3.2.3.13). Clear flags preserve the existing truncating buffer behavior.
Image stores, floating conversion, 32-bit integers and robustness checks are
unchanged. ABI 10 artifacts are rejected because older linked runtimes do not
implement the new flag semantics.

This is the one place where bindless makes the CPU target's job harder
rather than easier, so it is worth taking apart.

On a GPU, a typed buffer load goes through a texture unit that reads the
descriptor, decodes the storage format (`R8G8B8A8_UNORM`, `R11G11B10_FLOAT`,
...) and hands the shader the `float4` it asked for. The shader's element
type is a *view*; the storage format is in the descriptor. In a
register-bound shader the compiler can often recover the format from the
binding, which is what lets a GPU backend specialize. In a **bindless**
shader it genuinely cannot: `ResourceDescriptorHeap[i]` is a runtime index
into a heap the host filled in after compilation, so the format is a
runtime value and the conversion has to be selected at run time. (Raw and
structured buffers are unaffected — they have no format — so this concerns
typed buffers now and textures whenever sampling arrives.)

The implementation of each canonical call lives in an LLVM bitcode form of
`libFeMeRuntimeCPU`. After SIMDization and wrapper construction, FeMe links
only the referenced helper definitions into the shader module, internalizes
them, and runs the ordinary host optimization pipeline. Resolving calls to a
separately compiled native library through ORC would leave them opaque and is
not sufficient: the helper IR must be present before optimization for
inlining, constant propagation and loop optimization to apply. The AOT path
uses the same link-before-codegen flow, so its generated object contains the
needed helpers and does not depend on link-time optimization by the final
host application.

The helper reads the descriptor, checks its kind and bounds, and switches on
`Format`. It contains direct scalar implementations for the 32-bit formats,
`R8G8B8A8_UNORM`/`_SNORM`/`_SRGB`, `R16G16B16A16_FLOAT`,
`R11G11B10_FLOAT`, `R10G10B10A2_UNORM`, and the 8/16-bit integer formats;
the identity case is the load or store itself. Additional formats extend one
helper implementation rather than every access site.

V1 deliberately invokes this scalar implementation once per active lane.
That is correct for both uniform and divergent descriptors, bounds code size,
and gives LLVM an opportunity to inline and optimize without making vector
resource dispatch part of the correctness-critical SIMDizer. A later
`ResourceCallOptimizationPass` may recognize a uniform descriptor index,
hoist its descriptor and format checks, and replace the lane calls with a
vector fast path. A divergent-descriptor waterfall is one possible late
optimization, not a required representation between phases.

JIT-only heap-shape specialization remains optional. A future
`SpecializeFormats` option may provide descriptor kinds and formats (never
pointers) at compile time, include that shape in the cache key, and
constant-fold the linked helper. `--cpu-require-matching-formats` similarly
remains an opt-in dispatch-time assertion for hosts that expect the runtime
format to exactly match the shader view; neither option changes the default
semantics.

Tests therefore cover the canonical call shape, scalar helper behavior for
every format (including odd-width formats), uniform and divergent descriptor
indices, and agreement between specialized and unspecialized execution.

### Bounds checking

Every access through a descriptor is bounds-checked, at two levels:

1. **The heap index**: `index < HeapCount`. A failing index yields the
   all-zero descriptor rather than reading past the heap.
2. **The offset within the resource**: `Offset + AccessSize <= SizeInBytes`.

Out-of-bounds reads return zero and out-of-bounds writes are dropped,
matching D3D/Vulkan robustness rather than trapping. For a vector access the
check is per-component, so a partially in-bounds access behaves like the
GPU's; whether a lane runs the access at all is the execution mask's job.
This is **not optional**: a fault-on-OOB CPU
target would turn a merely-nonconformant shader into a host crash, which is
unacceptable both for the reference-execution use case and for a host that
JITs untrusted shader code. An option to disable the checks
(`-feme-cpu-no-robustness`) for performance measurement is reasonable but
must not be the default. It is implemented by linking the unchecked variant
of the helpers, so it changes which definitions arrive rather than adding a
run-time branch.

Both checks live in the linked helper rather than at the access site, because
that is where the descriptor is read. They are `select`s rather than
branches, so once the helper is inlined into the active-lane loop they cost a
compare and a mask each, and a constant heap index against a known heap count
folds the first check away outright.

#### Per-descriptor control

Robustness is also controllable **per descriptor**, through a
`FEME_DESCRIPTOR_TRUSTED` bit in the descriptor's `Flags`. The three levels
compose as follows:

| Level | Set by | Effect |
|---|---|---|
| Heap index check | always on | An index `>= HeapCount` yields the all-zero descriptor. Never skippable — it is what makes the `Flags` word itself safe to read. |
| Offset check, default | the helper | `Offset + AccessSize <= SizeInBytes`, OOB reads zero / writes dropped. |
| Offset check, per descriptor | the host, via `FEME_DESCRIPTOR_TRUSTED` | The offset check is skipped for accesses through *that* descriptor. |
| Offset check, whole module | `-feme-cpu-no-robustness` | The offset check is skipped everywhere and the `Flags` bit is not consulted. Measurement only. |

Per-descriptor is the right granularity because it matches where the
knowledge lives. Whether an access can go out of bounds is a property of
the resource and the host's confidence in the shader indexing it, not of
the shader as a whole: a host that generated a buffer itself and sized it
from the same data the shader indexes with knows more about that one
descriptor than it does about the other thirty in the heap. A compile-time
switch forces that judgement to be all-or-nothing, and — worse for the JIT
path — makes it part of the compilation key, so flipping it for one buffer
recompiles the shader. The `Flags` bit costs nothing at compile time and
lets the same compiled kernel run against a trusted and an untrusted heap.

The cost is that the check becomes data-dependent rather than statically
absent: the emitted code is `select(Trusted | InBounds, ...)` where it was
`select(InBounds, ...)`. `Trusted` comes from the same descriptor the helper
already loaded to get `Data` and `SizeInBytes`, so it adds one `or` to a
load that was happening anyway, and for the overwhelmingly common untrusted
case the code is what it was. Hoisting that descriptor load out of the
active-lane loop for a uniform descriptor index is the
`ResourceCallOptimizationPass`'s job (see "Descriptor formats"), not
something the flag makes harder. Hosts wanting the checks genuinely gone
still have `-feme-cpu-no-robustness`.

Two rules keep the escape hatch from becoming a footgun:

- **`FEME_DESCRIPTOR_TRUSTED` is a host assertion, not a request.** Setting
  it on a descriptor whose resource the shader then over-reads is undefined
  behaviour — a host memory access, possibly a wild one. It is documented
  as such in `RuntimeABI.h`, and nothing in FeMe sets it.
- **It is ignored under `Kind = None`.** A zero-filled descriptor is
  bounds-checked regardless of what the flags word happens to contain, so
  the "host forgot to write this slot" case cannot be turned into an
  arbitrary access by a stale flag.

`feme-run` exposes it as `trusted: true` on a heap entry, so the behaviour
of both settings is testable.

### Root constants

A bindless shader still has to learn its heap indices from somewhere, and
in practice that is root constants. The CPU ABI therefore carries a small
opaque byte block in the dispatch arguments, and exactly one register-bound
constant buffer — whichever single binding the shader itself declares, by
default `(b0, space0)` — is lowered to loads from it instead of being
rejected. Everything else must come from the heap.

Deviation (roadmap steps R12, then R25): `feme::cpu::RootConstantLoweringPass`
recognizes any single `(space, register)` binding now (R25 lifted R12's
original restriction to exactly `(b0, space0)`), and only for a
DXIL-sourced module (SPIR-V's `PushConstant`-storage-class equivalent is
not yet recognized -- see "Non-Goals"/the SPIR-V conversion coverage notes
for the analogous, still-open gap on that side). An array binding
(`register(bN[K])`) is accepted too, with either a constant or dynamic
array index; an *unbounded* range (`register(bN[])`) is not, since it has
no fixed advertised size to bounds-check reads against. A DXIL
128-bit `cbufferrow.2`/`.4`/`.8` load is accepted with homogeneous
64-/32-/16-bit integer or floating-point components (`i64`/`double`,
`i32`/`float`, `i16`/`half`). Constant and dynamic row indices are supported
(R25 lifted R12's constant-row-only restriction). The
[W2(a) wide-row follow-up](W0WindowsIntegrationProbe.md#w2a-wide-constant-rows-and-bounded-reads-vm-2026-11-21)
reuses the DXIL raiser's canonical row-shape matcher, rather than keeping
a separate CPU interpretation. Malformed aggregates remain unsupported.
The root-constant span a shader requires is always the
binding's *full advertised size* (its declared per-element byte size times
its array length), not merely the rows a function's own loads happen to
touch statically -- required the moment a row or array index can be
dynamic, since there is then no longer a fixed set of rows to inspect
ahead of time. That full declared span must fit the ABI's `uint32_t` byte
size; overflowing declarations are rejected, not truncated.
A function with two or more distinct bindings remains
ambiguous (there is still only one root-constant block) and is left
entirely alone, for `checkSupportedRaisedOps` to reject as ordinary
register-bound resources this target has no other way to address.
`ResourceInfo`/`StageArtifactInfo` (bumping `ArtifactAbiVersion` to 4)
report which binding a given `RootConstantSize` belongs to, via new
`RootConstantSpace`/`RootConstantRegister` fields, so a host can place its
data correctly no matter which binding a shader chose. Getting to R12 in
the first place needed a real, previously-missing raiser
(`feme::dxil::OpRaisingPass::raiseCBufferLoadLegacy`): `dx.op.
cbufferLoadLegacy` was not raised into any canonical intrinsic at all
before R12 (see `feme::dxil::OpRaisingPass`'s file comment). A shader that
also performs bindless resource access has its root-constant load lowered
by `feme::cpu::ResourceLoweringPass` instead of this pass, reusing the
`RootConstants`/`RootConstantSize` parameters that pass already appends to
every function it touches (`feme::cpu::RootConstantLoweringPass` adding
its own pair would collide by name with `feme::cpu::EntryWrapperPass`'s
by-name argument wiring); see RootConstantLowering.h's file comment for
the exact split. Each component is guarded by a real branch around its
load, not a `select` after an unconditional access. An independent array
index check and 64-bit offset arithmetic prevent invalid large indices or
rows from wrapping back into the block. Each scalar must be wholly within
both its declared array element and the supplied root bytes; otherwise
that scalar reads zero. Partial rows retain valid components instead of
zeroing the entire row, and cannot borrow bytes from the next element.
An empty/null block reads zero through the direct entry ABI. Array and
row operands may vary per lane; subsequent `LinearizePass`/`SIMDizePass`
handle the resulting divergence normally. Loads assume at most the root
storage's four-byte alignment, reduced further for odd element strides
and component offsets.

The `--cpu-root-constants=bN,spaceM` CLI override the original design
sketched is still not implemented, and is no longer needed for the reason
it was proposed: R25 already recognizes whichever single binding a shader
declares, rather than requiring the host to point at one out of several.
An override would only matter once more than one binding must be
disambiguated, which remains future work (see "Limitations" below).

W2(a)'s opt-in `--root-signature-constants` mode, also exposed as
`JITOptions::UseRootSignatureForConstants` and
`StageCompileOptions::UseRootSignatureForConstants`, replaces use inference
for the inline-constant subset. It requires a checked 1.0/1.1 root signature
and exactly one constant parameter visible to the selected stage. Compute
selects only all-stage parameters; graphics stages also accept their own
visibility. Stage-denial flags, local signatures, missing/malformed layouts
and multiple visible constant parameters are explicit errors.

Before attaching selection metadata or normalizing bound handles, this mode
checks live `llvm.dx.resource.handlefrombinding` declarations in the entry
and reachable directly called definitions. Canonical DXIL resource types
identify SRV/UAV/CBV/sampler classes; class, space and stage visibility must
match, and one root binding must contain the complete declared register
range. Adjacent table ranges and individual static samplers cannot combine
to cover an array, matching the measured native DXC rejection. Finite spans
use wide arithmetic; the unbounded sentinel reaches the end of the register
domain. Dynamic/malformed declarations and indirect calls fail explicitly,
while unrelated functions and dead handles are ignored. Validation failures
leave selection metadata unattached.

The same preflight checks the containing parameter kind: root SRV/UAV
descriptors accept only canonical raw/structured buffer handles, not typed
buffers, textures, multisample textures or feedback textures. The latter
require descriptor-table ranges. This matches native DXC's typed-SRV root
descriptor rejection; `/Vd` fixtures test FeMe's independent rejection.
Canonical raw and structured buffers remain admitted, and the table path
retains existing resource-kind behavior. Checks precede normalization and
metadata attachment in stage/JIT/reference/AOT compilation.

Live original `llvm.dx.resource.handlefromheap` calls also require the
matching root flag: `CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED` for resource handles
and `SAMPLER_HEAP_DIRECTLY_INDEXED` for sampler handles. This uses the same
entry/direct-helper traversal and ignores dead handles. It runs before
normalization, so heap accesses generated to emulate traditional bindings
do not require native direct-index flags. Missing flags produce a
function-specific error before selection metadata is attached.

For a visible static sampler, the declared `dx.Sampler` mode must match
the filter's reduction mode: default samplers accept ordinary/minimum/
maximum filters; comparison samplers require comparison filters. Both
reduction bits are checked, because maximum filters also set bit 7.
The [Direct3D functional specification](https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm),
section 22.3.34, defines incompatible sampler linkage as undefined.
The measured SDK DXC accepts these mismatches without `/Vd`; FeMe rejects
them independently for canonical handles in opt-in explicit-root
compilation. Lookup reuses static binding coverage's register/space/
visibility matching and the same helper/dead-handle traversal.
Descriptor-table and native-heap sampler contents remain outside this check.

Legacy pre-SM6.6 sampler metadata now preserves checked default/comparison
modes in the private `ResourceMetadata` reader. `raiseLegacyCreateHandle`
reconstructs class-qualified sampler handles through the existing cast
bridge, retaining register/space/range and relative indexing. Invalid
sampler modes remain unraised for explicit admission errors rather than
being treated as default samplers. Real DXC 1.0/1.1 root layouts now reach
static-mode preflight even when a comparison sampling consumer remains
unsupported. Ordinary `Sample`/`SampleLevel` can reuse existing access
raising; valid explicit linkage and inferred compilation still fail on
unsupported bound image/sampler descriptors or comparison access. This
does not materialize static samplers or establish sampling execution.

Scalar FP32 `SampleCmpLevelZero` now has checked DXIL opcode-65 raising
and matching LLVM forward lowering. Coordinates, offsets and comparison
references survive real roundtrips; only field-zero scalar results with a
comparison sampler are mapped. Unsupported result uses/types and texture
shapes remain unraised without adding a second sample read. Valid native
DXC comparison linkage now reaches bound-descriptor admission, rather than
an unraised comparison operation. Canonical heap-backed scalar FP32
`Texture1D`/`Texture1DArray`, `Texture2D`/`Texture2DArray` and
`TextureCube`/`TextureCubeArray` comparison calls
now execute in normal/reference/AOT CPU compilation, using the existing
shared comparison image helpers. Admission and lowering share the same
eligibility predicate: shape-matched FP32 coordinates, a comparison sampler
and constant i32 spatial offsets. Explicit LOD is zero;
derivatives/bias are zero and the shader MinLod clamp is disabled. Point
comparison and bilinear comparison filtering reuse the shared runtime.
Consumed dead texture/sampler handles are removed so AOT does not see
unlowered target extension types, and comparison use sets the existing
sampler-heap reflection/artifact flag.

Other shapes, half/vector results, default samplers and dynamic/undefined
offsets fail explicit comparison admission. This does not normalize bound
image/sampler handles or materialize static samplers. Implicit `SampleCmp`
now has checked scalar FP32 opcode-64 forward/reverse mapping. Undefined/
poison clamps select the plain intrinsic; real zero,
nonzero and dynamic clamps survive as `samplecmp.clamp`. Six-shape LLVM
roundtrips and native SDK DXC pixel-shader import verify this compiler
mapping. Heap-backed scalar FP32 1D/2D/cube implicit comparison, including array
forms, executes in the compiled fragment-stage path. Plain/clamped forms
reuse existing comparison helpers with coarse spatial/direction derivatives, implicit LOD,
zero bias and the optional shader MinLod clamp. The shared read-only matcher
gates admission, signature growth and lowering on fragment stage, comparison
sampler, FP32 coordinates and supported offsets. Compute, missing
stage identity, other shapes and dynamic/undefined spatial offsets still reject;
no implicit sample is replaced with LOD zero. Sampler reflection and
post-traversal dead-handle cleanup remain unchanged.

Compiled fragment execution distinguishes derivative-selected mip 1,
explicit mip 0 and shader-clamped mip 2 using distinct depth values.
Helper-only horizontal lanes contribute to derivatives without writing
outputs. Wave sizes 4/8, one/three quads, partial final waves, output guards,
result masks and repeated invocation pass. Transform tests check exact
derivative/reference/offset/clamp operands, idempotence and reflection;
admission tests reject dynamic offsets and compute/unannotated stages.
Broader comparison conformance, other shapes/stages, descriptor
materialization and owned D3D12 execution remain open.

For `Texture2DArray`, the third FP32 coordinate is passed separately as
the array layer to `createSampleCmpArray2D`; the two constant i32 offsets
remain spatial only. Layer selection and point/bilinear comparison reuse
the existing shared array runtime. Canonical and actual SDK DXC fixtures
verify divergent layers, negative offsets, partial waves and guarded
repeated normal/reference/AOT dispatches. Transform coverage requires the
layer coordinate, retains sampler reflection and remains idempotent;
malformed two-coordinate array calls fail explicit admission.
Implicit fragment array sampling likewise differentiates only U/V, never
the layer. Its plain/clamped paths retain signed spatial offsets, the
comparison reference and optional shader MinLod clamp. A compiled array
test distinguishes complementary layer depths at derivative-selected mip 1,
explicit mip 0 and shader-clamped mip 2. Divergent layers/references,
per-lane dynamic zero/two clamps, helper-only horizontal lanes, wave sizes
4/8, one/three quads, partial final waves, output guards, result masks and
repeated invocation pass. Transform tests check exact helper operands,
four spatial derivatives, missing-layer/compute rejection, idempotence
and sampler reflection. Native SDK DXC array plain/dynamic-clamp pixel
shaders pass import/raising tests; bound descriptors remain unsupported.

For `Texture1D`, U and the constant i32 offset are scalars; `Texture1DArray`
adds a second FP32 coordinate for the layer but still has one scalar
spatial offset. The existing `createSampleCmp1D`/`createSampleCmpArray1D`
helpers preserve these shapes without synthesizing unused vector elements.
Canonical and actual SDK DXC coverage checks point/linear comparison,
signed offsets, divergent coordinates/layers, partial waves and guarded
repeated normal/reference/AOT dispatches. Dynamic scalar offsets fail
admission. Implicit DXIL 1D sampling outside fragment stages and non-32-bit 1D/array loading
remain unsupported; bounded `Sample`/`SampleLevel` execution is described below.
Implicit fragment 1D/array comparison also reuses these helpers, with real
coarse U derivatives, implicit LOD and the optional shader MinLod clamp.
Only U is differentiated, never the array layer. A combined plain/array
compiled test distinguishes implicit mip 1, explicit mip 0 and clamped
mip 2 using both X- and Y-derived footprints. Complementary array-layer
depths, divergent references/layers, per-lane dynamic zero/two clamps,
helper-only lanes, wave sizes 4/8, one/three quads, partial final waves,
output guards, result masks and repeated invocation pass. Transform tests
check exact scalar offset/reference/clamp/derivative operands, idempotence,
sampler reflection, missing-layer and dynamic-offset rejection. Admission
rejects compute/unannotated stages for both shapes. Native SDK DXC plain/
clamped 1D/array pixel shaders pass import/raising, not bound execution.

Cube comparison uses three FP32 direction components and, for an array,
a fourth FP32 cube-element coordinate. The existing
`createSampleCmpCube`/`createSampleCmpCubeArray` helpers receive explicit
LOD zero and six zero derivatives. Unused scalar i32 offsets accept
poison/undef or zero; nonzero/dynamic offsets are rejected instead of being
dropped. Canonical and actual SDK DXC fixtures sample all six faces and
both cube-array elements, with distinct face depths, partial waves and
guarded repeated normal/reference/AOT dispatches.

Implicit fragment cube/array comparison reuses these helpers with six real
coarse derivatives of the raw direction, implicit LOD and the optional shader
MinLod clamp. The existing cube runtime projects the derivatives on the
selected face before planning LOD. The cube-array element stays separate
and is never differentiated; unused offsets retain the poison/undef/zero
contract above. Combined compiled execution distinguishes implicit mip 1,
explicit mip 0 and clamped mip 2 on every face, for both cube elements and
both screen derivative axes. Distinct face/layer/mip depths, divergent
references/layers, per-lane dynamic zero/two clamps, helper-only lanes,
wave sizes 4/8, one/three quads, partial final waves, output guards, masks
and repeated invocation pass. Transform tests check all six direction
derivatives, implicit flags, layer/reference/clamp operands, idempotence,
reflection and malformed layer/offset rejection. Admission rejects
nonzero/dynamic offsets and compute/unannotated stages. Actual SDK DXC
plain/clamped cube/array pixel shaders pass import/raising only.

FP32 DXIL `SampleBias` now raises opcode 61 to canonical
`llvm.dx.resource.samplebias[.clamp]`, preserving bias, coordinates/layers,
spatial offsets and real zero/nonzero/dynamic MinLod clamps. Seven-shape
LLVM roundtrips and native SDK DXC pixel-shader import cover scalar and
two-/three-/four-component FP32 texels and default samplers. Result uses
and operand types are validated before adding a sample; unsupported
status/aggregate uses and malformed calls remain unraised without an
extra read.
Heap-backed FP32 `SampleBias` on 1D/2D/3D/cube textures, including arrays, now
executes in compiled fragment stages through the shared sampling helpers.
The shared read-only predicate gates early
admission, signature growth and lowering on a default sampler, shape-matched FP32
coordinates and supported offsets. Scalar/vector results
up to the declared FP32 texel width (at most four) narrow the shared
four-component result. Real coarse spatial/direction derivatives, implicit LOD, bias,
offsets and optional shader MinLod clamp are passed to the existing runtime.
Sampler reflection and post-traversal dead-handle cleanup are retained.
A combined compiled test checks every scalar/vector return width, both
derivative axes, distinct mip/texel/component values, divergent -1/0/+1
bias and zero/two clamps, helper-only lanes, wave sizes 4/8, one/three quads,
partial final waves, output guards, result masks and repeated invocation.
Transform tests verify exact operands, idempotence, reflection and rejection
of compute, malformed array coordinates, comparison samplers and dynamic offsets. Admission
also rejects non-heap handles, missing stage and undefined spatial offsets;
normal/reference/AOT compute rejection remains tested. Other biased
shapes/stages remain open. Existing SPIR-V bias handling, ordinary DXIL
sampling and comparison execution are unchanged; implicit LOD is not
approximated with level zero.
Cube sampling uses `createSampleCube`/`createSampleCubeArray`, passing six
coarse raw-XYZ derivatives to the existing face-projection/implicit-LOD
runtime. A cube-array element is passed separately and never differentiated.
Unused scalar cube offsets accept poison/undef or zero only; nonzero/dynamic
offsets reject. Compiled execution checks all six faces, both elements,
both derivative axes, biased/clamped mip selection, every result component
and guarded partial waves.
1D sampling uses `createSample1D`/`createSample1DArray`, with scalar U,
coarse dU/dX and dU/dY, bias, one constant signed scalar i32 offset and an
optional shader MinLod clamp. Arrays extract the second coordinate as the
layer, never differentiated or spatially offset. Compiled tests check
mip-0/mip-1 footprints, both derivative axes, distinct layer/mip/texel/
component values, divergent layers/bias/clamps, scalar/vector results,
helpers, partial waves, guards, masks and repeated invocation. Malformed
coordinates and dynamic/poison/undefined 1D offsets reject. Implicit DXIL
1D sampling outside fragment stages and non-32-bit 1D/array loading remain unsupported.
3D sampling uses `createSample3D`, passing FP32 (U, V, W), six coarse
spatial derivatives, bias, three constant signed i32 offsets and optional
shader MinLod clamps. Existing 2D derivative synthesis supplies U/V pairs;
1D derivative synthesis supplies W's pair. Compiled tests isolate U/V/W
footprints on both screen axes, signed XYZ offsets, biased/clamped mip
selection, scalar/vector widths one through four, helper-only lanes,
partial waves, output guards, masks and repeated invocation. Malformed
coordinates/offset widths and dynamic, poison, undefined or partially
undefined offsets reject. Implicit DXIL 3D sampling outside fragment stages
and non-32-bit 3D loading remain unsupported.
All seven raised texture shapes now have bounded fragment biased execution;
other stages and broader sampling conformance remain open.
2D array sampling passes the third FP32 coordinate separately as the layer;
it never differentiates the layer or offsets it spatially. A compiled array
test checks complementary mip values across two layers, distinct texels/
components, divergent layers and -1/0/+1 bias, dynamic zero/two clamps,
both screen derivative axes, helper-only lanes, wave sizes 4/8, one/three
quads, partial final waves, output guards, result masks and repeated
invocation. Array transforms check exact layer/derivative/bias/offset/clamp
operands, result shaping, idempotence, reflection and missing-layer/compute
rejection. Array admission also rejects dynamic/undefined offsets and
missing stage identity. Native DXC plain/clamped array import is distinct
from canonical compiled execution; bound descriptors remain unsupported.

Heap-backed FP32 cube/array `SampleLevel` now shares
`isSupportedDXILSampleLevel` admission, lowering and signature-growth
matching with 1D/2D/3D. Default samplers, three-component directions or
four-component direction/array-element coordinates, FP32 LOD and
scalar/vector results up to the declared FP32 texel width (one through
four) are supported in any stage. The unused scalar i32 offset may be
zero, undef or poison, matching cube bias/gradient conventions.
`createSampleCube`/`createSampleCubeArray` receive the live LOD,
`UseExplicitLod=true`, six zero direction derivatives, zero bias,
separate array elements and a negative-infinity shader MinLod clamp.
Sampler LOD behavior is unchanged; no stage derivatives are synthesized.

All `SampleLevel` calls now avoid the legacy fallback, which retains
only implicit 2D/cube sampling. Malformed coordinates, padded/nonzero/
dynamic offsets, non-heap handles, comparison samplers, non-FP32 texels
and too-wide results reject consistently. Transforms verify forwarding,
narrowing, reflection, cleanup and idempotence. Every-stage admission
checks placeholders and invalid offsets. Compiled fragment tests
distinguish all six faces, two cubes, three mips, spatial/component
values and all result widths, with helper-only lanes, waves 4/8, one/
three quads, masks, guards and repeats. Native SDK DXC cube/plain-array
shaders execute two real mips through normal waves 4/8, reference and
ARM64 AOT-object paths, checking exact FP32-bit half-mip blends, negative/
upper LOD, sampler MinLod=MaxLod=1, all faces/elements, thirteen lanes,
guards and repeat 2. Padded offsets reject in all compilation paths.
Other sampling, runtime/SPIR-V lowering, artifact ABI 8 and argument
layouts are unchanged; no bound/static D3D12 descriptors or owned-device
execution are added.

Heap-backed FP32 2D/array `SampleLevel` now shares
`isSupportedDXILSampleLevel` admission, lowering and signature-growth
matching with 1D/3D/cube, replacing its zero-offset-only fallback. Default
samplers, paired U/V or three-component U/V/layer FP32 coordinates,
FP32 LOD, constant signed XY offsets and result widths one through four
up to the declared FP32 texel width are supported in any stage.
`createSample2D`/`createSample2DArray` receive the live LOD,
`UseExplicitLod=true`, zero derivatives/bias, separate layers and a
negative-infinity shader MinLod clamp. Sampler LOD limits are unchanged.
Malformed coordinates/offset widths, dynamic/undefined/poison or
partial offsets, non-heap handles, comparison samplers, non-FP32 texels
and too-wide results reject without falling through to legacy lowering.
Transforms verify forwarding, narrowing, reflection and idempotence;
every-stage admission checks each undefined/poison XY component.
Compiled fragment arrays verify mips/layers/components, all widths,
helpers, partial waves, masks, guards and repeats. Native DXC plain/
array fixtures execute three rectangular mips, signed/omitted offsets,
half-mip blends, negative/upper LOD and sampler min/max clamps through
normal/reference/AOT-object paths with waves 4/8, guards and repeats.
Implicit 2D/cube sampling, runtime/SPIR-V lowering, artifact ABI 8 and
argument layouts are unchanged; owned-device gaps remain open.

Heap-backed FP32 `Texture1D::SampleLevel` and `Texture1DArray::SampleLevel`
now execute through `createSample1D`/`createSample1DArray`. The shared FP32
sampling matcher requires default samplers, scalar U or `(U,layer)`,
scalar/vector results up to the declared texel width (at most four), an
FP32 LOD and constant signed scalar offsets. Explicit LOD is preserved in
any stage with `UseExplicitLod=true`, zero derivatives/bias and a
negative-infinity shader MinLod clamp. The layer is passed separately;
sampler-owned LOD behavior remains in the existing runtime.

Lowering/admission share the matcher. Dynamic/undefined/poison or vector
offsets, missing layers, comparison samplers, non-heap handles and
out-of-texel-width results remain unsupported. Transform tests verify
signature growth, reflection, narrowing, handle cleanup and idempotence.
Compiled fragment tests vary explicit mips 0/1/2 despite lane-uniform U,
with signed offsets, layers, all four result widths, helpers, partial
waves, guards and repeats. Normal/reference compute tests select divergent
mips, independent layers and sampler minimum/maximum LOD clamps with
repeated prepared invocations. Native SDK DXC bindless 1D/array shaders
execute through normal/reference/AOT paths with three real mips of
widths 5/2/1 and two fixed layers, retaining the original one-mip fixture.
New exact FP32-bit checks cover signed/omitted offsets, distinct
components/layers, negative/upper LOD, half-mip blends at 0.5/1.5 and
sampler MinLod=MaxLod=1, with waves 4/8, five lanes, guards and repeat 2.
This is CPU execution, not owned D3D12 execution or
bound/static descriptor materialization. Other ordinary sampling/loading
shapes, biased/comparison/gradient
execution, SPIR-V behavior, artifact ABI 8 and argument layouts are unchanged.

Heap-backed FP32 `Texture3D::SampleLevel` now also executes through
`createSample3D` in any stage. The shared FP32 matcher requires default
samplers, three-component U/V/W coordinates, FP32 LOD, constant signed XYZ
offsets and scalar/vector results up to the declared texel width (at most
four). Explicit LOD is preserved with `UseExplicitLod=true`, six zero
derivatives, zero shader bias and a negative-infinity shader MinLod clamp;
sampler-owned LOD behavior remains in the existing runtime.

Lowering/admission share the matcher. Malformed coordinates/offset widths,
non-heap handles, comparison samplers, out-of-texel-width results and
dynamic/undefined/poison or partially undefined XYZ offsets remain
unsupported. Transform tests verify signature growth, reflection, LOD/
offset forwarding, narrowing, handle cleanup and idempotence. Compiled
fragment tests select mips 0/1/2 despite lane-uniform coordinates, with
signed XYZ offsets, all four result widths, helpers, partial waves,
guards and repeats. Normal/reference compute tests select divergent mips
with sampler minimum/maximum LOD clamps. Native SDK DXC bindless 3D
shaders execute through normal/reference/AOT paths with three rectangular
mips of extents 4x2x2, 2x1x1 and 1x1x1, retaining the original one-mip
fixture. New exact FP32-bit checks cover shrinking depth, signed/omitted
XYZ offsets, distinct components, negative/upper LOD, half-mip blends
at 0.5/1.5 and sampler clamps at mip 1, with waves 4/8, five lanes,
guards and repeat 2. This is native import plus CPU execution,
not owned D3D12 execution or bound/static descriptor materialization.
Non-fragment implicit DXIL 3D sampling, non-32-bit 3D loading, other ordinary shapes,
existing 1D execution, biased/comparison/gradient execution, SPIR-V behavior,
artifact ABI 8 and argument layouts are unchanged.

Heap-backed FP32 `Texture3D::Load` now executes through `createLoad3D` in
any stage. Shared admission/lowering requires three-component i32 XYZ
coordinates, an i32 mip, constant signed XYZ offsets and scalar/vector
results up to the declared texel width (at most four). Offsets are added
with plain wrapping i32 adds, not `nsw`/`nuw`; the explicit mip is preserved,
sample is zero and no sampler or stage derivatives are introduced.
The existing FP32 width and result-narrowing logic is shared with sampling.
Native DXIL's all-undefined omitted 3D offset raises to zero; partially
undefined offsets and canonical whole undefined/poison offsets stay rejected.

The volume-load runtime checks all three per-mip extents, not base X/Y
extents, before fetching. Negative/out-of-range coordinates and invalid
mips read zero, rather than aliasing another row/slice at smaller mips.
The same canonical helper is used by existing SPIR-V loads; this is a
shared bounds correction, not a SPIR-V lowering change.

Transforms verify XYZ offset arithmetic, explicit mip, sample/mask,
narrowing, reflection, image-only signature growth, handle cleanup and
idempotence without derivatives. Malformed coordinates/offset widths,
non-i32 mips, non-heap handles, non-32-bit texels, out-of-texel-width results
and dynamic/undefined/poison or partially undefined offsets remain
unsupported. Admission tests check every undefined/poison XYZ component
in fragment, vertex, compute and unannotated functions. Runtime tests
check each mip's lower/upper XYZ bounds, invalid mips and a false mask.
Compiled normal/reference compute tests distinguish mips 0/1/2, XYZ and
components with all four result widths, signed offsets, invalid mips,
bounds, wave sizes 4/8, five lanes, guards and repeated prepared dispatches.
Fragment tests verify divergent mips, all three bounds axes, helpers,
partial waves, masks, guards and repeats. Native SDK DXC bindless shaders
execute through normal/reference/AOT paths on one mip; runner YAML still
prepares one mip. Dynamic-offset admission rejects in all three paths.
Other loading/sampling, SPIR-V lowering, artifact ABI 8 and argument layouts
are unchanged. No bound/static descriptor materialization or owned D3D12
execution is added.

Heap-backed signed/unsigned i32 `Texture3D::Load` now executes through
`createLoad3DI32` in any stage. The same matcher checks i32 coordinates/mip,
constant signed XYZ offsets and scalar/vector widths one through four,
requiring the result scalar type to match the declared texel scalar type.
FP32 sampling still requires FP32 texels/results. Integer loads use the
shared wrapping coordinate adds and result narrowing, but no FP32
conversion or sample operand. Signless i32 IR preserves bits; signedness
comes from the image format.

The integer volume-load runtime now checks all three per-mip extents and
rejects invalid mips before fetching, like FP32 loads. Negative/out-of-range
coordinates and invalid mips return zero rather than aliasing another
row/slice. Existing SPIR-V integer users share this runtime bounds
correction; their lowering is unchanged.

Transforms verify exact integer offset arithmetic, explicit mip/mask,
scalar/vector narrowing, reflection, image-only signature growth, handle
cleanup and idempotence without derivatives. Mixed float/integer results,
too-wide results, non-32-bit texels, non-heap handles and dynamic/undefined/
poison offsets remain unsupported. Admission checks every undefined/poison
XYZ offset component in fragment, vertex, compute and unannotated functions
for FP32 and i32 loads. Runtime tests check all lower/upper per-mip bounds,
invalid mips, false masks and exact signed/unsigned component bits.
Compiled normal/reference compute tests distinguish mips 0/1/2, XYZ and
components with all four result widths, signed offsets, bounds, invalid
mips, wave sizes 4/8, five lanes, guards and repeated prepared dispatches.
High-bit, negative and adjacent non-FP32-exact integers test exact-bit
preservation. Fragment tests add divergent mips, integer outputs, helper
masks, partial waves, guards and repeats. Native SDK DXC `int4`/`uint4`
bindless 3D shaders execute through normal/reference/AOT paths on one mip;
the original YAML fixture uses one mip. Dynamic-offset admission rejects in
all three paths. Existing FP32 loads, sampling, other dimensions, artifact
ABI 8 and argument layouts are unchanged. No bound/static descriptors or
owned D3D12 execution are added.

Heap-backed FP32 `Texture1D::Load` and `Texture1DArray::Load` now execute
through `createLoad1D`/`createLoad1DArray` in any stage. Shared
`isSupportedDXILLoad` admission/lowering accepts scalar i32 X or paired
`(X,layer)` coordinates, an i32 mip, constant signed scalar spatial offsets
and scalar/vector FP32 results up to the declared texel width (one through
four). Wrapping adds affect only X; layers remain separate. Calls pass
sample zero, explicit mip and true mask without samplers or derivatives.
Native omitted undefined/poison spatial offsets normalize to zero;
canonical dynamic/undefined/poison offsets remain rejected.

The shared FP32 runtime checks per-mip width and invalid mips before
fetching, preventing higher-mip aliasing. Array layers remain independently
bounded, not mip-scaled; invalid accesses read zero. SPIR-V FP32 users
share this runtime correction; lowering is unchanged.

Transforms verify forwarding, narrowing, reflection, image-only signature
growth, cleanup and idempotence. Malformed shapes, integer texels, too-wide
results and non-heap handles remain unsupported. Admission checks valid
and dynamic/undefined/poison offsets in every stage. Runtime tests check
widths, layers, invalid mips and false masks. Compiled normal/reference
compute tests distinguish three mips, layers, X and components with all
four result widths, signed offsets, bounds, wave sizes 4/8, five lanes,
guards and repeats. Fragment tests add divergent mips/layers, helper masks
and partial waves. Native SDK DXC shaders execute through normal/reference/
AOT paths in the original one-mip fixture. Non-32-bit 1D/array
loads remain unsupported. Existing 3D loads, sampling, artifact ABI 8 and
argument layouts are unchanged; no bound/static descriptors or owned
D3D12 execution are added.

Heap-backed signed/unsigned i32 1D/array `Load` now uses
`createLoad1DI32`/`createLoad1DArrayI32` with the same shared matcher,
coordinate/mip/offset rules and widths one through four. Result and texel
scalar types must match; integer helpers and shared result narrowing
preserve exact bits without FP32 conversions or sample operands. Integer
runtime per-mip width, invalid mip and independent layer checks now match
FP32. Invalid accesses read zero; SPIR-V integer users share this bounds
correction without lowering changes.

Transforms check integer offsets, explicit mip/mask, narrowing, reflection,
image-only signature growth, cleanup and idempotence. Mixed scalar types,
non-32-bit texels, too-wide results, non-heap handles and dynamic/undefined/
poison offsets stay unsupported. Admission checks both scalar types in
every stage. Runtime tests verify exact signed/unsigned components,
per-mip width/layer bounds, invalid mips and false masks. Compiled
normal/reference compute tests distinguish mips 0/1/2, layers, X and
components with all result widths, signed offsets, bounds, wave sizes
4/8, five lanes, guards and repeats. High-bit/negative and adjacent
non-FP32-exact values prove exact-bit preservation. Fragment tests add
integer outputs, divergent mips/layers and helper masks. Native SDK DXC
plain/array `int4`/`uint4` shaders execute through normal/reference/AOT
paths in the original one-mip fixture. Existing FP32
loads, 3D loads, sampling, artifact ABI 8 and argument layouts are
unchanged; no bound/static descriptors or owned D3D12 execution are added.

Heap-backed FP32 2D/array `Load` now shares `isSupportedDXILLoad`
admission/lowering rather than a separate zero-offset-only fallback.
Paired `(X,Y)` or three-component `(X,Y,layer)` i32 coordinates, an i32
mip, constant signed XY offsets and scalar/vector results up to the
declared FP32 texel width (one through four) execute in any stage.
Wrapping adds affect only X/Y; layers stay separate.
`createLoad2D`/`createLoad2DArray` receive explicit mip, sample zero and
true mask without samplers/derivatives. Shared narrowing, reflection,
image-only signature growth, deferred handle cleanup and idempotence
apply to 2D as well. Malformed coordinates, padded three-component array
offsets, integer/non-FP32 texels, too-wide results, non-heap handles and
dynamic/undefined/poison or partial offsets reject. Native omitted
undefined/poison XY offsets normalize to zero; canonical offsets remain
strict. The legacy array unit now uses two spatial offset components.

The shared FP32 runtime checks both per-mip spatial extents and invalid
mips before fetching, with independent layer bounds; invalid accesses
return zero rather than aliasing another row/subresource. Existing SPIR-V
FP32 users share this bounds correction; lowering is unchanged.
Runtime tests cover rectangular extents, layers, invalid mips and masks.
Every-stage admission checks include each undefined/poison XY component.
Compiled normal/reference compute tests distinguish mips 0/1/2, X/Y,
layers/components, all result widths, offsets, bounds, waves 4/8, five
lanes, guards and repeats; fragment tests add divergent mips/layers,
both bounds axes, invalid layers/mips and helper masks. Native SDK DXC
plain/array shaders execute through normal/reference/AOT paths on one,
two and three real mips. The 5x3/2x1/1x1 chain retains two fixed layers
and checks exact negative quarter-valued FP32 bits, signed/omitted
offsets, first/last texels and every lower/upper X/Y/layer/mip bound,
with normal waves 4/8, five lanes, guards and repeat 2. Existing 1D/3D loads, sampling,
artifact ABI 8
and argument layouts are unchanged; no bound/static
descriptors or owned D3D12 execution are added.

Heap-backed signed/unsigned i32 2D/array `Load` now uses
`createLoad2DI32`/`createLoad2DArrayI32` with the same shared matcher,
coordinate/mip/offset rules and widths one through four. Matching
result/texel scalar types and shared narrowing preserve exact bits
without FP32 conversions; calls pass sample zero. Integer runtime
per-mip X/Y, invalid mip and independent layer checks now match FP32.
Invalid accesses read zero; SPIR-V integer users share this runtime
bounds correction without lowering changes.

Transforms test offsets, mip/sample/mask, narrowing, reflection, cleanup
and idempotence. Every-stage admission covers both scalar types and
each undefined/poison XY component. Runtime tests verify exact
signed/unsigned components, rectangular extents, layer bounds, invalid
mips and masks. Compiled normal/reference compute tests distinguish
rectangular mips, X/Y/layers/components, all result widths, offsets,
bounds, waves 4/8, five lanes, guards and repeats, including high-bit/
negative and adjacent non-FP32-exact values. Fragment array tests add
integer outputs, divergent mips/layers and helper masks. Native SDK DXC
plain/array `int4`/`uint4` shaders execute through normal/reference/AOT
paths on one, two and three real mips. The 5x3/2x1/1x1 chain retains
two fixed layers and checks exact integer bits, signed/omitted offsets,
first/last texels and every lower/upper X/Y/layer/mip bound, with normal
waves 4/8, five lanes, guards and repeat 2.
Mixed scalar types, non-32-bit texels, too-wide results,
non-heap handles and dynamic/undefined/poison or partial offsets reject.
Existing FP32 loads, 1D/3D loads, sampling, artifact ABI 8 and argument
layouts are unchanged; no bound/static descriptors or owned D3D12
execution are added.

Heap-backed FP32 `Texture2DMS::Load`/`Texture2DMSArray::Load` now use
`createLoad2D`/`createLoad2DArray` in any stage. Native opcode 66 raising
chooses `llvm.dx.resource.load.ms` for `dx.MSTexture`, preserving the
wire sample index instead of treating it as a mip. Shared admission
requires FP32 texels and matching scalar/vector results up to the
declared width (one through four), shape-matched i32 coordinates,
i32 samples and constant signed XY offsets. Wrapping adds affect X/Y
only; helpers receive separate layers, mip zero and the live sample.
No sampler or derivatives are needed; MS sampling remains unsupported.
The FP32 runtime rejects samples outside the descriptor count before
they alias another texel/row/layer; SPIR-V FP32 users share the correction.
Runtime tests cover counts 1/2/4, rectangular bounds, components, invalid
samples/mips and masks. Compiled normal/reference compute tests cover
four samples, all result widths, X/Y/layers/components, offsets, bounds,
waves 4/8, five lanes, guards and repeats. Fragment array tests add
divergent samples/layers and helper masks. Native SDK DXC FP32 shaders
pass import/raising and AOT compilation; integer MS execution is covered
below. Native omitted offsets normalize to zero;
canonical dynamic/undefined/poison or partial offsets remain rejected.
Status/aggregate native uses stay raw without duplicate loads.
Bound/static
descriptors and owned D3D12 execution remain open. Artifact ABI 8 and
argument layouts are unchanged.

Heap-backed signed/unsigned i32 MS `Load` now uses
`createLoad2DI32`/`createLoad2DArrayI32` under the same shared matcher.
Matching scalar types and result widths one through four preserve exact
bits without FP32 conversions. Calls pass mip zero, the live sample and
separate layers; wrapping adds affect only X/Y. Integer runtime sample
bounds now match FP32, preventing negative/upper samples from aliasing
another texel/row/layer. SPIR-V integer users share the runtime correction
without lowering changes. Runtime tests cover counts 1/2/4, exact
signed/unsigned components, rectangular bounds, invalid samples/mips and
masks. Compiled normal/reference compute tests distinguish four samples,
all result widths, X/Y/layers/components, offsets, bounds, waves 4/8,
five lanes, guards and repeats; high-bit/negative and adjacent
non-FP32-exact values test bit preservation. Fragment array tests add
integer outputs, divergent samples/layers and helper masks. Every-stage
admission now covers FP32/i32 and each undefined/poison XY component.
Mixed scalar types, non-32-bit texels, too-wide results, non-heap handles
and dynamic/undefined/poison or partial offsets remain rejected.
SDK DXC plain/array `int4`/`uint4` shaders pass import/raising and
normal/reference/AOT execution with runner MS YAML.
Native raising, FP32 MS/single-sample loads, sampling, artifact ABI 8 and
argument layouts are unchanged; bound/static descriptors and owned
D3D12 execution remain open.

`feme-run` now accepts `dimension: 2d-ms`/`2d-ms-array` and a positive
`sample-count` (default 1; non-MS dimensions require 1). The `ImageEntry`
schema is shared by `images` and `image-bindings`. MS extents require
nonzero X/Y without depth and MS arrays require positive physical
layers. Existing checked layout construction multiplies the row by
sample count, keeps each texel's samples contiguous and places layers
outside the slice. `SampleStride` is the element size for multiple
samples, otherwise zero. Row/slice/layer overflow and host allocation
limits are diagnosed before allocation. Single-sample defaults,
zero-fill, data copying and repeated-dispatch descriptor ownership are
unchanged; MS images require one mip.
SDK DXC plain/array FP32/SINT/UINT fixtures now execute through
normal/reference/object paths with samples 0/1/2/3, rows/layers/components,
signed/omitted offsets, negative/upper samples and layers, waves 4/8,
seven lanes, guards and repeats. Canonical tests add counts 1/2/8,
last-row/layer addressing, zero-filled samples and ten lanes. This is
CPU descriptor preparation, not a D3D12 MSAA-quality/support claim or
owned D3D12 descriptor materialization.

The shared runner image schema also accepts `mip-levels`, default 1,
in [1, 32]; MS dimensions require 1. Chains require nonzero extents.
Each image owns a vector of mip layouts alongside its byte buffer.
Checked row/slice/layer products and cumulative offsets follow the
shared image geometry's mip-major order, with all layers/depth slices
inside each level. Spatial extents and 3D depth halve/clamp to one;
physical array/cube layers remain fixed. The existing runner checks are
retained instead of calling the shared helper's unchecked arithmetic.
The shared image-layout helper additionally supports independently aligned
rows and slices for Windows storage preparation. Nonzero power-of-two
alignments default to one, preserving existing packed Vulkan/runner layouts.
Aligned slice pitches retain mip-major storage and align array/mip offsets;
3D depth still halves per mip. Callers must retain checked size bounds.
Two focused aligned-array/3D tests supplement existing packed-layout tests;
this prerequisite does not itself implement owned D3D12 texture resources.
The Windows frontend now uses it for checked uncompressed single-plane texture
storage and D3D mip/array subresource copies. Texture storage is excluded from
shader buffer/GPUVA resolution; texture shader views and sampling remain open.
Single-mip defaults, zero-fill and repeated-dispatch ownership are
preserved. Canonical all-path tests cover 1D/2D plain/array and 3D mips,
non-power-of-two geometry, mip-31 bounds, trailing zero-fill and cube
half-mip blending. Native SDK DXC FP32/SINT/UINT 2D/plain-array fixtures
also execute three mips with extents 5x3/2x1/1x1 and two fixed layers,
retaining one/two-mip regressions. Exact negative/fractional FP32 and
integer bits check signed/omitted offsets, first/last texels/components
and all lower/upper X/Y/layer/mip bounds, with normal waves 4/8, five
lanes, guards and repeat 2. Image-binding preparation is checked
separately, without bound-image execution. Native FP32/SINT/UINT
1D/plain-array and 3D load fixtures also execute three mips through all
three CPU paths. Widths 5/2/1 retain fixed layers; 3D extents
4x2x2/2x1x1/1x1x1 shrink depth. Signed offsets select first/last texels
and components. Invalid X/layers/mips and upper XYZ bounds read zero.
Exact integer bits, native raising, waves 4/8, five lanes, guards and
repeat 2 are checked; original one-mip checks remain. No lowering/
runtime implementation change was needed. CPU storage counts are not
D3D12 mip/format support; artifact ABI 8 and owned-device gaps are unchanged.

Heap-backed FP32 `Texture3D::Sample` now executes through `createSample3D`
in fragment stages. Shared admission/lowering requires default samplers,
three-component U/V/W coordinates, constant signed XYZ offsets and
scalar/vector results up to the declared texel width (at most four).
Existing 2D derivative synthesis supplies coarse U/V pairs and 1D
synthesis supplies W's pair. Calls pass all six derivatives in spatial
axis order, zero shader bias, `UseExplicitLod=false` and a negative-infinity
shader MinLod clamp: this is derivative-driven LOD, not an LOD-zero fallback.
Sampler-owned LOD behavior is unchanged.

Transforms check derivative/offset forwarding, narrowing, reflection,
image-only signature growth, handle cleanup and idempotence. Malformed
coordinates/offset widths, non-heap handles, comparison samplers,
out-of-texel-width results and dynamic/undefined/poison or partially
undefined offsets stay unsupported. Compiled fragment tests independently
vary signed U/V/W derivatives on both screen axes to select mips 0/1/2,
with signed XYZ offsets, all four result widths, helper-only lanes,
wave sizes 4/8, one/three quads, partial final waves, output guards, masks
and repeated prepared invocations. Native SDK DXC pixel shaders pass
import/raising; real shader-clamped variants remain unraised. Non-fragment
calls stay rejected, including normal/reference/AOT compute admission.
Native import is distinct from canonical CPU execution; no bound/static
descriptors or owned D3D12 execution are added. Non-32-bit DXIL 3D loading, existing
1D execution, explicit LOD, biased/comparison/gradient execution, SPIR-V
behavior, artifact ABI 8 and argument layouts are unchanged.

Heap-backed FP32 `Texture1D::Sample` and `Texture1DArray::Sample` now execute
through the same 1D helpers in fragment stages. Shared admission/lowering
requires default samplers, scalar U or `(U,layer)`, constant signed scalar
offsets and scalar/vector results up to the declared texel width (at most
four). `getOrSynthesizeSample1DDerivatives` supplies real coarse dU/dX and
dU/dY; the layer is excluded. Calls pass zero shader bias,
`UseExplicitLod=false` and a negative-infinity shader MinLod clamp, not an
LOD-zero approximation.

Transform tests verify exact U derivative/offset forwarding, separate
layers, narrowing, reflection, image-only signature growth, handle cleanup
and idempotence. Missing layers, dynamic/poison offsets and out-of-texel-width
results stay untouched. Admission tests reject dynamic/undefined/poison
offsets and non-fragment calls. Compiled fragment tests independently vary
positive/negative U derivatives on both screen axes to select mips 0/1/2,
with signed offsets, layers, all four result widths, helpers, partial
waves, guards and repeats. Native SDK DXC plain/array pixel shaders pass
import/raising; real shader-clamped variants remain unraised.
Normal/reference/AOT compute admission remains rejected. Non-32-bit DXIL 1D/array loading,
other ordinary shapes, explicit LOD, biased/comparison/gradient execution,
SPIR-V behavior, artifact ABI 8 and argument layouts are unchanged.
Native import, canonical CPU execution and owned D3D12 execution remain
distinct; bound/static descriptor materialization is not added.

FP32 DXIL `SampleGrad` now has checked opcode-63 import/raising against
LLVM's existing forward lowering, with bounded 1D/2D/3D/cube (including array)
CPU execution. Scalar/vector FP32 texels up to four components and default
samplers cover 1D/array, 2D/array, 3D and cube/array import.
Canonical operands preserve coordinates/layers, dP/dX,
dP/dY, signed/dynamic spatial offsets and optional real MinLod clamps.
Gradient width excludes the array layer; cubes retain three raw-direction
components. Undefined/poison clamps select the plain intrinsic; zero and
dynamic clamps remain clamped. Shared bias/gradient guards validate all
operand types, the complete four-FP32-plus-status return and every result
use before adding a sample. Status/aggregate/out-of-width uses, malformed
calls, comparison samplers, half/integer texels and nonzero/dynamic unused
gradient/offset slots stay unraised without another read.
Seven-shape LLVM roundtrips, raw guards, idempotence and native SDK DXC
plain/clamped import pass. Heap-backed FP32 1D/2D/3D/cube gradient sampling
(including arrays) executes with default samplers, shape-matched coordinates/
gradients and optional shader clamps. Scalar/vector results may use up to
the declared texel width (at most four). 1D/2D/3D support constant signed spatial
offsets; cube offsets must be unused zero/undef/poison scalars. Supplied
gradients drive LOD in any stage without synthesized derivatives or an
LOD-zero approximation. Array elements remain coordinate-only, excluded
from scalar U, two-component U/V or three-component raw-direction gradients.
3D uses three-component U/V/W coordinates, dP/dX, dP/dY and signed XYZ offsets.
1D supplies scalar dU/dX and dU/dY and a constant signed scalar offset to
the existing plain/array 1D sampling helpers with zero shader bias.
Six supplied cube direction derivatives use the existing cube projection/
LOD helpers with zero shader bias and a separate cube-array element.
Six supplied 3D spatial derivatives use the existing volume LOD/sampling
helpers with zero shader bias. Fragment tests isolate each U/V/W derivative
on both screen axes; compute tests select divergent mips using only negative
dW/dY and independently clamp them.
Compiled fragment and normal/reference compute tests verify divergent
multi-mip/face/element selection and clamps; single-mip runner tests cover
normal, reference and AOT dispatch, components, partial waves and repeats.
Actual SDK DXC SM6.6 heap-backed 2D/plain-array and 3D gradient shaders
also execute three real rectangular mips through normal waves 4/8,
reference and ARM64 AOT-object paths. Live U/dX, negative V/dY and
3D W/dX distinguish gradient-derived mips 0/1/2. Shader MinLod floors
0.5/1.5 check exact FP32-bit half-mip blends; independent plain-gradient
samples check sampler MinLod=MaxLod=1. Signed/omitted XY/XYZ offsets,
fixed array layers, shrinking depth, distinct components, five lanes,
guards and repeat 2 are covered. Native import/raising checks plain/
clamped calls and offset/clamp forwarding. Native 1D/plain-array and
cube/plain-array gradient shaders also execute three real mips through
the same CPU paths. Scalar 1D gradients/offsets and negative U/dY
distinguish mips 0/1/2 and RGBA components/layers. Scalar cube texels/
results check all faces/elements and face-local tangent projection on
both screen axes; joint direction/gradient scaling by one/two preserves
the projected footprint. Exact-bit shader half-mip blends and sampler
clamps at mip 1 pass with five/thirteen lanes, guards and repeat 2.
Native gradient execution evidence now spans all seven raised shapes.
All seven raised shapes now have bounded CPU execution; malformed or non-heap gradient calls remain explicitly
rejected. Existing biased/comparison execution and SPIR-V gradient handling
are unchanged. No descriptor materialization or owned-device execution is added.

The runner's cube YAML preparation now uses six physical face layers for
`dimension: cube`; `cube-array` requires an explicit positive multiple of
six in `array-layers` (12 means two cubes). Faces must have nonzero square
extents. Checked subresource-size multiplication rejects overflow before
allocation; sizes exceeding the host vector's allocation limit are also
rejected explicitly. This is heap preparation for the runner, not D3D descriptor
materialization or owned-device execution.

This checks declared binding identity, root SRV/UAV resource kinds and
native heap flags and static sampler modes, not descriptor contents, table
materialization, full resource-kind/counter compatibility or root-descriptor
promises. It does not admit otherwise unsupported heap resource operations.
The inferred mode does not perform root-mode validation; ordinary sampling
and supported scalar FP32 level-zero comparison access may now reach the
bound-descriptor error instead of an unraised-op error.

That parameter's register/space selects the cbuffer, and its full DWORD
count sets `RootConstantSize` reflection. Reads must fit both the shader's
declared cbuffer and the parameter, even if the host supplies extra bytes.
Reflection uses the selected parameter's full span and register/space even
when optimization removes all cbuffer reads or no cbuffer handle is present.
`ResourceInfo::fromModule` merges existing heap usage with the validated
explicit selection contract, or creates root-only reflection when no
use-based resource metadata exists. This shared reader keeps normal,
reference and AOT reflection consistent without adding unused function
parameters or changing shader argument layouts. Other heap flags, indices
and range assignments are preserved. Unused parameters do not require
dereferencing supplied root bytes; the existing short/empty-input policy
is unchanged.
The inline block starts at byte zero regardless of preceding descriptor
parameters; it contains constants only, not serialized descriptor/table
arguments. Cbuffer arrays, other bindings and descriptor-backed CBVs are
not promoted. Finite descriptor-backed CBVs instead normalize into their own
CBV register namespace in the shared resource heap, preserving independently
numbered SRV/UAV registers. Each homogeneous 128-bit row lowers into
16/32/64-bit component reads bounded by both its declared element and the
runtime descriptor; dynamic array indices cannot borrow a neighboring
descriptor, and invalid row/component accesses read zero. The selected
explicit or sole inferred inline binding remains on its existing root path.
Compiler-generated
`!feme.cpu.rootconstantbinding` metadata records space/register/byte size,
is validated during admission, and survives function replacement so normal,
reference and mixed heap/root lowering share the same selection.

The DXIL/DXBC frontend now preserves container RTS0 bytes on canonical
shader entries after metadata raising; existing per-entry root metadata
takes precedence. This shares extraction with root-plan inspection and
retains owned bytes instead of container pointers. The opt-in mode is
verified on real DXC and original FXC inputs and native AOT output, with no
artifact ABI change. The inferred default is intentionally unchanged.
Artifact ABI v9 admits the separate CBV namespace and rejects older artifact
versions rather than interpreting CBVs as SRVs or UAVs. Multi-CBV, dynamic
array/row, wide component and partial/short descriptor reads have normal,
scalar-reference and native AOT tests. Multiple inline parameters, general
descriptor preparation and full shader/root compatibility remain outside
this subset.

The block is untyped bytes on the ABI side. Accesses into it keep the
layout the source model already fixed (HLSL `cbuffer` packing rules for
DXIL, the `Offset` decorations the SPIR-V importer preserves), so FeMe
neither imposes nor validates a layout: a host that fills the block with a
struct whose layout disagrees with the shader's gets wrong answers, exactly
as it would on a GPU. `ResourceInfo` reports the full byte span the shader
can read. `JITEngine::dispatch()` and the runtime dispatch API reject a null
or undersized block before scheduling any group. The direct entry-symbol
escape hatch retains robust behavior: root-constant accesses outside
`RootConstantSize` read zero through the shared root-row lowering used by
normal and scalar-reference execution.

#### Limitations, and how this compares to GPU APIs

One block is a real restriction, and a deliberate one for v1. Against the
two APIs FeMe imports from:

| Capability | D3D12 | Vulkan | FeMe CPU v1 |
|---|---|---|---|
| Inline constants | Root constants, any number of `bN` entries, sharing a 64-DWORD root signature budget | One push constant block per pipeline, ≥128 bytes guaranteed | One block, whichever single binding the shader declares |
| Per-stage constants | Per-stage visibility flags on each entry | Per-stage ranges within the one block | Compute only, so one block |
| Root descriptors (a CBV/SRV/UAV bound as a raw address) | Yes | Buffer device address, inline uniform blocks | None — everything else is a heap descriptor |
| Descriptor tables / sets | Yes | Yes | Finite ranges, emulated in the dynamic heap |
| Static / immutable samplers | Yes | Yes | None |
| Size limit | 64 DWORDs of root signature, shared with everything else in it | Device `maxPushConstantsSize` | None imposed |

Two directions of divergence matter:

- **FeMe is more restrictive** in that only one binding is supplied through
  the inline root-constant block. A second, distinct constant buffer
  (`b1`, or `b0` in another space) remains an unsupported register-bound
  resource today (constant-buffer resource lowering through the dynamic
  descriptor heap does not exist yet -- see "Resource Model"); the host
  cannot promote several arbitrary bindings into separate inline blocks.
  Shaders that keep all their heap indices in one root-constant struct —
  the common bindless style, and the one both APIs' documentation
  recommends — avoid this restriction entirely, since R25 no longer cares
  which single binding that struct happens to use.
- **FeMe is more permissive** about size, because there is no register file
  to spend: the block is ordinary memory, and dynamically indexing it is
  fine. A shader that relies on that will not port back to either GPU API,
  so FeMe warns when the block a shader reads exceeds 256 bytes (D3D12's
  64-DWORD budget, and comfortably above Vulkan's guaranteed minimum). The
  warning is about portability, not correctness, and is suppressible.

Lifting the restriction later does not change anything described here: the
ABI's single `RootConstants`/`RootConstantSize` pair becomes an array
indexed by the order `ResourceInfo` reports, and the pass that today
matches one register binding matches several. It is deferred because no
motivating shader needs it, and because every additional block is another
thing a host must get right for a dispatch to mean anything.

### Resource usage discovery

The host needs both dynamic-heap usage and the emulated binding layout. FeMe
emits a named metadata node (`!feme.cpu.resources`) recording the root
constant block's size, whether the sampler heap is used, the statically known
logical dynamic heap indices, each heap's reserved-prefix size, and one map
entry per bound range. A map entry contains the source binding identity,
resource/sampler heap selection, resource class, declared range length, and
assigned prefix base. `feme::cpu::ResourceInfo::fromModule` reads it back
while the module is in memory.

LLVM metadata is not an object-file ABI. Before AOT codegen, FeMe also emits
a versioned, read-only data symbol named `feme_cpu_info_<entry>`, containing
the ABI version, resolved wave size, thread-group dimensions, groupshared
size and alignment, required root-constant span, heap-use flags and reserved
prefix sizes, followed by counted tails for the statically known logical
heap indices and bound-range map. An AOT host reads this symbol through
`ResourceInfo`; the JIT builds the same information directly from the
module. `ResourceInfo` reports the same fields either way, so a host is never
told less because it chose the object-file path — which is the only reason
the symbol exists. Adding the map requires a new artifact-info version;
readers continue to accept the previous dynamic-only version with zero
prefix sizes and an empty map.

## Kernel ABI

One exported symbol per entry point, with a `feme_cpu_entry_` name prefix
and a single argument:

```c
typedef struct {
  const FemeDescriptor *ResourceHeap;         // the resource descriptor heap
  uint32_t ResourceHeapCount;
  const FemeImageDescriptor *ImageHeap;       // the image descriptor heap
  uint32_t ImageHeapCount;
  const FemeSamplerDescriptor *SamplerHeap;   // the sampler descriptor heap
  uint32_t SamplerHeapCount;
  const void *RootConstants;                 // root constant block, or null
  uint32_t RootConstantSize;
  const FemeBoundResourceRange *BoundRanges; // graphics unbounded ranges
  uint32_t BoundRangeCount;
} FemeShaderResources;

typedef struct {
  FemeShaderResources Resources;       // shared with graphics stage ABIs
  uint32_t GroupID[3];                 // this dispatch item
  uint32_t GroupCount[3];              // full dispatch size
  void    *GroupShared;                // group-shared storage, or null
  const FemeExecutionGuard *ExecutionGuard;  // cooperative execution
  const FemeBoundResourceRange *BoundRanges; // compute unbounded ranges
  uint32_t BoundRangeCount;
  const FemeRayContext *RayContext;    // inline ray queries, or null
} FemeDispatchArgs;

void feme_cpu_entry_<name>(const FemeDispatchArgs *Args);
```

Everything the shader can ask about its position derives from `GroupID`,
`GroupCount`, and the wave loop index, so the ABI does not change with `W`,
with the shader's resource usage, or between the JIT and object-file paths.
The heaps in this low-level ABI are always physical, already-normalized
heaps; binding identities never cross the entry-point boundary. `W`, the
thread group dimensions and the heap-prefix maps are baked into or reported
alongside the compiled code.

Status (roadmap R29): `FemeShaderResources` -- previously a graphics-only
struct -- is now the resource block embedded in `FemeDispatchArgs` itself
(see FeMeGraphicsDesign.md's "Relationship to the compute ABI"), gaining an
image heap and a `FemeSamplerDescriptor`-typed sampler heap in the same
change. This is a deliberate ABI break: a `FemeDispatchArgs`-shaped argument
block compiled before this milestone no longer matches this layout, and an
artifact built against the old layout must be recompiled.

`BoundRanges`/`BoundRangeCount` took the two reserved slots without changing
the size (WARPRoadmap.md's "W3 cleanup part A"). Graphics stages that enable
`feme.cpu.unbounded_bindings` read their reflected bound ranges from them,
and are null otherwise. Compute stages read `FemeDispatchArgs::BoundRanges`
instead.

`RayContext` took the last reserved slot (see "Ray tracing"); ray-tracing
stages use their own `FemeRayStageArgs` instead of this struct. The vertex,
mesh and task argument structs also took a reserved pointer for a
`RayContext`. `FemeFragmentArgs` had none left, so it appends one. The
domain and geometry argument structs take one of their reserved words for
it, the patch argument struct one of its three, and
`FemePatchConstantArgs` appends one. The graphics executor copies
`DispatchResources::RayContext` into all of them.

## JIT Flow

The `JITEngine` **owns dispatch management**. It is not a "compile and hand
back a function pointer" API: it owns the compiled code, the thread pool the
groups run on, the group loop, and the marshalling of the dispatch arguments
described above. A host asks it to run a dispatch; how that dispatch is cut
into groups, which thread runs which group, and how the ABI struct is filled
in are all FeMe's business. That keeps the ABI an implementation detail
rather than a contract every embedder has to re-implement correctly, and it
makes `feme-run` (and therefore the end-to-end tests) a thin shell over the
same code path a real host uses.

```c++
namespace feme::cpu {

struct JITOptions {
  unsigned WaveSize = 0;             // 0 = resolve from the shader, else host
  std::string EntryPoint;            // empty = the module's only entry point
  llvm::CodeGenOptLevel OptLevel = llvm::CodeGenOptLevel::Default;
  bool EnableRobustness = true;
  unsigned NumThreads = 0;           // 0 = hardware concurrency
};

/// One finite traditional binding range supplied for a dispatch. Binding is
/// matched against ResourceInfo; Descriptors contains the range's elements.
struct BoundDescriptorRange {
  SourceBinding Binding;
  llvm::ArrayRef<FemeDescriptor> Descriptors;
};

/// The resources a dispatch runs against. Dynamic heaps and descriptors are
/// owned by the caller and must remain alive until this dispatch call returns.
struct DispatchResources {
  // Logical native-dynamic heaps; JITEngine appends these after any reserved
  // prefixes before calling the compiled entry point.
  llvm::ArrayRef<FemeDescriptor> ResourceHeap;
  llvm::ArrayRef<FemeImageDescriptor> ImageHeap;
  llvm::ArrayRef<FemeSamplerDescriptor> SamplerHeap;
  llvm::ArrayRef<BoundDescriptorRange> BoundRanges;
  llvm::ArrayRef<uint8_t> RootConstants;
};

/// Owns an ORC LLJIT instance, the compiled shader in it, and the execution
/// of dispatches against it. One per compiled shader; safe to use from
/// multiple threads to dispatch, per FeMe's no-global-state rule (see
/// Design.md).
class JITEngine {
public:
  static llvm::Expected<std::unique_ptr<JITEngine>>
  create(Context &Ctx, feme::Module M, const JITOptions &Opts);

  /// What the shader needs from the host: root constant size, heap use,
  /// emulated binding map, and resolved execution shape.
  const ResourceInfo &getResourceInfo() const;

  /// Runs the whole dispatch to completion: schedules every group across the
  /// engine's thread pool, fills in FemeDispatchArgs per group, and joins.
  llvm::Error dispatch(const DispatchResources &Resources,
                       std::array<uint32_t, 3> GroupCount) const;
};

} // namespace feme::cpu
```

`SourceBinding` preserves the input model and its binding coordinates (DXIL
register class/register/space or SPIR-V descriptor set/binding), so unrelated
namespaces cannot collide. `dispatch()` validates that every supplied
`BoundDescriptorRange` appears in `ResourceInfo`, rejects duplicate or
oversized ranges, zero-fills omitted or short ranges, and materializes
prefixed heaps only when a prefix is nonempty. Unknown bindings are errors
because silently ignoring a host typo is harder to diagnose than an unbound
shader slot. This materialization is per-dispatch state and does not mutate
the engine, preserving concurrent dispatches and keeping recompilation out of
rebinding.

Notes and constraints:

- **ORC, not MCJIT**: `llvm::orc::LLJIT` with a `ThreadSafeModule`, which is
  the supported path and already thread-safe in the way FeMe needs.
- **COFF allocation admission**: `CompiledStage::create` optionally accepts a
  COFF memory-manager factory. This preserves the existing RuntimeDyld object
  linker and its COFF object-flag/automatic-symbol-claim settings; clients
  without a factory retain LLVM's default linker selection. Supplying this
  override for a non-COFF target returns an explicit error. LLJIT construction,
  a null manager factory and RuntimeDyld code/data/common-symbol allocation
  failures propagate recoverable errors rather than terminating or dereferencing
  null. WARP uses this boundary to pre-admit fixed manager/mapper storage and
  actual Windows allocation-granularity-rounded code/data mappings plus tracking
  nodes against its shared ledger. Mapped allowances remain until OS release;
  cleanup errors are diagnosed and retain their charges. This does not account
  for all LLVM/ORC bookkeeping or compilation construction scratch and does not
  change the allocation policy of other CPU clients.
- **Target initialization** (`InitializeNativeTarget`, `...AsmPrinter`) is
  process-global and idempotent; FeMe wraps it in a `llvm::call_once` inside
  `Context` construction rather than requiring callers to do it, keeping the
  "no global mutable state *of FeMe's own*" property honest about the one
  piece of LLVM that genuinely is global.
- **Runtime helpers**: referenced resource helpers are linked from the
  `libFeMeRuntimeCPU` bitcode module, internalized and optimized with the
  shader. Any residual C ABI symbols are resolved from an explicitly
  populated symbol map, not from the host process's dynamic symbol table —
  an embedded driver must not have shader code reaching arbitrary host
  symbols.
- **Dispatch parallelism**: `dispatch()` runs groups across an
  `llvm::DefaultThreadPool` owned by the engine (or the calling thread when
  `NumThreads == 1`). Groups are independent by definition, so this needs no
  synchronization beyond the join. The pool belongs to the engine rather
  than to `Context` so that two shaders compiled from one context do not
  contend for one pool, and so that engine destruction is the only join
  point that matters.
  The shared `dispatchGroups` scheduler also accepts a nonzero group-ID
  base and a borrowed pool for API runtimes. It partitions the grid into
  at most one task per worker, with separate reusable groupshared scratch
  per task, rather than queueing one task per group. Zero-sized grids do
  nothing, single groups use the calling thread, and an unrepresentable
  group-count product returns an error. Every task joins before borrowed
  descriptor/push-constant state can expire; invocation errors propagate
  after joining. Vulkan uses a device-owned pool capped at four workers,
  shared across that device's queues and destroyed after they drain.
  Reference stages are the exception to independent entry execution: their
  scalar builtin lowering stores the current group/thread IDs in module
  globals. `CompiledStage::invokeGroup` holds a per-stage lock across the
  reference entry call, protecting both parallel groups and concurrent host
  dispatches. Distinct reference stages retain independent locks; normal
  SIMD stages have no such lock or serialization.
- **Concurrent dispatches**: `dispatch()` is `const`; each call owns its
  prepared resources, so a host may run several dispatches concurrently
  against different descriptor heaps. Whether *those* dispatches conflict on
  the resources they were handed is the host's problem, exactly as on a GPU.
  Each invocation uses its own `llvm::ThreadPoolTaskGroup` and waits only for
  that group; it never waits for unrelated work already queued on the
  engine's shared pool.
- **Caching**: an `ObjectCache` can be attached so a host can persist
  compiled shaders; the cache key must include the wave size, opt level and
  robustness setting, not just the input hash.
- **Deviation (milestone 11's implementation)**: the shipped type is
  `feme::cpu::BoundResourceBinding` (feme/include/feme/Target/CPU/
  ResourceHeap.h) -- now `{Space, BaseRegister, Descriptors, Namespace}` --
  rather than the `SourceBinding`/`BoundDescriptorRange` pair sketched
  above. W2(a) preserves distinct DXIL SRV/UAV register namespaces,
  including equal register numbers in one space. Roadmap R30 added the image
  and sampler counterparts -- `BoundImageBinding`/`BoundSamplerBinding` and
  `materializeImageHeap`/`materializeSamplerHeap` -- so that a bound
  sampled image or sampler lands in the image or sampler heap rather than
  the buffer-oriented resource heap; all three share one class-filtered
  helper, and a range only ever fills the heap its `BoundResourceClass`
  names. `materializeResourceHeap`
  matches each `ResourceInfo::BoundRanges` entry by namespace/space/register
  and zero-fills an unmatched or short range. Unqualified bindings retain
  their old behavior only when the reflected identity has one namespace.
  `validateBoundResourceBindings` rejects ambiguous unqualified bindings,
  invalid namespaces, duplicate qualified bindings and qualified bindings
  without a matching declaration. JIT dispatch returns these errors before
  preparation or execution. Low-level `materializeResourceHeap` and prepared
  stage constructors require validated bindings and report contract failures
  through LLVM's `cantFail`; callers needing recoverable errors should call
  the validator first. Exact qualified matches take precedence over an
  unqualified fallback. Legacy unmatched unqualified inputs and excess
  descriptors retain their previous ignored/truncated behavior.

  The shared host-side `BoundImageBinding` now also carries `Namespace`.
  `materializeImageHeap` uses the same exact-match/fallback mechanism, and
  `validateBoundImageBindings` reuses class-filtered validation, admitting only
  SRV/UAV qualification. Same-space/register SRV and UAV image arrays remain
  independent; ambiguous unqualified inputs, duplicates, unmatched qualified
  inputs and CBV/unknown qualification are rejected. JIT dispatch propagates
  these errors before preparation; low-level callers must validate first.
  Existing unambiguous unqualified inputs, including Vulkan's bindings, retain
  their behavior. DXIL image/sampler normalization and image namespace
  serialization now supply this identity end-to-end. Windows bridge 6 prepares
  checked borrowed image/mip-layout and sampler PODs into these separate heaps;
  owned finite texture SRV/UAVs now resolve live mip/layer geometry into these PODs.
  Submission-local layout banks keep recording identities separate from borrowed
  execution pointers. Owned sampler tables now populate an independent array;
  scalar static sampler state is copied from native roots into recordings.
  Native 2D-array/3D UAV execution checks selected stores/loads and complete
  subresource readback. Single-mip 3D storage views keep the full reported mip
  depth and a separate `FirstDepthSlice` coordinate origin. Artifact ABI 13
  consumes image-descriptor reserved headroom for this origin; shared loads,
  stores and atomics bound the resulting physical slice by the original depth.
  Reference WARP's tested in-resource compute access is not clipped by WSize;
  view construction still validates FirstW/WSize against the selected mip.
  Complete operation/format coverage remains open.
  DXIL full-texel stores use the existing masked image-store
  helpers for writable non-ROV FP32/i32 1D/array, 2D/array and 3D handles.
  Direct3D SRV descriptors
  set `FEME_IMAGE_LOAD_SWIZZLE`, opting addressed loads into component mapping.
  Ordinary Vulkan storage-image reads leave this bit clear and remain unmapped.
  OOB loads still return zero before mapping, including constant-one channels.

  Direct3D typed UAVs additionally set `FEME_IMAGE_OOB_FORMAT_DEFAULTS`.
  Active OOB loads return zero for stored channels and format-default missing
  channels (including alpha one for R/RG formats), reusing border-format
  expansion. Null descriptors and inactive lanes still return all-zero.
  Artifact ABI 14 invalidates cached helpers that lack this opt-in.
  Vulkan descriptors and SRVs leave it clear, preserving their existing
  all-zero OOB convention. Native R8/R16/RGBA8/RGBA16 UINT/SINT execution
  covers saturation, default channels, nulls and complete subresource guards.

  Direct3D SRVs set `FEME_IMAGE_D3D_BORDER_CONVERSION`. Border samples first
  expand format-default missing channels, then RGBA8 UNORM alone quantizes
  the remaining colors to UNORM8. Reference WARP preserves FP32 border
  colors for R8 UNORM, R16/RGBA16 FLOAT and RGBA8 sRGB; sRGB borders are
  already linear. Shared 2D/3D fetches apply the opt-in before SRV mapping.
  Vulkan descriptors leave it clear and retain their existing border behavior.
  Artifact ABI 15 invalidates cached helpers without this conversion.

  Storage-image integer stores can opt into
  `FEME_IMAGE_SATURATE_INTEGER_STORES`. All image dimensions reuse the same
  narrow typed-texel packer as buffers: 8-/16-bit UINT/SINT channels saturate
  only with this bit set. Vulkan descriptors leave it clear and retain
  truncation. Masking, coordinate checks and physical bounds precede conversion.
  Native UAV preparation sets this bit; the shared flag does not itself prove
  the remaining native narrow-format execution matrix.

  DXIL normalization publishes six-field ranges in
  `!feme.cpu.bound_resources.v2`; legacy/SPIR-V five-field
  `!feme.cpu.bound_resources` remains readable with the shared/unspecified
  namespace. Physical slots are assigned by space, register and namespace
  within each class, and native dynamic indices are shifted by that class's
  complete prefix.
  Conflicting declarations are isolated within a namespace; zero/UINT32_MAX
  unbounded ranges and an overflowing combined prefix remain unnormalized
  for admission to reject.

  Artifact ABI **12** retains the sixth namespace field added in version 8
  and admits SRV/UAV image ranges. Earlier objects must be recompiled; parsing
  still rejects unknown namespaces, CBV image namespaces and any qualified
  sampler namespace. Shader argument ABI layouts and Windows bridge 4 are
  unchanged. Shared identity now supports finite owned texture SRV preparation;
  it does not establish complete descriptor or image-resource promises.
- **Object-file path**: the same helper-bitcode link and optimization
  pipeline minus the JIT, through
  `feme::TargetMachineBackend` with the host triple, producing a relocatable
  object containing its referenced helpers and the versioned artifact-info
  symbol. A host taking that path schedules groups itself; the runtime
  support library ships the same group loop so it does not have to. This is
  what makes `--target=<host-triple>` work as an ordinary FeMe target.
- **Escape hatch**: a host that genuinely wants to schedule groups itself
  can ask the engine for the entry symbol and the resolved ABI description.
  This is deliberately the secondary interface — it exists so that owning
  dispatch does not *preclude* a driver-style embedder, not because the
  common path needs it.

## Runtime Support Library

A small support library (`libFeMeRuntimeCPU`) with linkable LLVM bitcode for
shader helpers and a C ABI for host-side dispatch, containing only what
cannot reasonably be emitted directly by the transforms:

- Descriptor lookup, robustness checks, and typed-buffer format pack/unpack
  for every supported format. Only referenced helper definitions are linked
  into a compiled shader module.
- Atomic helpers for formats needing read-modify-write conversion.
- The host-side dispatch loop, so the object-file path has a usable
  `main`-adjacent entry point without every embedder rewriting it.

Each helper keeps its canonical dotted `feme.cpu.resource.*`/`feme.cpu.rt.*`
name via a GNU `asm` label (a dotted name is not a valid C identifier). On
Mach-O hosts, Clang spells an `asm`-labeled symbol's LLVM IR name with a
leading `'\1'` (SOH) byte that tells the AsmPrinter to skip the platform's
usual global-symbol mangling; since that byte is part of the `GlobalValue`'s
actual name, `feme::cpu::JITEngine` strips it from every global in the
parsed runtime module before linking it in, so its names always line up
with the plain canonical names `feme::cpu::ResourceCalls` declares,
regardless of host object format.

It deliberately does **not** contain a math library: `llvm.sin` and friends
lower through the host's normal vector-math handling.

Roadmap H8v added the first genuine multi-threaded read-modify-write
helpers (`feme.cpu.image.atomic.*.2d.i32`, backing a storage-image atomic;
`Executor.cpp` dispatches shader invocations across real host threads, so
these use real `__atomic_fetch_*`/`__atomic_compare_exchange_n` builtins
with `__ATOMIC_SEQ_CST` ordering, not a plain load-modify-store). On an
AArch64 host, an unqualified `__atomic_fetch_add`/etc. compiles by default
to a call to an out-of-line `__aarch64_ldadd4_acq_rel`-style libgcc/
compiler-rt helper (resolved via IFUNC at ordinary static-link time) rather
than an inline LDADD/CAS instruction -- unresolvable by this bitcode's own
ORC JIT, which links against no such runtime library. `FeMeRuntimeCPU.c`'s
own bitcode-compile step (`feme/runtime/CPU/CMakeLists.txt`) now passes
`-mno-outline-atomics` when the host is AArch64 to force inline atomic
instructions instead.

## Cooperative matrices

A SPIR-V subgroup-scope cooperative matrix is one wave-uniform LLVM vector
`<R*C x T>` that holds the whole matrix in row-major order. Every lane holds
the same value, so element-wise arithmetic on it stays unwidened. The
per-invocation view that SPIR-V exposes splits the elements across lanes:
`OpCooperativeMatrixLengthKHR` is `R*C / SubgroupSize`, and invocation `l`'s
element `i` is vector index `i * SubgroupSize + l`. R*C must therefore be a
multiple of every wave width the pipeline may use (`MaxWaveSize`, 128).

The wave width is only chosen by `feme::cpu::SIMDizePass`, so SPIR-V to LLVM
emits `feme.coopmat.*` calls for the operations that depend on it, and
SIMDize resolves them (`FunctionWidener::widenCoopMatCall`):

- `length`, `extract` and `insert` become constants, a per-lane index
  computation and a `shufflevector` or `insertelement` chain.
- `splat` of a divergent scalar shuffles the widened scalar, so element k
  takes lane `k % W`'s value.
- A whole-matrix `load` or `store` from workgroup or physical-pointer memory
  calls `feme.cpu.rt.coopmat.copy`. The helper copies between memory and a
  packed row-major entry-block alloca, and the whole vector is then loaded
  from that alloca (or stored to it first). Element (r, c) is at
  `r * stride + c * size` in row-major layout and at `c * stride + r * size`
  in column-major layout. A single `<R*C>` masked gather or scatter would be
  simpler, but X86 instruction selection of one takes about 12 seconds for
  1024 half elements and does not finish for 768.
- SPIR-V requires a uniform pointer and stride. SIMDize reads them from the
  first active lane, and the copy runs if any lane is active.
- A workgroup copy is bounded to the groupshared array it addresses: the
  helper takes that array's byte range, loads 0 for elements outside it and
  skips storing them. CTS shaders load unused operands at offsets past the
  end of small workgroup arrays, which otherwise faulted.
- Descriptor-buffer loads and stores are expanded per element, with the
  ordinary bounds checks.
- `feme.coopmat.var` is a Function- or Private-storage matrix variable. It
  stays one uniform alloca.

`OpCooperativeMatrixMulAddKHR` calls `feme.cpu.rt.coopmat.muladd`. It passes
the four packed operands and the component-type codes, so one helper covers
every float and integer combination. Maintenance1 conversions and
transposes are shuffles of the uniform vector.

`OpCooperativeMatrixReduceEXT` stores the matrix into an entry-block scratch
alloca and combines it as a pairwise tree. Each tree level is a runtime loop
that combines member k with member k + s through scalar loads, a call of the
combine function and a scalar store. A final loop gathers each group's result
into a second alloca, which is loaded whole. The specification leaves the
combine order implementation-defined. Two simpler forms failed:

- A left-to-right chain lost too much bf16 precision over 2304 elements to
  pass CTS.
- Unrolled extracts became whole-vector shuffles that X86 codegen never
  finished. Dynamic extracts on the vector made X86 allocate a whole-vector
  stack temporary per access, which overflowed the stack.

The per-element-operation function may take per-invocation operands, so it
runs in a loop over each invocation's own elements.

`feme::cpu::LinearizePass` no longer guards a divisor that cannot trap, such
as a nonzero constant. The guard's `select` made a uniform cooperative
matrix divisor look divergent.


## Ray tracing

Ray tracing has one shader-side contract for both API frontends. The DXIL
and SPIR-V importers raise their ray operations into the canonical
`feme.ray.*` calls (`feme/include/feme/Transforms/CPU/RayCalls.h`).
`feme::cpu::RayLoweringPass` lowers them, and the executor in
`feme/include/feme/RayTracing/Executor.h` runs the result on the shared
`FeMeRayTracing` engine. The execution model is RT-D2:

- Inline ray queries run in compute, graphics and ray-tracing stages at the
  stage's wave width. Each lane has its own query state, and SIMDization emits
  per-lane scalar host calls. Query state up to `FemeRayQueryStorageLimit`
  (256 KiB per wave) is a stack allocation. In compute, task and mesh stages,
  larger state (up to 16 MiB per wave) instead arrives through a trailing
  `ray_query_storage` wave-body parameter. The entry wrapper carves it out of
  the host's per-group buffer: one region shared by every wave when waves run
  to completion one after another, or one region per wave when a barrier
  interleaves them. Other stages still diagnose state above the limit.
- The entry wrapper places a barrier context larger than 64 KiB per group
  (spilled registers and private allocations of every wave) in the same
  per-group buffer instead of on the worker thread's stack. A private
  allocation whose address is used after a barrier always uses the
  continuation lowering, which moves the allocation into the per-wave
  context. The wrapper records the bytes it uses past the groupshared layout
  in `!feme.cpu.group_scratch`, and `addEntryWrapperGroupScratch` folds them
  into the artifact's `GroupSharedSize`, which every host already allocates.
- Ray-tracing pipeline stages compile at wave width 1. `TraceRay` and
  `CallShader` recurse on the native stack. The pipeline's maximum
  recursion depth and a checked stack budget bound the recursion.

FeMeGraphicsDesign.md's "Ray-tracing stage model" still describes the
continuation-frame alternative. That remains a possible later optimization,
not the current ABI.

### Acceleration-structure handles

An acceleration structure is an opaque `i64` address in IR. The host
resolves it through the `feme::rt::AddressResolver` the frontend supplies.
Both APIs produce this form:

- **D3D12.** An SRV of kind `RAYTRACING_ACCELERATION_STRUCTURE` or a root SRV
  yields the structure's GPU virtual address. The importer loads it from the
  descriptor or root argument and passes it through unchanged. Op raising
  types the SRV handle as `target("dx.RawBuffer",
  %feme.dx.RTAccelerationStructure, 0, 0)`, a read-only buffer of one
  `{ i64 }` element, and loads the address with `load.rawbuffer.i64` at
  offset 0. Root binding planning reports such a binding as `BufferKind` 3,
  so a WARP-style frontend binds an 8-byte buffer holding the address.
- **Vulkan.** An `ACCELERATION_STRUCTURE_KHR` descriptor yields the
  structure's device address. `OpConvertUToAccelerationStructureKHR` is the
  identity on the `i64`.

Zero or an unresolvable address traverses nothing.

### Canonical calls

All raised calls are scalar and describe one invocation. Operands that the
table marks as constant must be compile-time constants.

| Call | Signature | Meaning |
| --- | --- | --- |
| `feme.ray.query.allocate` | `i32 (i32 ConstRayFlags)` | New query handle; constant flags are ORed into every trace |
| `feme.ray.query.trace_inline` | `void (i32 Q, i64 AS, i32 Flags, i32 CullMask, float OX, OY, OZ, TMin, DX, DY, DZ, TMax)` | Initialize the query |
| `feme.ray.query.proceed` | `i1 (i32 Q)` | Advance; true while a candidate awaits a decision |
| `feme.ray.query.abort` | `void (i32 Q)` | End traversal |
| `feme.ray.query.commit_triangle` | `void (i32 Q)` | Commit the non-opaque triangle candidate |
| `feme.ray.query.commit_procedural` | `void (i32 Q, float T)` | Commit the procedural candidate at `T` |
| `feme.ray.query.get.i32` / `.f32` | `(i32 Q, i32 RayQueryField, i32 Index)` | Read a query value; field and index are constant |
| `feme.ray.trace` | `void (i64 AS, i32 Flags, i32 CullMask, i32 SbtOffset, i32 SbtStride, i32 MissIndex, float OX, OY, OZ, TMin, DX, DY, DZ, TMax, ptr Payload, i32 PayloadSize)` | `TraceRay`; payload updated in place |
| `feme.ray.report_hit` | `i1 (float T, i32 HitKind, ptr Attr, i32 AttrSize)` | Intersection stages; true if accepted |
| `feme.ray.ignore_hit` | `void ()` | Any-hit: reject the candidate and return |
| `feme.ray.accept_hit_and_end_search` | `void ()` | Any-hit: commit, end the search and return |
| `feme.ray.call_shader` | `void (i32 Index, ptr Data, i32 DataSize)` | Run a callable shader; data updated in place |
| `feme.ray.sysval.i32` / `.f32` | `(i32 RaySystemValue, i32 Index)` | A ray-stage system value; both operands constant |
| `feme.ray.incoming` | `ptr (i32 RayIncoming)` | 0 is the payload or callable data, 1 the hit attributes, 2 the shader record's local data |

The rest of a stage's code after `ignore_hit` or `accept_hit_and_end_search`
is unreachable. The importer should end the block with `ret` (or
`unreachable`). The lowering writes `FemeRayStageArgs::Status` and returns.

`RayQueryField` (in `RuntimeABI.h`) has two groups of codes:

- **Query-wide codes.** `CommittedStatus` 0, `CandidateType` 1, `RayFlags` 2,
  `CullMask` 3, `WorldRayOrigin` 4, `WorldRayDirection` 5, `RayTMin` 6.
- **Hit codes.** These read the committed hit, or the candidate hit when
  `Candidate` (`0x100`) is ORed in. The codes are `T` 0x10, `Barycentrics`
  0x11, `FrontFace` 0x12, `InstanceIndex` 0x13, `InstanceId` 0x14,
  `SbtRecordOffset` 0x15, `GeometryIndex` 0x16, `PrimitiveIndex` 0x17,
  `ObjectRayOrigin` 0x18, `ObjectRayDirection` 0x19, `ObjectToWorld` 0x1A,
  `WorldToObject` 0x1B, `TrianglePositions` 0x1C, `NonOpaque` 0x1D (the
  procedural candidate's non-opacity) and `HitKind` 0x1E.

Matrices are 3x4 row-major, where `Index = row * 4 + column`. The 4x3
element at (r, c) is therefore `Index = c * 4 + r`. `TrianglePositions` uses
`vertex * 3 + component`.

`RaySystemValue` uses these codes: `LaunchIndex` 0, `LaunchSize` 1,
`WorldRayOrigin` 2, `WorldRayDirection` 3, `RayTMin` 4, `RayTCurrent` 5,
`ObjectRayOrigin` 6, `ObjectRayDirection` 7, `IncomingRayFlags` 8,
`CullMask` 9, `InstanceIndex` 10, `InstanceId` 11, `GeometryIndex` 12,
`PrimitiveIndex` 13, `HitKind` 14, `ObjectToWorld` 15, `WorldToObject` 16 and
`TrianglePositions` 17. They use the same matrix and element-index
conventions.

`RayLoweringPass` diagnoses these errors:

- a pipeline call outside a ray-tracing stage;
- `feme.ray.trace` outside raygen, closest-hit or miss;
- `call_shader` outside raygen, closest-hit, miss or callable;
- `report_hit` outside intersection;
- `ignore_hit` or `accept_hit_and_end_search` outside any-hit;
- non-constant fields;
- out-of-range element indices;
- an inline query in a stage other than compute, graphics, mesh,
  amplification or ray tracing;
- query storage over the limit.

Wave operations in a ray stage act on its width-1 wave and are not
diagnosed.

### Inline query lowering

`feme.ray.query.allocate` becomes a constant handle,
`(ConstFlags << 16) | slot`. The handle is uniform, and every query in a
function gets its own slot. The stage reserves this storage on its stack:

```
slots * W * FemeRayQueryStateSize (4096 B, 16-aligned)
```

The total is capped at `FemeRayQueryStorageLimit` (256 KiB). The remaining
query calls become lowered calls of this form:

```
feme.cpu.ray.query.<op>(ptr Ctx, ptr State, i32 Q, <operands>, i1 Active)
```

`Active` comes from the linearization mask. `SIMDizePass` scalarizes each
lowered call into `W` calls. Each call goes to lane `l`'s state at
`State + (slot * W + l) * 4096` through the `FemeRayContext` function-pointer
table, and the result is inserted into lane `l`. `Ctx` comes from
`FemeDispatchArgs::RayContext`, or from the stage args' `RayContext` in a
vertex, hull, patch-constant, domain, geometry, fragment, mesh or task
stage. The context is required whenever a stage uses an inline query; a
null context is undefined. The reference (scalar) path uses the same calls
with `W = 1`.

A query's state lives in an entry alloca (or the host storage described
above). A function with group barriers takes the barrier-continuation path
whenever such an alloca's address is used after a barrier. That path keeps
allocas in per-wave storage, while the linear path would spill only their
addresses.

The host side is a function-pointer table rather than linked runtime
symbols. This is a deliberate exception to "Runtime Support Library": the
same compiled code works with any executor, and the JIT has nothing to
resolve. `feme::rt::RayQueryContext` provides a query-only table over a
resolver.

### Ray-stage ABI

A stage is selected by its `hlsl.shader` attribute:

- `raygeneration`, `intersection`, `anyhit`, `closesthit`, `miss`, `callable`
  map to `ShaderStage::RayGeneration` through `Callable`;
- compile with `StageCompileOptions::Stage` set and a wave size of 1.

The importer emits a parameterless `void` entry function. The pipeline wraps
it as follows:

```c
void feme_cpu_entry_<name>(FemeRayStageArgs *Args);
```

`FemeRayStageArgs` (`RayAbiVersion` 2) carries these fields:

- `AbiVersion`;
- `Status`, written by any-hit (`RayHitStatus` Accept 0, Ignore 1,
  AcceptAndEndSearch 2);
- `Resources` (`FemeShaderResources`, identical to compute);
- the `FemeRayContext`;
- an opaque `HostFrame`;
- the `Payload`, `Attributes` and `ShaderRecord` pointers that
  `feme.ray.incoming` returns;
- `FemeRaySystemValues`.

`feme.ray.sysval.*` loads from the system values. `trace`, `report_hit` and
`call_shader` call the table's `TraceRay`, `ReportHit` and `CallShader`,
passing the stage's own args as `Caller`. If `ReportHit`'s result has
`FEME_RAY_REPORT_HIT_TERMINATE` set, the intersection stage returns
immediately. `feme.ray.report_hit` returns the `ACCEPTED` bit.

Importers must present stage data this way:

- Payload, callable data and attributes are memory owned by the caller or
  executor, read and written through the `incoming` pointer with the
  layout the shader declares. The importer computes the sizes passed to
  `trace`, `report_hit` and `call_shader`.
- Triangle hit attributes are the two barycentrics (`float2`). Procedural
  attributes are at most `RayPipelineLimits::MaxAttributeSize` bytes, which
  must not exceed 64.
- Local data is read through `feme.ray.incoming(2)`:
  - D3D local root arguments are laid out per the local root signature;
  - Vulkan `shaderRecordBufferKHR` is laid out per its block.
- Resources go through the normal binding lowering, so a raised ray stage
  uses the same resource calls as compute.

### DXIL mapping

| DXIL op | Canonical call |
| --- | --- |
| `AllocateRayQuery(constRayFlags)` | `query.allocate(constRayFlags)` |
| `RayQuery_TraceRayInline` | `query.trace_inline` (AS from the SRV or root SRV address) |
| `RayQuery_Proceed`, `_Abort` | `query.proceed`, `query.abort` |
| `RayQuery_CommitNonOpaqueTriangleHit` | `query.commit_triangle` |
| `RayQuery_CommitProceduralPrimitiveHit(t)` | `query.commit_procedural(t)` |
| `RayQuery_CommittedStatus`, `_CandidateType` | `get.i32` field 0, 1 |
| `RayQuery_RayFlags`, `_WorldRayOrigin`, `_WorldRayDirection`, `_RayTMin` | fields 2, 4, 5, 6 |
| `RayQuery_Committed*` / `RayQuery_Candidate*` getters | hit fields, plus 0x100 for candidate |
| `..RayT`, `..TriangleBarycentrics`, `..TriangleFrontFace` | 0x10, 0x11, 0x12 |
| `..InstanceIndex`, `..InstanceID`, `..InstanceContributionToHitGroupIndex` | 0x13, 0x14, 0x15 |
| `..GeometryIndex`, `..PrimitiveIndex` | 0x16, 0x17 |
| `..ObjectRayOrigin`, `..ObjectRayDirection` | 0x18, 0x19 |
| `..ObjectToWorld3x4`, `..WorldToObject3x4` (and the 4x3 forms) | 0x1A, 0x1B |
| `RayQuery_CandidateProceduralPrimitiveNonOpaque` | 0x1D with 0x100 |
| `TraceRay` | `feme.ray.trace` |
| `ReportHit` | `feme.ray.report_hit` |
| `IgnoreHit`, `AcceptHitAndEndSearch` | `ignore_hit`, `accept_hit_and_end_search` |
| `CallShader` | `feme.ray.call_shader` |
| `DispatchRaysIndex`, `DispatchRaysDimensions` | sysval 0, 1 |
| `WorldRayOrigin`, `WorldRayDirection`, `RayTMin`, `RayTCurrent` | sysval 2, 3, 4, 5 |
| `ObjectRayOrigin`, `ObjectRayDirection`, `RayFlags` | sysval 6, 7, 8 |
| `InstanceIndex`, `InstanceID`, `GeometryIndex`, `PrimitiveIndex`, `HitKind` | sysval 10, 11, 12, 13, 14 |
| `ObjectToWorld`, `WorldToObject` (3x4 and 4x3) | sysval 15, 16 |
| `AllocateRayQuery2(constRayFlags, constRayQueryFlags)` | `query.allocate(constRayFlags)`, with query flag bit 1 (`ALLOW_OPACITY_MICROMAPS`) adding the runtime flag `FemeRayQueryFlagAllowOpacityMicromaps` (0x8000), so the query evaluates opacity micromaps; the clustered-geometry query flag has no effect |
| `AllocateRayQuery(constRayFlags)` in a module below SM 6.9 | `query.allocate(constRayFlags)` with the private bit `FemeRayQueryFlagPreSM69` (0x4000) set: the host evaluates opacity micromaps for the query when the pipeline sets `RAYQUERY_ALLOW_OPACITY_MICROMAPS_ON_PRE_SM69_SHADERS` (`RayQueryContext`/`RayPipeline::AllowPreSM69OpacityMicromaps`), as stock WARP does; an SM 6.9+ `AllocateRayQuery` ignores that flag |
| `ClusterID`, `RayQuery_CandidateClusterID`, `RayQuery_CommittedClusterID` | the constant `CLUSTER_ID_INVALID` (no clustered geometry) |
| `TriangleObjectPosition` | nine `sysval` `TrianglePositions` reads, element `vertex * 3 + component` |
| `RayQuery_CandidateTriangleObjectPosition`, `RayQuery_CommittedTriangleObjectPosition` | nine `get.f32` `TrianglePositions` reads (candidate or committed), the same element order |
| Entry payload, attribute and callable-data parameters | `feme.ray.incoming(0)`, `(1)` |
| Local root signature arguments | `feme.ray.incoming(2)` |

### Hit objects

`raiseHitObjects` (OpRaising.cpp) rewrites every `%dx.types.HitObject`
value into a `[64 x i32]` `FemeHitObject` record (RuntimeABI.h). The record
holds a kind byte, with flag 0x100 marking "no shader table index", then
the ray, the transforms, the indices, the hit kind, the shader table index,
the triangle positions and up to 32 bytes of attributes. Phis, selects,
freezes and whole-value loads and stores of a hit-object local follow the
record. A function whose hit objects escape this shape (arguments, returns,
aggregates, address arithmetic) keeps its ops unraised, so the shader is
refused with the op named.

| DXIL op | Raised form |
| --- | --- |
| `HitObject_TraceRay` (262) | `feme.ray.hitobject.trace(AS, flags, mask, contribution, multiplier, miss, 8 floats, payload, size)` |
| `HitObject_FromRayQuery` (263), `..WithAttrs` (264) | `feme.ray.hitobject.from_query(q)`, `from_query_attrs(q, hitKind, attrs, size)` |
| `HitObject_MakeMiss` (265), `HitObject_MakeNop` (266) | an inline record; a NOP is all zeros |
| `HitObject_Invoke` (267) | `feme.ray.hitobject.invoke(record, payload, size)` |
| `MaybeReorderThread` (268) | `feme.ray.hitobject.reorder(record, hint, bits)`; the hint-less form passes 0 bits |
| `HitObject_IsMiss`, `IsHit`, `IsNop` (269-271) and the getters (272-286) | inline record reads |
| `HitObject_SetShaderTableIndex` (287) | an inline record write, ignored on a NOP |
| `HitObject_LoadLocalRootTableConstant` (288) | `feme.ray.hitobject.load_local_root(record, offset)` |
| `HitObject_Attributes` (289) | a copy out of the record's attribute words |
| `HitObject_ClusterID` (317) | `CLUSTER_ID_INVALID` |
| `HitObject_TriangleObjectPosition` (321) | the record's nine position words |

`RayLowering` passes each record through a per-function `ray.hitobject`
alloca to the `FemeRayContext` entries `HitObjectTraceRay`,
`HitObjectFromQuery`, `HitObjectInvoke`,
`HitObjectLoadLocalRootTableConstant` and `MaybeReorderThread`.
`MaybeReorderThread` is allowed only in ray generation; the others are
allowed in ray generation, closest-hit and miss stages.

The executor (`feme/lib/RayTracing/Executor.cpp`) splits `TraceRay` into
`traceToHitObject`, which runs traversal and any-hit and fills the record,
and `invokeHitObject`, which runs the closest-hit or miss shader from it.
`TraceRay` is the two in sequence. The record semantics follow stock WARP:

- A traced hit's shader table index is the D3D hit-group formula. A traced
  or made miss's index is its miss index, and its `RayTCurrent` is `TMax`.
  A miss's object-space ray is its world ray.
- `FromRayQuery` of a query without a committed hit is a NOP. Otherwise the
  record has no shader table index until `SetShaderTableIndex`. The hit kind
  and attributes of the `WithAttrs` form apply to procedural hits.
- `Invoke` of a NOP does nothing. `Invoke` counts against the recursion
  limit like `TraceRay`. A hit skips its closest-hit shader when the
  record's or the pipeline's flags hold `SKIP_CLOSEST_HIT_SHADER`.
- `LoadLocalRootTableConstant` reads the record's local data at the byte
  offset. A NOP, a record without an index, or a read outside the record or
  the table gives 0.
- `MaybeReorderThread` does not reorder. FeMe ray stages run one invocation
  per thread, and the DXR specification allows an implementation that does
  not reorder. OPTIONS_0118 reports
  `ShaderExecutionReorderingActuallyReorders` FALSE, unlike the preview
  stock WARP.

`TraceRay` and `HitObject_TraceRay` evaluate opacity micromaps only when the
pipeline allows them. The D3D frontend passes the state object's
`ALLOW_OPACITY_MICROMAPS` pipeline flag to `dispatchRays`. An inline query
uses only its own query flag. "Opacity micromaps" in FeMeGraphicsDesign.md
covers the traversal rules.

### SPIR-V mapping

| SPIR-V | Canonical call |
| --- | --- |
| `OpRayQueryInitializeKHR` | `query.allocate(0)` once per query variable, then `query.trace_inline` |
| `OpRayQueryProceedKHR`, `OpRayQueryTerminateKHR` | `query.proceed`, `query.abort` |
| `OpRayQueryConfirmIntersectionKHR` | `query.commit_triangle` |
| `OpRayQueryGenerateIntersectionKHR` | `query.commit_procedural` |
| `OpRayQueryGetIntersectionTypeKHR` (committed, candidate) | field 0, field 1 |
| `OpRayQueryGetRayFlagsKHR`, `GetWorldRayOriginKHR`, `GetWorldRayDirectionKHR`, `GetRayTMinKHR` | fields 2, 4, 5, 6 |
| `OpRayQueryGetIntersection*KHR` | hit field; Intersection 0 (candidate) adds 0x100 |
| `..TKHR`, `..BarycentricsKHR`, `..FrontFaceKHR` | 0x10, 0x11, 0x12 |
| `..InstanceIdKHR`, `..InstanceCustomIndexKHR`, `..InstanceShaderBindingTableRecordOffsetKHR` | 0x13, 0x14, 0x15 |
| `..GeometryIndexKHR`, `..PrimitiveIndexKHR` | 0x16, 0x17 |
| `..ObjectRayOriginKHR`, `..ObjectRayDirectionKHR` | 0x18, 0x19 |
| `..ObjectToWorldKHR`, `..WorldToObjectKHR` | 0x1A, 0x1B; column c, component r is index r * 4 + c |
| `..CandidateAABBOpaqueKHR` | 0x1D with 0x100, inverted |
| `OpRayQueryGetIntersectionTriangleVertexPositionsKHR` | 0x1C |
| `OpTraceRayKHR` | `feme.ray.trace`; payload is the `RayPayloadKHR` variable |
| `OpReportIntersectionKHR` | `feme.ray.report_hit`; attributes are the `HitAttributeKHR` variable |
| `OpIgnoreIntersectionKHR`, `OpTerminateRayKHR` | `ignore_hit`, `accept_hit_and_end_search` |
| `OpExecuteCallableKHR` | `feme.ray.call_shader`; data is the `CallableDataKHR` variable |
| `OpConvertUToAccelerationStructureKHR` | identity on the `i64` address |
| `LaunchIdKHR`, `LaunchSizeKHR` | sysval 0, 1 |
| `WorldRayOriginKHR`, `WorldRayDirectionKHR`, `RayTminKHR`, `RayTmaxKHR` | sysval 2, 3, 4, 5 |
| `ObjectRayOriginKHR`, `ObjectRayDirectionKHR`, `IncomingRayFlagsKHR` | sysval 6, 7, 8 |
| `CullMaskKHR` | sysval 9 |
| `InstanceId`, `InstanceCustomIndexKHR`, `RayGeometryIndexKHR`, `PrimitiveId`, `HitKindKHR` | sysval 10, 11, 12, 13, 14 |
| `ObjectToWorldKHR`, `WorldToObjectKHR` | sysval 15, 16; same indexing |
| `HitTriangleVertexPositionsKHR` | sysval 17 |
| `IncomingRayPayloadKHR`, `IncomingCallableDataKHR`, `HitAttributeKHR` | `feme.ray.incoming(0)`, `(0)`, `(1)` |
| `ShaderRecordBufferKHR` | `feme.ray.incoming(2)` |

A few mappings need care:

- **`OpRayQueryGetIntersectionTypeKHR`.** The D3D and SPIR-V enumerators
  match: committed 0 is none, 1 triangle and 2 procedural or generated;
  candidate 0 is triangle and 1 is procedural or AABB.
- **`CandidateAABBOpaqueKHR`.** This is the negation of field 0x1D.
- **SPIR-V matrices.** A SPIR-V `mat4x3` (four `vec3` columns) stores
  column c, component r at index `r * 4 + c`. D3D's 4x3 form stores row r,
  column c at index `c * 4 + r`.
- **`RayTmaxKHR` in an intersection stage.** It reads `RayTCurrent`, which
  the executor refreshes after each accepted `ReportHit`.

The SPIR-V import runs in two steps, because the MLIR SPIR-V dialect has
no ray-tracing types or instructions:

1. **Binary pre-pass** (`feme/lib/Import/SPIRV/SPIRVRayLowering.cpp`). It
   runs on the word stream before deserialization and rewrites the module
   into plain SPIR-V:
   - `OpTypeAccelerationStructureKHR` becomes a 64-bit integer (the device
     address). An acceleration-structure descriptor becomes a read-only
     storage buffer holding that address, and
     `OpConvertUToAccelerationStructureKHR` becomes an identity.
   - `OpTypeRayQueryKHR` becomes a 32-bit handle slot in a `Private`
     variable.
   - The ray storage classes become `Private` variables named
     `feme.spv.ray.var.<kind>`, and ray built-ins become `Private`
     variables named `feme.spv.ray.builtin.<BuiltIn>`.
   - Every ray instruction becomes an `OpFunctionCall` to an opaque
     declaration named `feme.spv.ray.op.<opcode>.<n>`, taking the same
     operands.
   - The ray execution models survive deserialization and become the
     `feme.shader.stage` attribute (`raygeneration`, `closesthit`, and so on).
2. **Raising pass** (`feme::cpu::SPIRVRayRaisingPass`,
   `feme-cpu-spirv-ray-raising`). It runs in the `Normalize` pipeline
   right after helper inlining and does the following:
   - rewrites those calls and variables into the canonical calls in the
     table above;
   - stores `query.allocate(0)` into every ray-query slot at entry;
   - binds the incoming variables to `feme.ray.incoming`;
   - in ray stages, localizes the remaining private globals into entry
     allocas, because those stages recurse and run on several threads.

   It diagnoses:
   - ray built-ins or incoming storage outside a ray stage;
   - a non-constant `Intersection` operand;
   - unknown opcodes.

### Executor

`feme/include/feme/RayTracing/Executor.h` defines the executor:

- `RayPipeline` holds the compiled `RayShaderGroup`s (`General`,
  `ClosestHit`, `AnyHit`, `Intersection` entry pointers) and the
  `RayPipelineLimits`:
  - `MaxRecursionDepth`;
  - `MaxCallableDepth`;
  - `MaxAttributeSize`;
  - `StackBudget`.
- `PreparedTrace` holds the following:
  - four `ShaderTableRegion`s (`Base`, `Stride`, `Size`);
  - `RecordDataOffset`, which is 32 (the handle size);
  - a `ShaderRecordResolver` (record to group index; `nullopt` means a null
    shader);
  - the `AddressResolver`;
  - the shared `FemeShaderResources`;
  - `LaunchSize`.
- `dispatchRays(Pipeline, Trace, ThreadPool)` runs raygen for every launch
  index. Launch indices are distributed across the shared worker
  infrastructure when a pool is given. The call returns the first error:
  - recursion depth exceeded;
  - stack budget exhausted;
  - a shader record outside its region;
  - an unknown group;
  - a ray generation, miss or callable record naming a group whose
    `RayShaderGroup::GeneralKind` is another kind (say a miss shader as ray
    generation, which would run with no payload). `Any`, the default, skips
    this check; the Vulkan frontend sets the kind of every general group.

A `TraceRay` selects records this way:

- The hit record is `SbtOffset[0:4] + GeometryIndex * SbtStride[0:4] +
  InstanceSbtOffset[0:24]`, per both APIs.
- The miss record is `MissIndex[0:16]`.

The executor invokes the hit group's any-hit and intersection stages from
`FeMeRayTracing` traversal callbacks, and closest-hit or miss afterwards.
Raygen runs at depth 0. A `TraceRay` at `depth >= MaxRecursionDepth` is an
error, and callables inherit their caller's depth.

## Work graphs

Shader Model 6.8 work-graph node shaders are DXIL library exports
(`[Shader("node")]`). `feme-dxil-raise-metadata` treats a node entry
(shader kind 15) as a compute entry and tags it `feme.node.launch`
(`broadcasting`, `coalescing` or `thread`); the WARP compiler exports node
entries from a library like ray tracing stages. `feme-dxil-raise-ops`
first runs `feme::dxil::node::raiseNodeOps`
(`feme/include/feme/Transforms/DXIL/NodeRaising.h`), which rewrites every
node operation onto synthetic byte-address UAVs in the driver-reserved
register space 0xFFFFFFF8, so the CPU backend compiles node shaders as
plain compute shaders:

- Register 0 is the launch state: the input record count, the remaining
  recursion levels, the `FinishedCrossGroupSharing` answer, the claim and
  log tables below and an overflow flag, followed by a 16-byte entry per
  output (record counter, array size, offset of one validity word per
  array index).
- Register 1 holds the launch's input records packed at the record size;
  `GetNodeRecordPtr` and the loads, stores and atomics through it become
  raw-buffer accesses at `(index * size) + field offset`.
- Register 2 + o holds output o's records for the group.
- `AllocateNodeOutputRecords` and `IncrementOutputCount` add to the output
  counter and append a log entry {output, array index, first record,
  count}. A group-uniform call takes the claim slot of its per-thread call
  sequence number: the first thread to claim it performs the call and
  publishes the first record, which every thread then reads. This relies on
  the executor running a group's threads in order between barriers
  (Phase 6), so the winner always runs first.
- `NodeOutputIsValid` reads the validity word, `GetInputRecordCount`,
  `GetRemainingRecursionLevels` and `FinishedCrossGroupSharing` read the
  launch state, `OutputComplete` does nothing and
  `BarrierByNodeRecordHandle` becomes a device memory barrier (with a group
  barrier for `GROUP_SYNC`).

Every index-derived offset is selected out of bounds when the index is out
of range, so bad indices read zero and drop writes.

The WARP runtime's scheduler (`FeMeWarpCreateWorkGraph`, dispatched through
`FeMeWarpDispatchDesc::Graph`, in
`feme/tools/feme-warp-compiler/WarpShaderRuntime.cpp`) runs one group at a
time from a LIFO stack of record batches kept in the application's backing
memory:

- Each node has fixed scratch in the backing memory: its launch state, an
  input staging buffer and one staging buffer per output, sized by
  `MaxRecords`.
- A batch is a run of records for one node at one recursion level. A
  launch takes one record (broadcasting, over its fixed or
  `SV_DispatchGrid` grid clamped to the maximum grid; thread launch) or up
  to the node's maximum records (coalescing) into a frame above its batch.
- Before each group the frame is copied into the input staging buffer and
  the launch state is reset; afterwards the staging buffer is copied back,
  so read-write records stay shared across the launch's groups.
  `FinishedCrossGroupSharing` is true for the launch's last group.
- After each group the scheduler reads the log, clamps every allocation to
  the output's `MaxRecords` budget, the array size and the recursion limit,
  and pushes one batch per target node (and a copy per node sharing that
  node's input) above the launch, so the graph drains depth first.
- Memory is bounded: the minimum backing size is the scratch plus, for
  every level of the longest node chain (recursion counted), the largest
  frame and the largest group output. Exhausting the backing memory, the
  claim table or the log fails the dispatch instead of overrunning it.

Mesh nodes (work graphs tier 1.1) are library mesh shaders with
`NodeLaunch("mesh")` (launch type 4). `feme-dxil-raise-metadata` raises them
as mesh stages, with the output topology and maximum vertex and primitive
counts as the usual `feme.mesh.*` attributes, no payload and
`feme.node.launch` `mesh`. Node raising maps their input-record reads onto
register 1, as for any node. The scheduler treats a mesh launch like a
broadcasting launch with no outputs. It does not run the group as compute.
It draws the grid through the graphics executor's mesh path with the
dispatch's render state: the record buffer is bound to the mesh stage, and
the pixel shader comes from the node's generic program. Each launch's
rasterization finishes before the next launch starts. Without render state,
a mesh launch draws nothing.

## Accounting for Graphics

Compute was this document's own v1 scope, and graphics stages were designed
*around* rather than into a corner from the start. That plan is no longer
speculative: graphics is an active, in-progress part of FeMe's planned scope,
not a "later" this document merely leaves room for, and the section title is
kept only because it still records the original decision points. This section
records what changed, what did not, and the few decisions made in v1
specifically to keep the door open — the door FeMeGraphicsDesign.md and
Roadmap.md's R-series are now walking through.

[FeMeGraphicsDesign.md](FeMeGraphicsDesign.md) develops this outline into the
shared core, CPU-target, image/sampler, and software-executor design used by
the Vulkan and Direct3D runtimes. This section remains the record of the
compute design decisions that constrain that work.

### What does not change

The core of this design is stage-agnostic and stays as-is:

- Phases 2–5 (uniformity, linearization, widening, wave lowering). An SPMD
  program is an SPMD program; a pixel shader's divergence is a vertex
  shader's is a compute shader's.
- The dynamic descriptor heap, bound-resource normalization, the
  bounds-checking rules, and the root constant block. Graphics APIs bind
  resources to graphics stages exactly the way they bind them to compute, so
  the normalization and heap model transfer unchanged; each stage gets its
  own root constants.
- Wave size selection, including the shader-declared/user-specified conflict
  rules.
- The JIT's ownership of execution — the object it owns grows from "a
  compiled kernel" to "a compiled pipeline", but the ownership story is the
  same one, and is the reason graphics is expressible at all without
  exposing an ABI to embedders.

### What changes

1. **The wrapper (Phase 6) becomes stage-specific.** "Loop over the waves of
   a thread group" is a compute concept. A vertex shader's wrapper loops
   over waves of vertices drawn from an index buffer; a pixel shader's
   consumes fragment quads produced by rasterization. `EntryWrapperPass`
   would become a family of wrappers over a common interface — supply a
   wave, supply its builtins, run the body — with the compute wrapper as one
   member. This is the main reason the wrapper is already a separate pass
   from everything before it.
2. **Fixed-function stages have to exist.** Rasterization, attribute
   interpolation, depth/stencil, blending and output merge are not shader
   translation at all; they are a software rasterizer, and they are where
   the bulk of the work is (this is the llvmpipe/SwiftShader-scale part of
   the problem). They would live in the runtime support library, JIT-
   specialized per pipeline state where it pays.
3. **Stage I/O becomes part of the ABI.** Compute shaders communicate only
   through resources; graphics stages have input/output *signatures*
   (vertex attributes, varyings, render targets, system values like
   `SV_Position`). The kernel ABI would grow per-stage input and output
   pointers plus a signature description, and the importers would have to
   preserve signature information that FeMe does not need today — DXIL's
   `!dx.entryPoints` signature elements and SPIR-V's `Input`/`Output`
   storage class variables.
4. **Helper lanes appear.** A pixel shader runs inactive "helper"
   invocations so that derivatives at quad edges are well defined: lanes
   that compute values but must not have side effects. That is a *second*
   mask — "live" for computation, "active" for stores — where this design
   currently has one. Phase 3's mask representation would have to carry a
   pair.
5. **Derivatives and quad ops become required.** `ddx`/`ddy` and
   `QuadReadAcross*` are shuffles within a quad once a lane-to-quad mapping
   is fixed, but they are only meaningful when one is.
6. **The pipeline object replaces the single kernel.** `JITEngine` would
   grow into something owning several compiled stages plus the fixed-
   function state between them, with `dispatch()` joined by `draw()`.
   Mesh/amplification shaders reintroduce thread groups (and therefore
   barriers) into a graphics pipeline, which is a point in favour of keeping
   the compute wrapper factored out rather than special-cased.

### Decisions made now to keep it cheap later

- **The lane-to-quad mapping is fixed now, not later.** `W` is a multiple
  of 4 and lanes are quad-tiled, so wherever quads are defined — even `X`
  and `Y` — lanes `4k..4k+3` *are* a 2x2 quad in a defined order; see "Lane
  linearization". This is the one item in this
  section that is worth paying for immediately rather than merely designing
  around: lane assignment is observable through `WaveGetLaneIndex()`,
  `WaveReadLaneAt` and ballots, so changing it later would silently change
  what existing shaders (and existing test expectations) compute. The price
  is a compile-time-known permutation of the flattened index for 2D and 3D
  groups, and literally nothing for 1D groups. It is also part of why the
  minimum wave size is 4 rather than 1 or 2.
- **The wrapper is a separate phase** with everything stage-specific on one
  side of it.
- **`FemeDispatchArgs` has explicit ABI headroom** and separates the
  resource-facing fields (heaps, root constants) from the
  execution-facing ones (group id/count), so a stage-specific block can be
  added without disturbing the former.
- **Masks are produced by a named phase**, not inferred implicitly, so
  extending "the mask" into "the pair of masks" is a change to one pass's
  contract rather than an archaeology exercise.

None of these cost anything for compute. Everything else — rasterization,
interpolation, signatures, pipeline objects — is deliberately deferred,
because it is a separate project that happens to reuse this one.

## Tooling and Testing

### Command line

- `feme --target=<host-triple> --wave-size=N` produces an object file.
  `--wave-size` is a new `DriverOptions` field; when unset it is resolved
  per "Wave Size Selection" (shader declaration, else host-derived default),
  and it is ignored (with a diagnostic if explicitly set) for non-CPU
  targets.
- `feme-opt` gains one pass name per phase, matching the existing
  convention: `feme-cpu-prepare`, `feme-cpu-normalize-bound-resources`,
  `feme-cpu-lower-resources`, `feme-cpu-linearize`, `feme-cpu-simdize`,
  `feme-cpu-lower-wave`, `feme-cpu-wrap-entry`, plus the
  `print<feme-cpu-uniformity>` printer.
- **`feme-run`** (new): JITs a DXIL/DXBC/SPIR-V/LLVM IR input and dispatches it,
  with resources described by a small YAML file (buffer contents in, buffer
  contents out, as text). This is the tool that turns "does this translate
  correctly?" into "does this compute the right answer?" in `lit`:

  ```yaml
  # feme-run --wave-size=8 --groups=4,1,1 shader.dxil --heap=heap.yaml
  root-constants: [0, 1]
  bound-resources:
    - space: 0
      register: 0
      class: uav
      kind: structured-buffer
      stride: 16
      data: [...]
  resource-heap:
    - index: 0
      kind: typed-buffer
      format: r32g32b32a32_float
      data: [0.0, 1.0, 2.0, 3.0, ...]
    - index: 1
      kind: structured-buffer
      stride: 16
      data: [...]
  ```

  and the output heap entries are printed for `FileCheck` to match.

  `--repeat=N` (positive, default 1) compiles or loads the executable once
  and runs N completed dispatches against the same resources, printing a
  complete heap snapshot after each. Resources are not reinitialized:
  stateful shaders accumulate changes across dispatches. This applies to
  normal JIT, `--reference` and `--object` modes; default single-dispatch
  output is unchanged. It tests retained CPU execution, not D3D12
  command-list replay or GPU fence semantics.

  Legacy FXC DXBC containers are detected through the same SHEX/SHDR
  inspection as `feme::Driver`, imported into DXSA and translated to LLVM
  IR before the common DXIL operation/metadata raising passes. Malformed
  containers propagate their parse errors; DXIL bitcode/containers and
  already-raised LLVM IR retain their existing paths. The normal and
  scalar-reference CPU pipelines now run the shared
  `feme-dxil-expand-intrinsics` normalization before resource lowering and
  widening. In particular, signed/unsigned integer multiply-add expand
  into wrapping LLVM `mul`/`add`, without `nsw`/`nuw` assumptions. This
  closes the FXC compute pilot's missing `llvm.dx.imad` lowering without a
  second arithmetic implementation or requiring a DXIL export round trip.
  Measured legacy coverage is bounded to the raw/grouped SM5.0/5.1
  [CPU oracles](W0WindowsIntegrationProbe.md#w1b-legacy-dxbc-cpu-execution-vm-2026-11-20),
  not general legacy shader compatibility.

  `--inspect-root-signature INPUT` is a separate, non-dispatch mode. It
  prints a checked Root Signature 1.0/1.1 binding plan from a raw serialized
  layout or a DXBC/DXIL container's RTS0 part. It rejects missing/duplicate
  parts, invalid layouts and combinations with dispatch options, and
  returns without initializing a JIT or using a heap. Plans preserve
  register classes/spaces/ranges, visibility, constants, root descriptors,
  tables and static samplers, resolving APPEND offsets and retaining
  serialized 1.1 flags. This is W2(a) reflection, not explicit root-layout
  CPU binding, descriptor preparation or enforcement of static promises;
  existing dispatch and use-inferred root-constant lowering are unchanged.

  `--reference` runs the shader one invocation at a time through the
  unwidened module instead (see "CFG restructurization test suite"), which
  is the ground truth that suite diffs against.
  Deliberately textual, per Design.md's "Avoiding binary test fixtures"
  section. `bound-resources` describes source-visible binding identities;
  `resource-heap` describes logical native-dynamic slots. `feme-run` uses
  `ResourceInfo` to materialize both into the physical heap the entry point
  receives, so tests never encode compiler-assigned prefix slots.

  Deviation (milestone 11's implementation): the shipped YAML key is
  `bindings`, not `bound-resources` above, and each entry is `{space,
  register, entries: [{index, size, data}]}` -- the same
  `{index, size, data}` shape `resource-heap` already used, rather than the
  richer `{class, kind, stride, format, data}` sketched above. Every entry
  this milestone's heap file format describes is an unstructured,
  host-writable raw buffer (matching `resource-heap`'s own scope note
  elsewhere in this document); `class`/`kind`/`stride`/`format` remain
  future work for whenever `feme-run` grows typed-buffer/format support.
  The materialization itself matches this section as described:
  `feme::cpu::materializeResourceHeap` (feme/include/feme/Target/CPU/
  ResourceHeap.h) builds the physical heap from `ResourceInfo`'s
  `BoundRanges` and the YAML's `bindings`/`resource-heap` lists, so a test
  never encodes a compiler-assigned prefix slot.

  `image-bindings` likewise accepts optional `register-class: srv` or `uav`,
  passed through owned storage into `BoundImageBinding`. Unqualified images
  retain their meaning only when the reflected identity is unambiguous;
  qualified image dumps include the namespace. Native DXIL tests distinguish
  same-space/register SRV/UAV arrays and nearest/linear sampler arrays through
  SIMD/scalar JIT, guarded repeated output and versioned AOT physical heaps.

  Roadmap step R8 fills in `kind`/`format`/`stride` on both `resource-heap`
  and `bindings`' `entries` (still not `class`: every entry remains a UAV,
  as milestone 11 shipped it -- SRV/read-only descriptors stay future
  work). `kind` is one of `raw-buffer` (the default, matching this
  section's original scope note), `structured-buffer`, `typed-buffer` or
  `cbuffer`; `format` (meaningful only for `typed-buffer`) is the
  lowercase, underscore-separated spelling of a `feme::cpu::ResourceFormat`
  enumerator, e.g. `r32g32b32a32_float`. This is what
  test/Tools/feme-run/HLSL/typed-buffer.hlsl's `RWBuffer<float4>` uses, the
  first executing test giving `femeCpuResourceLoadTypedV4F32`/
  `femeCpuResourceStoreTypedV4F32` (feme/runtime/CPU/FeMeRuntimeCPU.c)
  real, DXIL-derived execution coverage.

  Roadmap step R8 also adds `--object` (see the "Testing" milestone's own
  status further down): loads a real, already-compiled object file --
  `feme --target=<host-triple>`'s output -- with `orc::LLJIT::
  addObjectFile` and dispatches its `feme_cpu_entry_<name>` symbol
  directly through `feme::cpu::runDispatch` (the group-iteration/heap-
  materialization loop factored out of `JITEngine::dispatch` for exactly
  this reuse), rather than JIT-compiling IR the way every other mode does.
  With no `ResourceInfo`/IR metadata surviving object-file compilation,
  this mode has no way to place a `bindings` entry's descriptors into a
  bound resource's reserved heap prefix, so it rejects `bindings`
  entirely; `resource-heap` still works, and lands at the same physical
  heap slot a single-binding-at-heap-base-0 shader's own compiled-in
  prefix already expects (see
  test/Tools/feme-run/feme-run-object-aot.ll's own comment).
  YAML `root-constants` are now packed and passed through the same shared
  helper as normal/reference execution, with their storage retained across
  repeated dispatches. The object path has no reflected required root span
  to validate: short or empty blocks exercise the compiled entry's guarded
  reads directly. This does not add general traditional-binding support
  or change the artifact ABI.

### Test strategy per phase

Following the instruction that each phase of translation gets unit tests:

| Phase | Unit tests (`gtest`) | `lit` tests |
|---|---|---|
| Uniformity | — (see the Status section's milestone 2 deviation note) | divergence classification on hand-built IR, including sync dependence, via `print<feme-cpu-uniformity>` output |
| Prepare | pass ordering/entry selection | structurization of an unstructured DXIL-derived CFG; the named-shape corpus under `-verify-structured` (see "CFG restructurization test suite") |
| Bound-resource normalization | deterministic range assignment and `ResourceInfo` map round-trip | DXIL register and SPIR-V set/binding rewrites, finite arrays, mixed bound/dynamic rebasing, per-range OOB, overflow, conflicts, and unbounded-range diagnostics |
| Resource lowering | canonical call creation and resource info extraction | one test per resource kind, normalized dynamic heap indexing, and type mangling; no bound-handle form may survive into this pass |
| Linearize | mask construction on diamond/loop CFGs | per-CFG-shape `CHECK`s, uniform-branch preservation, masked memory and resource-call emission |
| SIMDize | widening rules, vector/aggregate component splitting, contiguity detection, resource-call scalarization | per-construct `CHECK`s at `W` ∈ {4, 8}, masked calls → LLVM masked operations or active-lane loops |
| Runtime helpers | descriptor and root-constant robustness, format conversions, atomics | OOB reads/writes, per-descriptor `trusted`, every format, uniform and divergent descriptor indices |
| Wave lowering | one test per intrinsic | per-intrinsic `CHECK`s at two wave sizes, all-off masks, varying lane reads, and ballot result packing |
| Entry wrapper | barrier region splitting, scope/order mapping, quad-tiled lane mapping | wave loop shape, barriers inside/outside uniform loops, rejected scopes, groupshared, builtin derivation for 1D/2D/3D groups |
| JIT | `JITEngine::create`/`dispatch` on a tiny module, resource/artifact info round-trip including binding maps, bound-prefix materialization, concurrent rebinding, multi-threaded group scheduling | — |
| End to end | — | `feme-run` executing real shaders and `FileCheck`ing results, at several wave sizes, from both DXIL and SPIR-V inputs of the same shader |

Wave size resolution gets its own tests: each row of the resolution table
above (including the conflict error and the out-of-range/non-power-of-two
diagnostics) is a `lit` test over a shader with and without a declared wave
size.

Differential testing across wave sizes is the cheapest high-value test this
design enables and should be first-class rather than an afterthought. A
wave-size-independent shader — one that does not use lane index, lane reads,
ballots, reductions, prefixes, wave size, or any other wave-sensitive
operation — must produce identical output at `W = 4` and `W = 128`, so a
mismatch isolates a widening bug from a translation bug. Wave-sensitive
shaders instead have per-wave-size expected results. `W = 4` is the cheapest
configuration to read in `CHECK` lines and doubles as the "smallest legal
wave" regression, replacing the role a scalar mode would have played.

### CFG restructurization test suite

Phase 1 leans on `FixIrreducible` + `StructurizeCFG` to make arbitrary DXIL
control flow structured, and Phase 3 assumes they succeeded. That is the
riskiest load-bearing assumption in this design, and its failure mode is
the bad one: not a crash or a rejected input, but a shader that runs and
computes the wrong thing. Neither upstream pass is tested against
shader-shaped input at the scale FeMe needs, so **FeMe grows its own test
suite for CFG restructurization**, in four layers.

**1. A named-shape corpus.** Hand-written `.ll` under
`feme/test/Transforms/CPU/CFG/`, one file per control flow shape, each
named for what it is rather than for the shader it came from: `diamond`,
`nested-diamonds`, `short-circuit-and`/`-or`, `loop-break`,
`loop-continue`, `loop-multi-exit`, `loop-early-return`,
`switch-multiway`, `irreducible-two-entry`, `irreducible-nested`,
`loop-jump-into-body`, `infinite-loop-divergent-exit`. These are the
regression suite: every restructurization bug found anywhere else gets
reduced into a new file here.

**2. A structural verifier, so those tests are one line each.**
`feme-opt -passes=feme-cpu-prepare -verify-structured` checks Phase 1's
postconditions rather than a `CHECK` pattern per file: no irreducible
cycles (`CycleInfo`), every cycle single-entry with a unique exit block, no
`switch`, no critical edges, and every divergent branch's reconvergence
point dominated as the linearizer requires. A shape file's `RUN` line is
then "restructure this and assert it is structured", which is both cheaper
to write and stronger than matching block names. The same verifier runs as
an assertions-only postcondition inside `PreparePass` itself.

**3. A generator plus a differential harness.** Named shapes will not cover
what real optimized DXIL does to a CFG, so a small generator
(`feme-cfg-gen`, seeded) emits shader-shaped functions: random nesting of
uniform and divergent `if`s, loops with random break/continue placement,
and — behind a flag — unstructured edges that make the result irreducible.
Each generated block folds its own block id into a per-invocation
accumulator written to a UAV, so the *output buffer is a trace of the path
each invocation took*, which is what makes a mismatch diagnosable rather
than merely detectable.

The ground truth for the comparison is `feme-run --reference`: a mode that
skips Phases 3 and 4 and calls the *unwidened* function once per invocation,
so the reference executes the original control flow rather than a
restructured, masked version of it. Phase 5 runs its builtin half only, and
Phase 6 runs in a scalar variant whose "wave loop" is a loop over single
invocations, so builtins,
groupshared memory, barriers and the kernel ABI are the ones described
above and only the SPMD transform is out of the picture. This is not a
`W = 1` wave size — there is none — and wave intrinsics have no meaning one
invocation at a time, so the mode rejects them; generated shaders avoid
them, which is the right scope anyway, since this suite is testing control
flow. The harness runs each seed through the reference and through the real
pipeline at a couple of wave sizes and diffs the buffers.

**4. Fuzzing.** FeMe already builds libFuzzer targets
(`feme-dxil-import-fuzzer`, `feme-spirv-import-fuzzer`, `dxbc-as-fuzzer`),
so a `feme-cpu-restructure-fuzzer` that interprets its input as a generator
seed and asserts the verifier's postconditions costs little and runs where
those already run. Failing seeds reduce to layer-1 files, by hand or with
`llvm-reduce`.

All four layers arrive together in milestone 5, once `feme-run` exists (see
the Status section's Deviation note for one thing that narrowed): the
result is the thing that makes milestone 6 (linearization) safe to build
on.

## Directory / Library Layout Additions

Extending the layout in Design.md:

```
feme/
  include/feme/
    Analysis/
      CPU/WaveUniformity.h        (WaveTTIImpl, computeWaveUniformity)
    Transforms/
      CPU/Prepare.h
      CPU/BoundResourceNormalization.h
      CPU/ResourceLowering.h
      CPU/ResourceCalls.h           (feme.cpu.resource.* creation/matching)
      CPU/ResourceCallOptimization.h
      CPU/MaskIntrinsics.h          (feme.cpu.masked.* creation/matching)
      CPU/Linearize.h
      CPU/SIMDize.h
      CPU/WaveLowering.h
      CPU/EntryWrapper.h
      CPU/RayCalls.h                (feme.ray.* contract, lowered forms)
      CPU/RayLowering.h             (ray stages and inline queries)
    Target/
      CPU/RuntimeABI.h            (FemeDescriptor, FemeDispatchArgs; C ABI)
      CPU/ResourceInfo.h
      CPU/JITEngine.h
    RayTracing/Executor.h         (RayPipeline, PreparedTrace, dispatchRays)
  lib/
    Analysis/CPU/...
    Transforms/CPU/...
    Target/CPU/...
  runtime/
    CPU/                          (libFeMeRuntimeCPU, helper bitcode + C ABI)
  tools/
    feme-run/
    feme-cfg-gen/                 (seeded CFG generator; see the test suite)
    feme-cpu-restructure-fuzzer/  (libFuzzer over feme-cfg-gen seeds)
```

`Analysis/` is a new top-level module; the alternative (putting
`WaveUniformity` under `Transforms/CPU/`) would make an analysis usable by
non-CPU consumers live in a target-specific directory. Nothing else in the
existing layout moves.

## Roadmap / Milestones

Sequenced so each step is independently testable and useful. For how the
remaining steps here interleave with the ones still open in
[Design.md](Design.md), and for the end-to-end test coverage each needs, see
[Roadmap.md](Roadmap.md).

1. **Scaffolding + raised-IR contract + ABI header** (done):
  `Target/CPU/RuntimeABI.h`, wave size resolution (`--wave-size` in
  `DriverOptions`, shader declaration, host default) with its diagnostics,
  empty passes registered in `feme-opt`, and front-end raising for the
  descriptor-heap, barrier and wave operations required by the first
  executable milestones. Unsupported raised operations get an early CPU
  target diagnostic. See the Status section's Deviation note for what
  narrowed (`WaveActiveBallot` raising deferred; the register-bound-handle
  check does not yet honor the future root-constant exception).
2. **Uniformity analysis** (`WaveTTIImpl` + printer + `lit` tests) (done):
   No transform yet -- see the Status section's Deviation note for the
   things that narrowed (the intrinsic list `getValueUniformity` switches
   on is explicit/enumerated rather than a general rule; its test coverage
   moved from `gtest` to `FileCheck`-ing the printer).
3. **Resource canonicalization + scalar helper IR** (done): canonical
  `feme.cpu.resource.*` calls, the `libFeMeRuntimeCPU` bitcode helpers,
  heap-usage metadata, versioned AOT artifact information and the
  `ResourceInfo` reader. Testable at `W`-agnostic scale. See the Status
  section's Deviation note for what narrowed (only the `TypedBuffer`/
  `RawBuffer` resource kinds, no SPIR-V bindless heap raising upstream yet,
  no inter-procedural parameter threading, root constants still not
  implemented, only a representative subset of formats/views has a scalar
  helper, and nothing yet links that helper IR into a compiled shader or
  writes the artifact into a real object file).
4. **Uniform-control-flow end-to-end at `W = 4`** (done): prepare +
   widening of straight-line, uniform-control-flow shaders + Phase 5's
   builtin half + entry wrapper, plus
   `feme-run` and the JIT. This is the first point at which a shader *runs*,
   and it deliberately comes before the divergence transform — it makes
   every subsequent step verifiable by execution rather than by IR
   inspection alone. See the Status section's Deviation note for what
   narrowed (acyclic/uniform-CFG-only widening covering a subset of the
   widening table, the builtin-half/wave-op split, the barrier-free entry
   wrapper, sequential rather than thread-pooled dispatch, and `feme-run`
   accepting only already-raised LLVM IR).
5. **CFG restructurization suite** (done): the named-shape corpus, the
   `-verify-structured` postcondition checker, and — now that `feme-run`
   exists — the generator, its differential harness, and the fuzzer over
   it. This lands before the linearizer because the linearizer is what
   starts depending on Phase 1 having actually succeeded. See the Status
   section's Deviation note for what narrowed (the generator's fixed
   construct menu, the differential harness's acyclic-uniform-only scope,
   and the fuzzer checking structure rather than execution).
6. **Linearization** for divergent control flow (straight-line diamonds,
   then loops) (done): `feme::cpu::LinearizePass` flattens a divergent
   two-way branch into masked, unconditional fallthrough with `phi`s
   replaced by `select`s (nesting either way with a uniform branch), and
   linearizes a loop whose divergent exit check sits in its header and/or
   latch into a loop-carried "active" mask gated by `feme.cpu.mask.any`.
   See the Status section's Deviation note for what narrowed (an empty
   diamond arm, early return under divergence, a loop's divergent check
   reached through an internal diamond -- which in practice includes the
   common `loop-break.ll` shape once `StructurizeCFG` has restructured it --
   and masking scoped to `feme.cpu.resource.*` calls rather than ordinary
   `load`/`store`).
7. **Widening** for the remaining wave sizes, including masked memory ops
   and the scalarization fallback (done): `feme::cpu::SIMDizePass` now
   widens a loop `feme::cpu::LinearizePass` has linearized (a widened
   loop-carried mask `phi`, `feme.cpu.mask.any` lowered to
   `llvm.vector.reduce.or`), and `feme::cpu::LinearizePass` now masks a
   `feme.cpu.resource.*` call inside a loop body the same way it already did
   for a divergent diamond's arm. `feme::cpu::LinearizePass` also masks a
   plain `load`/`store` into `feme.cpu.masked.load`/`.store` calls, which
   `feme::cpu::SIMDizePass` widens into `llvm.masked.gather`/`.scatter`. Any
   divergent instruction with no vector form (atomics, chiefly) scalarizes
   into a generic per-lane clone-and-reassemble loop rather than erroring.
   See the Status section's Deviation note for what narrowed (the masked
   memory ops always lower to `llvm.masked.gather`/`.scatter` rather than
   the finer uniform-address/contiguous-address cases the design's lowering
   table distinguishes, and vector/aggregate leaf decomposition remains
   unimplemented -- diagnosed rather than attempted). Roadmap step R2 closed
   the scalarization fallback's remaining "does not mask per-lane execution"
   gap: an `atomicrmw` under a divergent condition is now masked the same
   way a `load`/`store` already was.
8. **Wave intrinsic lowering** (done): Phase 5's remaining half, over the mask
   milestone 6 introduced. `feme::cpu::SIMDizePass` canonicalizes a raised
   wave intrinsic (other than `wave.getlaneindex`, already a builtin) into a
   `feme.cpu.wave.*` call over its widened operand(s) and the wave's entry
   mask (`feme::cpu::WaveCalls`, mirroring `ResourceCalls`/`BuiltinCalls`'s
   canonicalization/lowering split), and `feme::cpu::WaveLoweringPass` lowers
   it per "Phase 5"'s table. See the Status section's Deviation note for what
   narrowed (only the wave intrinsics DXIL raising already produces are
   lowered; `WaveReadLaneAt`'s lane operand is assumed uniform, per the HLSL
   source rule, rather than also handling a varying one; `WavePrefixBitCount`
   scans with an unrolled lane loop rather than a shuffle scan).
9. **Barriers and groupshared memory** (region splitting) (done):
   `feme::cpu::SIMDizePass` canonicalizes a `groupshared` (`addrspace(3)`)
   global's uniform accesses into a `getelementptr` off the wave body's
   `wave_groupshared` parameter (`feme::cpu::rewriteGroupSharedGlobals`,
   GroupShared.h), and `feme::cpu::EntryWrapperPass` allocates the backing
   buffer -- on the wrapper's own stack if it fits under
   `GroupSharedStackLimit`, else from the host-supplied
   `FemeDispatchArgs::GroupShared` -- per "Groupshared memory" in "Phase 6:
   Group Execution and Barriers". `feme::cpu::EntryWrapperPass` also
   implements barrier region splitting: a `..._with_group_sync` barrier
   (`feme::cpu::matchBarrierCall`, BarrierCalls.h) cuts the wave body into
   one region per barrier, each wrapped in its own wave loop with a memory
   fence in between; a barrier with no group-sync requirement becomes an
   in-place `fence` instead. Recognized uniform loops and branches retain
   specialized splitting. Otherwise nonlinear single-wave bodies use
   in-place fences, while multi-wave bodies use continuations with live
   SSA values and fixed private storage retained in per-wave contexts.
   See the Status section's Deviation note and Phase 6 for remaining
   specialized branch-arm spilling and dynamic-private-storage limits.
   `Device` and `All` retain the same system memory scope.
10. **End-to-end HLSL test coverage** (done): real HLSL source, compiled to
   a DXIL `DXContainer` by Clang's own HLSL front end and DirectX backend,
   imported, raised, and JIT-dispatched by `feme-run` -- covering a loop, a
   divergent branch, wave ops, a barrier plus groupshared memory, and one
   shader combining all of them (see feme/test/Tools/feme-run/HLSL). This
   required two small, additive changes rather than only new tests:
   `feme-run` itself gained DXIL import (closing part of milestone 4's own
   Deviation note above) and a testing-only register-bound-resource-to-heap
   bridge (`--dxil-bind-register-resources`), and
   `feme::dxil::OpRaisingPass` gained raw/structured buffer store/load
   raising (`raiseRawBufferStore`/`raiseRawBufferLoad`) -- see this
   milestone's own update to milestone 4's Deviation note above for why
   each was needed and what each does and does not cover. SPIR-V is
   compiled from the same HLSL by Clang and validated as a well-formed
   SPIR-V module, but not executed through `feme-run`: real SPIR-V
   resource access does not yet round-trip through `feme::SPIRVImporter`
   at all (see "Known gap" in Design.md's SPIR-V section), independent of
   anything in this milestone. Roadmap step R10 closes the *execution*
   half of this gap for a storage-buffer shader, once roadmap step R9's
   `spirv` dialect -> `llvm` dialect conversion breadth covers one (see
   the Status section's own R10 Deviation note above) -- but its own
   completion test hand-writes the SPIR-V half directly as `spirv` dialect
   MLIR rather than compiling it from the same `.hlsl` file this
   milestone's tests do: Clang's HLSL front end only reaches SPIR-V
   through LLVM's in-tree SPIRV backend, which R10's own build did not
   configure.
11. **Traditional bound-resource emulation** (done): add
  `feme::cpu::BoundResourceNormalizationPass`, preserve finite DXIL and
  SPIR-V binding-range metadata through raising/import, publish the reserved
  heap prefixes and source-binding map through `ResourceInfo` and the next
  artifact-info version, and teach `JITEngine`/`libFeMeRuntimeCPU`/
  `feme-run` to materialize physical heaps from bound ranges plus logical
  dynamic heaps. Remove `feme-run`'s testing-only
  `--dxil-bind-register-resources` bridge once its HLSL tests use this common
  path. The completion test is the same shader executed with a traditional
  binding, a native dynamic slot, and both in one module, with identical
  results through JIT and AOT runtime dispatch. No change is permitted below
  `ResourceLoweringPass`: a bound handle reaching it is a pipeline error.
  See the Status section's Deviation note for what narrowed (DXIL
  `handlefrombinding` only -- neither `handlefromimplicitbinding` nor
  SPIR-V's binding form, since SPIR-V has no raised bindless-heap
  counterpart yet; the physical-heap materializer lives in a new
  `feme::cpu::ResourceHeap.h`, not literally in `FeMeRuntimeCPU.c`, which is
  freestanding shader-side code and cannot host it).
12. **Resource performance**: recognize uniform descriptor calls, hoist
  descriptor/format checks, emit vector fast paths, and measure whether a
  divergent-descriptor waterfall or JIT heap-shape specialization pays for
  its complexity.
13. **General performance work**: contiguity detection, all-lanes-off branch
  skipping, uniform-load hoisting. Only after correctness is established
  and measurable.
