# FeMe Graphics Core and CPU Target Design

## Status

This is an initial design for extending FeMe's core shader representation and
CPU target from compute execution to graphics and ray-tracing workloads. It is a
companion to [Design.md](Design.md) and
[FeMeCPUDesign.md](FeMeCPUDesign.md), and supplies the shared compiler and
execution machinery required by [FeMeVulkanDesign.md](FeMeVulkanDesign.md)
and [FeMeWARPDesign.md](FeMeWARPDesign.md).

The Vulkan and Direct3D designs intentionally leave shader semantics in FeMe
and API semantics in their respective runtimes. This document defines the
missing boundary between them. It covers:

- an API-neutral representation of graphics stages, signatures, and stage
  operations in raised LLVM IR;
- CPU compilation and invocation ABIs for raster, mesh, and ray-tracing work;
- helper-lane, derivative, image, and sampler semantics;
- a reusable software graphics executor built around FeMe-compiled stages;
- artifact reflection, validation, testing, and an incremental implementation
  plan.

FeMe is not graphics-capable today, and the gaps are specific:

- `feme::cpu::PreparePass` selects an entry point with an
  `isComputeEntryPoint` predicate that string-compares the `hlsl.shader`
  function attribute against `"compute"` (closed by roadmap R16: it now
  selects by `feme::ShaderStage`), and `feme::cpu::runPipeline` has a
  single signature, `runPipeline(llvm::Module &, llvm::StringRef EntryPoint,
  unsigned WaveSize)`, with no stage parameter.
- `feme::cpu::EntryWrapperPass` emits only the dispatch wrapper
  `feme_cpu_entry_<name>(const FemeDispatchArgs *)`.
- `FemeDispatchArgs` carries dispatch state plus `void *Reserved[4]` of ABI
  headroom, but no stage input or output storage.
- `FemeDescriptor` describes only `ResourceKind::{Typed, Structured, Raw,
  CBuffer}`. There is no image or sampler descriptor, and `FemeDispatchArgs`
  types `SamplerHeap` as `const FemeDescriptor *`.
- `feme::dxil::MetadataRaisingPass` records the stage — as the `hlsl.shader`
  function attribute and as the environment component of the module's target
  triple — and then erases `!dx.entryPoints`, dropping the signatures needed
  to execute it.
- FeMe's SPIR-V to `llvm` dialect conversion deliberately fails to legalize
  non-builtin `Input` and `Output` variables rather than converting them to a
  pointer nothing can produce.
- `ArtifactInfo` is at `ArtifactAbiVersion = 2` and describes a compute
  dispatch only.

The central claim of this design is deliberately testable: after graphics
stage I/O and side effects are canonicalized, the existing uniformity,
control-flow linearization, SIMDization, and wave-lowering phases remain the
common CPU middle end. Graphics adds stage-aware preparation before those
phases and stage-specific wrappers after them; it does not fork a second
SIMD compiler.

### Prerequisites from the compute CPU target

Graphics does not start from a finished compute target. Several compute gaps
tracked by [Roadmap.md](Roadmap.md) are load-bearing for graphics milestones
and must land first, because the stages that need them cannot be made correct
by anything in this document:

| Compute gap | First graphics milestone that requires it |
|---|---|
| Root constants cover only one narrow shape | G1, for `FemeShaderResources::RootConstants` |
| A barrier inside a surviving branch is diagnosed, not split | G5 and G6, for patch and mesh workgroups |
| Divergent groupshared access is diagnosed | G5 and G6 |
| A `phi` live across a group-sync barrier cannot be spilled | G5 and G6 |

Status: three of these four rows were narrowed by compute work that landed
after this document's first draft, and the table above records the corrected
state. Roadmap step R12 landed `feme::cpu::RootConstantLoweringPass`, so root
constants are implemented — for the default `(b0, space0)` binding, a
non-array `dx.CBuffer`, and a constant row index only — and
`ResourceInfo::RootConstantSize` is genuinely populated; what G1 needs beyond
that is breadth, not a first implementation. Roadmap step R5 split a barrier
inside a *uniform, header-tested loop* and spilled ordinary values live across
a barrier, leaving only a barrier inside a surviving *branch* and a live
`phi`. Divergent groupshared access is unchanged. See feme/docs/Roadmap.md
§1.8.1 for the per-row priority these carry as graphics prerequisites.

G0 through G4 depend only on the compute middle end as it exists once root
constants work. G5 and G6 reuse the compute workgroup and barrier lowering
directly, so they inherit its restrictions rather than working around them.

## Summary

FeMe core should preserve shader-stage interfaces while importing DXIL and
SPIR-V, then canonicalize source-specific stage operations into a small raised
graphics contract. The CPU target should compile each programmable stage into
an immutable `CompiledStage`. A stage owns code and reflection but does not own
Vulkan or Direct3D objects.

The first graphics pipeline supports vertex and fragment shaders around a
tiled software rasterizer. Later milestones add patch tessellation, geometry,
amplification/mesh shading, and ray tracing without changing the ownership
boundary. API runtimes translate their pipeline state, resource views, vertex
input, framebuffer attachments, acceleration structures, and shader records
into FeMe's API-neutral descriptions. FeMe compiles and invokes programmable
stages; the software libraries perform tessellation, primitive processing,
rasterization, output merge, acceleration-structure traversal, and hit
selection.

```mermaid
flowchart LR
    DXIL[DXIL] --> Import[Import and raise]
    SPIRV[SPIR-V] --> Import
    Import --> Core[Canonical graphics IR and reflection]
    Core --> CPU[Shared CPU middle end]
    CPU --> Stage[CompiledStage]

    Vulkan[Vulkan runtime] --> Normalize[Normalized pipeline and resources]
    D3D[Direct3D runtime] --> Normalize
    Normalize --> Graphics[Software graphics executor]
    Normalize --> Ray[Software ray-tracing executor]
    Stage --> Graphics
    Stage --> Ray
    Graphics --> Image[Framebuffer images]
    Ray --> Image
```

There are three ownership layers:

1. **API runtimes** validate API objects and commands, translate pipeline
   state, manage synchronization and memory, and report capabilities.
2. **FeMe core and CPU target** preserve and compile shader semantics,
   resource operations, stage interfaces, waves, helper lanes, and
   derivatives.
3. **The software graphics executor** implements API-neutral fixed function
   from normalized immutable descriptions. API-specific corner cases remain
   in the frontend translation rather than leaking Vulkan or Direct3D types
   into this layer.

## Goals

- Compile conventional vertex and fragment shaders from both DXIL and SPIR-V.
- Provide explicit execution models for tessellation and geometry stages,
  amplification/task and mesh stages, and all programmable ray-tracing stages.
- Keep one raised graphics contract after source-format import.
- Reuse the CPU target's existing control-flow and SIMD phases.
- Define stage invocation and resource ABIs that work for JIT and AOT code.
- Preserve all metadata needed to link stages and execute system values,
  interpolation, derivatives, discard, depth, and coverage correctly.
- Share image, sampler, rasterization, and format code between the Vulkan and
  Direct3D software runtimes without sharing either API's object model.
- Share tessellation, mesh-output assembly, acceleration-structure traversal,
  and ray dispatch while retaining API-specific build and binding semantics in
  the frontends.
- Support deterministic reference execution and parallel tiled execution from
  the same compiled stage semantics.
- Fail unsupported stages, operations, formats, and malformed interfaces
  before native code executes.
- Keep one definition of each runtime structure. FeMe has not shipped, so
  graphics should correct the existing compute ABI in place rather than
  growing parallel versioned variants beside it.
- **Be sufficient for API conformance, not only for demos.** Both API
  runtimes now target full conformance for their respective APIs
  ([FeMeVulkanDesign.md](FeMeVulkanDesign.md)'s "Conformance Target": full
  Vulkan 1.4 including graphics and ray tracing;
  [FeMeWARPDesign.md](FeMeWARPDesign.md)'s equivalent Direct3D 12 target).
  Every milestone from G3 onward is therefore on a conformance critical
  path rather than optional: G5's tessellation/geometry stages, G6's
  mesh/task stages and G7/G8's ray query and ray-tracing pipelines each
  back an entire CTS group that reports zero failures today only because
  nothing is advertised. "Correctly `NotSupported`" stops being an
  acceptable end state for anything this document designs.

## Initial Non-Goals

- Tessellation, geometry, mesh/amplification, and ray tracing in the first
  executing graphics milestone. They are later milestones in this design
  (G5–G8), on the conformance critical path per the last Goal above, not
  permanently out of scope.
- Work graphs, video, or programmable blending.
- Presentation, swapchains, DXGI integration, or window-system integration:
  in scope for the API runtimes (Vulkan V8), but never in this core.
- Claiming Vulkan or Direct3D conformance *before it is measured*. Neither
  runtime may assert conformance, and the Vulkan ICD must continue to report
  a zero `VkConformanceVersion`, until the corresponding suites pass. This
  is a sequencing rule, not a scope limit: reaching those suites is the
  declared target of both runtimes.
- Performance parity with llvmpipe, SwiftShader, or WARP.
- A public cross-vendor shader ABI. These interfaces are internal FeMe
  implementation contracts and remain free to change until FeMe ships.
- Translating Vulkan semantics into Direct3D semantics or the reverse.
- Making API-specific pipeline objects part of FeMe core.

## Architectural Boundary

The API runtime must retain responsibility for:

- pipeline-layout/root-signature compatibility;
- descriptor-set or descriptor-heap lifetime and update rules;
- image creation, memory binding, subresource layout, and state transitions;
- render-pass/dynamic-rendering or render-target binding semantics;
- command ordering, barriers, queues, fences, and device loss;
- conversion of API enums and feature choices into normalized descriptions;
- truthful feature, limit, stage, and format reporting.

FeMe core and the CPU target own:

- stage identification and entry-point selection;
- input/output signature reflection and canonical stage operations;
- wave semantics, divergence, helper invocation behavior, derivatives, and
  quad operations;
- resource bounds checks and shader-visible image/sampler behavior;
- patch, mesh-workgroup, ray payload/attribute, and shader-call semantics;
- compiled-stage lifetime, artifact metadata, and invocation contracts.

The reusable graphics executor owns normalized fixed function:

- input assembly and vertex fetch;
- primitive assembly, clipping, viewport transform, and face determination;
- tile binning, sample coverage, and interpolation;
- fragment-quad formation and stage invocation;
- tessellation-coordinate generation and assembly of geometry or mesh outputs
  into the primitive stream;
- early/late depth and stencil, blending, logic operations, and attachment
  stores.

The reusable ray-tracing executor owns normalized acceleration-structure
build/refit helpers, traversal, instance transforms, procedural intersection,
hit selection, and scheduling of ray shader continuations. API runtimes still
own acceleration-structure objects, build-command validation, device-address
rules, shader-table/record interpretation, and synchronization.

The executor must not accept `VkGraphicsPipelineCreateInfo`,
`D3D12_GRAPHICS_PIPELINE_STATE_DESC`, or API handles. Each runtime lowers its
state into immutable FeMe descriptions and rejects combinations it cannot map
without changing semantics.

## Project and Library Boundaries

A tentative layout is:

```text
feme/
  include/feme/Graphics/          Stage and normalized pipeline interfaces
  include/feme/RayTracing/        Ray pipeline and traversal interfaces
  include/feme/Target/CPU/        CPU stage compilation and invocation ABI
  lib/Graphics/                   API-neutral software graphics executor
  lib/RayTracing/                 Acceleration structures and ray executor
  lib/Transforms/Graphics/        Raised graphics canonicalization/validation
  lib/Transforms/CPU/             Stage-aware CPU lowering and wrappers
  runtime/CPU/                    Image, sampler, and format helper bitcode
  test/Transforms/Graphics/       DXIL/SPIR-V convergence and validation tests
  test/Transforms/CPU/Graphics/   CPU lowering and execution tests
  unittests/Graphics/             Raster, interpolation, image, and format tests
  unittests/RayTracing/           Build, traversal, and continuation tests
```

`feme/lib/Transforms/CPU/` and `feme/runtime/CPU/` already exist; the rest are
new. Library names follow the existing convention in which the CMake target
mirrors the directory path (`FeMeTargetCPU`, `FeMeTransformsCPU`), giving
`FeMeGraphics`, `FeMeRayTracing`, and `FeMeTransformsGraphics`.

`FeMeGraphics` may depend on FeMe core, the CPU target, LLVM support, and the
portable threading library. It must not depend on Vulkan-Headers, Windows SDK
or WDK headers, DXGI, or an API loader. `libfeme_vulkan` and the FeMe Direct3D
software adapter depend on `FeMeGraphics`, not the reverse.

The graphics executor and CPU runtime helpers should remain independently
testable. Shader sampling belongs in linked helper bitcode because it executes
inside a compiled stage. Rasterization and output merge belong in the host
graphics library because they schedule stage invocations and operate on
pipeline state.

## Core Graphics Representation

### Stage identity

FeMe should introduce a source-independent `feme::ShaderStage` enumeration
covering:

```text
Vertex, Hull, Domain, Geometry, Fragment, Compute,
Amplification, Mesh, Library,
RayGeneration, Intersection, AnyHit, ClosestHit, Miss, Callable
```

The enumerator names follow Direct3D where the two APIs disagree on spelling
for the pre-raster stages (`Hull`, `Domain`, `Amplification`) and Vulkan where
Direct3D's spelling would be ambiguous in a software rasterizer (`Fragment`,
not `Pixel`). This is a naming choice, not a semantic one, and this document
uses "fragment" throughout; the Direct3D frontend maps `pixel` onto
`ShaderStage::Fragment`. Each enumerator has exactly one spelling in
reflection, diagnostics, and serialized artifacts.

This enumeration is reflection and pipeline data, not a replacement for LLVM
target triples. Stage information already survives import twice: DXIL raising
sets the `hlsl.shader` function attribute, and `feme::Driver` preserves the
recovered stage as the environment component of a
`dxil-unknown-shadermodelX.Y-<stage>` or `spirv-unknown-vulkan-<stage>` triple.
Those triple environments already spell every stage this design needs,
including `pixel`, `mesh`, `amplification`, `raygeneration`, and
`intersection`, and they must keep working unchanged for retargeting.

`feme::ShaderStage` is therefore a *validated projection* of that existing
information, recorded on the entry point as a `feme.shader.stage` attribute so
that stage selection is a checked enumeration rather than a string comparison.
Import derives it from the source-format stage and diagnoses any disagreement
with the module triple's environment. Existing `hlsl.shader` attributes remain
accepted, but CPU stage selection should stop using `isComputeEntryPoint`'s
comparison against `"compute"` as its fundamental model.

One module may contain several entry points. Selection is always explicit when
more than one compatible entry exists. A stage compile rejects a requested
entry whose declared stage does not match `StageCompileOptions::Stage`.

Status: implemented (roadmap R16). `feme::ShaderStage`, the
`feme.shader.stage` attribute, and their accessors live in
`feme/include/feme/Core/ShaderStage.h`; `feme::dxil::MetadataRaisingPass` and
the `spirv` -> `llvm` dialect conversion both record the attribute at import,
and `feme::cpu::PreparePass` takes the stage it selects as a
`feme::ShaderStage` (`feme-opt -feme-cpu-stage=<stage>`) instead of comparing
`hlsl.shader` against `"compute"`. Three details the sketch above leaves
open, decided by that implementation:

- **What "diagnosed against the module triple's environment" means per
  format.** A stage-specific DXIL profile (`cs`, `vs`, ...) fixes the
  environment before any entry point is examined, so an entry whose own
  `ShaderKind` property names a different stage is diagnosed directly. A
  `lib` profile -- and any triple whose environment names no stage at all --
  constrains nothing, since each entry point declares its own stage
  (`feme::isShaderStageCompatibleWithEnvironment`). SPIR-V has no separately
  authored triple to check against: FeMe *derives* the triple from the first
  entry point's execution model, but a `spirv.module` mixing entry points of
  several stages is not itself an error and is converted rather than
  diagnosed -- a single `VkShaderModule` is compiled once and may be
  referenced by several `VkPipelineShaderStageCreateInfo`s naming different
  `pName` entries of possibly different stages (several real
  `dEQP-VK.spirv_assembly.instruction.compute.{multiple_shaders,
  unused_variables,opname}.*` CTS modules do exactly this), so there is no
  single "the module's stage" to cross-check an individual entry against.
  Each entry point's own stage is still recorded and validated independently
  against whichever `VkPipelineShaderStageCreateInfo::stage` actually
  selects it at pipeline creation time, not against its sibling entry
  points' stages.
- **Entry points are selected by `(stage, Name)`, not by LLVM symbol.**
  `OpEntryPoint`'s Name is only required to be unique per Execution Model,
  so two entry points of different stages may legally share one Name while
  ending up on two distinct LLVM functions once MLIR's SPIR-V deserializer
  disambiguates their (module-wide-unique) symbols apart. The converted
  module therefore also carries each function's original, authoritative
  `OpEntryPoint` Name as a `feme.entry.name` attribute, and CPU stage
  selection resolves a requested `pName` via
  `feme::findFunctionByEntryPointName(Module, Name, Stage)` -- matching both
  the Name and the stage -- rather than a raw `Module::getFunction` lookup.
- **`hlsl.shader` remains the fallback, not just an accepted duplicate.**
  `feme::getShaderStage` prefers `feme.shader.stage` and falls back to
  `hlsl.shader`, so hand-written IR and modules raised before R16 keep
  selecting. `hlsl.shader` also keeps being *written* at import: LLVM's own
  DirectX and SPIRV backends read the stage from it, so it is a backend
  interface rather than a transitional spelling, and the two attributes
  differ deliberately for one stage (`hlsl.shader="pixel"` alongside
  `feme.shader.stage="fragment"`).
- **`ShaderStage::Library` is an enumerator like any other.** It is the stage
  a `lib` profile's entry point declares when it declares none of its own,
  which keeps every DXIL entry point mapping to exactly one enumerator.

### Signature reflection

Every entry point has an input and output signature. A signature element
records enough information to retain both source identity and executable
linkage:

| Field | Purpose |
|---|---|
| Direction | Input, output, patch input, patch output |
| Location | API-neutral user-varying location, when one exists |
| Semantic | DXIL semantic name and index, when source-visible |
| System value | Position, vertex ID, instance ID, primitive ID, depth, coverage, and peers |
| Component type | Signed, unsigned, float, or boolean plus logical bit width |
| Shape | First component, component count, rows/array count |
| Interpolation | Flat, perspective, no-perspective, centroid, sample |
| Frequency | Per-vertex, per-primitive, per-patch, or per-sample |
| Stream | Geometry output stream, reserved until that stage is implemented |
| Transform-feedback capture | `VK_EXT_transform_feedback` buffer/offset/stride an output element captures to, if any (roadmap H21a) |
| Transform-feedback instance layout | Rows per struct instance and the struct's byte stride for a leaf of an array-of-structs block member, so capture steps between instances by the stride (signature ABI v9) |

The core representation should use stable numeric element IDs within one
entry point. Canonical stage operations refer to those IDs; import metadata
maps IDs back to DXIL signature rows/columns or SPIR-V interface variables.
This avoids embedding semantic strings in every operation while retaining them
for Direct3D linkage and diagnostics.

DXIL import must preserve the input, output, patch-constant, and root-signature
information in `!dx.entryPoints` before `MetadataRaisingPass` removes the
source metadata. SPIR-V import must convert non-builtin `Input` and `Output`
variables, `Location`, `Component`, `Index`, interpolation decorations, and
per-primitive/per-patch decorations instead of rejecting them.

Pipeline linking is frontend-sensitive:

- Vulkan primarily links user varyings by location and component.
- Direct3D links compatible signatures by semantic name/index and system
  value rules.

The API runtime performs that linkage and supplies a `StageInterfaceMap` from
producer element IDs to consumer element IDs. FeMe validates type, width,
interpolation, and system-value compatibility but does not impose one API's
linkage rules on the other.

Status: the data model, its verifier, and its serialization round trip are
implemented (roadmap R17). `feme::SignatureElement`/`feme::EntrySignature`
and the enumerations for each field above live in
`feme/include/feme/Core/Signature.h`; `feme::verifySignature` checks the
structural invariants the model relies on (unique element IDs, an in-range
component shape, a supported bit width, a semantic index only alongside a
semantic name, and patch direction/frequency agreeing), and
`feme::serializeSignature`/`feme::parseSignature` round-trip it through a
versioned byte layout, following `feme::cpu::ArtifactInfo`'s
serialize/parse convention in `feme/include/feme/Target/CPU/ResourceInfo.h`.
Import wiring is not yet fully part of this: SPIR-V's `Input`/`Output`
interface variables (R19) do not populate this model yet -- they convert
instead of failing to legalize (see the Status note below), but nothing yet
feeds them into `feme::EntrySignature` (DXIL's `!dx.entryPoints` rows, R18,
already do -- see the next Status note), so no canonical stage operation
refers to an `ElementID` this model assigned yet.
`SignatureInterpolationMode`'s enumerators are deliberately DXIL's paired
(base mode, sampling qualifier) kinds rather than the five independent axes
the table above lists, so that R18 could map onto it without re-deriving the
pairing; `SignatureSystemValue` currently only names the vertex/fragment
builtins "Builtins and system values" describes, since later stages' system
values are out of scope until their own milestones.

Status: DXIL's half of import wiring is implemented (roadmap R18).
`feme::dxil::convertEntrySignature`
(`feme/include/feme/Transforms/DXIL/SignatureImport.h`) converts a
`!dx.entryPoints` entry's `Signatures` tuple into a `feme::EntrySignature`,
and `feme::dxil::MetadataRaisingPass` calls it, then attaches the result as
`!feme.signature` function metadata (via `setEntrySignature`), before
erasing `!dx.entryPoints` itself. DXIL numbers its input, output and
patch-constant signatures independently starting at 0, so the converter
renumbers `ElementID` by combined position rather than reusing DXIL's own
per-list IDs, which would otherwise collide across the three lists and
violate `verifySignature`'s uniqueness check. `SignatureInterpolationMode`
and DXIL's `InterpMode` map directly per the pairing above, with DXIL's
`Undefined` (an element interpolation does not apply to) collapsing onto
`Flat` alongside `Constant`; DXIL semantic kinds with no `SignatureSystemValue`
counterpart yet (tessellation, geometry/mesh and shading-rate builtins, and
`Target`, a fragment shader's ordinary render-target output) convert to
`None` rather than being dropped, keeping the row itself but not claiming a
system value FeMe does not model.

A hull shader's patch-constant signature is its own *output*; a domain
shader's is an *input* it consumes. `convertEntrySignature` takes the
entry's `feme::ShaderStage` to decide which, since DXIL's metadata does not
otherwise distinguish the two.

R18 also covers an entry's root signature: DXIL's `EntryRootSigTag` (12)
entry property, a raw serialized byte blob, is preserved verbatim as
`!feme.dxil.rootsignature` function metadata (`setRootSignature`/
`getRootSignature`). This preservation remains separate from interpretation.
W2(a)'s [RootBindingPlan](../include/feme/Transforms/DXIL/RootBindingPlan.h)
now provides owned, checked 1.0/1.1 reflection and an error-returning
`getRootBindingPlan` reader for that canonical metadata. It preserves
binding/visibility/sampler state and resolves table offsets, but does not
change stage execution or apply a root-driven CPU resource mapping.
Descriptor preparation, shader/root compatibility and runtime promise
enforcement remain under the
[Root Signatures and Descriptor Heaps](FeMeWARPDesign.md#root-signatures-and-descriptor-heaps)
design.

See `feme/lib/Transforms/DXIL/SignatureImport.cpp` and
`test/Transforms/DXIL/dxil-raise-metadata-signature.ll`/
`dxil-raise-metadata-patch-constant.ll`.

Status: SPIR-V's half of import is implemented differently (roadmap R19),
scoped to what the roadmap entry itself asks for -- converting non-builtin
`Input`/`Output` variables instead of failing to legalize, not (yet)
populating `feme::EntrySignature`. `feme::spirv::populateSPIRVToLLVMTargetTypeConversions`
and the `StageIOGlobalVariablePattern`/`StageIOAddressOfPattern` pair
(`feme/lib/Conversion/SPIRVToLLVM/SPIRVToLLVMPatterns.cpp`) convert a
non-builtin `Input`/`Output` `spirv.GlobalVariable` to an ordinary
`llvm.mlir.global` in the address space (7/8) LLVM's SPIRV backend expects
that storage class to use, recording its `Location`/`Component`/`Index`,
`VK_EXT_transform_feedback`'s `Offset`/`XfbBuffer`/`XfbStride` (roadmap
H21a), and boolean interpolation/`Patch`/`PerPrimitiveEXT` decorations as a
`feme.spirv.decorations` MLIR attribute
(`feme::spirv::getStageIODecorationsAttrName`); once
`mlir::translateModuleToLLVMIR` has produced a genuine `llvm::Module`,
`feme::spirv::attachStageIODecorations` (called from
`feme::SPIRVToLLVMTranslator::translate`, `feme/lib/Translate/SPIRV/
SPIRVToLLVMTranslator.cpp`) turns that attribute into real
`!spirv.Decorations` metadata on the matching `llvm::GlobalVariable` -- the
same shape `buildOpSpirvDecorations`
(`llvm/lib/Target/SPIRV/SPIRVUtils.cpp`) reads `OpDecorate`s back from (see
`llvm/test/CodeGen/SPIRV/linkage/hidden-interface-vars.ll`), verified
end to end through `llc`+`spirv-val`. `Input` collapses `spirv.mlir.addressof`
and the `spirv.Load` reading it into a single `llvm.load` at the
address-of site (mirroring how a builtin `Input` variable's `llvm.spv.*`
intrinsic result already works, since the two share one pointer-type
conversion rule and cannot be told apart by type alone); `Output` converts
to an ordinary pointer instead, there being no builtin `Output` variable to
collide with. Feeding these variables' element IDs into
`feme::EntrySignature` itself is left to R20 alongside the `feme.stage.*`
operation family below, which is what will actually consume them; MLIR's own
SPIR-V *deserializer* also does not yet parse `Component`/`Centroid`/
`Sample`/`PerPrimitiveEXT` from a real binary (an upstream MLIR gap this
conversion's own textual-IR-driven tests do not depend on). See
`feme/lib/Conversion/SPIRVToLLVM/SPIRVToLLVMPatterns.cpp`,
`feme/lib/Conversion/SPIRVToLLVM/StageIODecorations.cpp`, and
`test/Conversion/SPIRVToLLVM/spirv-to-llvm-stage-io.mlir`/
`test/Translate/SPIRV/spirv-to-llvmir-stage-io.mlir`.

**Deviation (roadmap H2a)**: neither R19 nor R20 covers a *builtin
interface block* -- a struct-typed `Input`/`Output` variable whose members
each carry their own `BuiltIn`/`Location` decoration via SPIR-V's
`OpMemberDecorate`, the shape glslang always emits `gl_Position`/
`gl_PointSize`/`gl_ClipDistance`/`gl_CullDistance` as (the implicit
`gl_PerVertex` block), rather than as standalone builtin variables the way
`buildStageIODecorationsAttr`/`BuiltInGlobalVariablePattern` both assume.
Neither pattern recognizes it: it is not a "non-builtin `Input`/`Output`
variable" (`StageIOGlobalVariablePattern`'s own scope), since its members
are builtins, and it is not a single "builtin variable" either
(`BuiltInGlobalVariablePattern`'s own scope, which maps one `BuiltIn`
decoration to one `llvm.spv.*` intrinsic call site, not a memory-backed
struct). The block still converts to an ordinary `llvm.mlir.global` via
`StageIOGlobalVariablePattern` (its per-variable `getBuiltInMapping` check
finds nothing to reject it on), but with no `!spirv.Decorations` metadata
at all, since `buildStageIODecorationsAttr` never looks at the struct
type's own per-member decorations. `feme::graphics::CanonicalizeStagePass`
requires that metadata to recognize a stage-IO global (see "Canonical
stage operations" below), so a `gl_Position` write is left completely
un-legalized -- confirmed against a real `dEQP-VK.multiview` run (454 of
838 cases, effectively every vertex shader in the suite; see "Roadmap H2a:
measured impact" in VulkanCTSReport.md). Tracked as roadmap rows H2c (the
SPIR-V import side: preserving per-member decorations) and H2d (the
`CanonicalizeStage.cpp` side: one `SignatureElement` per block member).

**Roadmap H2c**: `buildStageIODecorationsAttr`'s whole-variable read is
still exactly as narrow as the paragraph above describes -- a builtin
interface block still has no whole-variable `BuiltIn`/`Location` attribute
of its own for it to find. What changed is a second, parallel read:
`StageIOGlobalVariablePattern` now also checks whether the pointee is a
`mlir::spirv::StructType`, and if so walks its members'
`OpMemberDecorate`d decorations (`StructType::getMemberDecorations`,
already used by this same file's `isBufferBlockWritable` for a
storage-buffer block's `NonWritable` member decoration), recognizing the
same `BuiltIn`/`Location`/`Component`/`Index`/interpolation set the
whole-variable attribute does. The result is a second `llvm.mlir.global`
attribute, `feme.spirv.member.decorations` -- an `ArrayAttr` of
`(memberIndex, tuples)` entries, `tuples` in the same `(i32 decoration, i32
arg...)` shape the whole-variable attribute already uses -- which
`feme::spirv::attachStageIOMemberDecorations` turns into
`feme.spirv.MemberDecorations` metadata on the real `llvm::GlobalVariable`
once translation produces one. Unlike `!spirv.Decorations`, this metadata
kind has no real SPIR-V backend meaning: `OpMemberDecorate` decorates a
*type*, not a global variable, so there is nothing for LLVM's SPIRV
backend to attach a per-member decoration to at this granularity -- the
channel exists purely for `CanonicalizeStagePass` (roadmap H2d, not yet
implemented) to read. Since H2d has not landed, `isSPIRVStageIOGlobal`
still recognizes a stage-IO global purely by `!spirv.Decorations`'
presence, which a builtin interface block's global still does not carry
(only its new member-decorations metadata does) -- so `gl_Position`'s
write through `gl_PerVertex` is, as before, left completely un-legalized,
and the `dEQP-VK.multiview` numbers this row measured are unchanged from
H2's own baseline (0 pass / 499 fail / 339 not-supported); see "Roadmap
H2c: measured impact" in VulkanCTSReport.md.

**Roadmap H2d**: `isSPIRVStageIOGlobal` now also recognizes a global
carrying only `feme.spirv.MemberDecorations` (no whole-variable
`!spirv.Decorations`) -- the shape H2c's own builtin-interface-block
global produces -- and `canonicalizeSPIRVStage` decomposes it into one
`SignatureElement` per struct member, each keeping its own `BuiltIn`/
system-value identity (`gl_Position` -> `SignatureSystemValue::Position`;
`gl_PointSize`/`gl_ClipDistance`/`gl_CullDistance` -> `None`, since none has
a real ABI-field consumer downstream, the same "unmodeled system value"
treatment an unrecognized DXIL semantic already gets). A real
`dEQP-VK.multiview` run found the first landing's own model of "how a
block is loaded/stored" wrong: it assumed a single whole-aggregate load/
store (mirroring C8a's matrix/aggregate case), but real SPIR-V-derived IR
addresses each member -- and even each individual component of
`gl_Position` -- with its own scalar load/store instead, either a bare
global (SPIR-V's own offset-0 member access, which LLVM's constant-
`getelementptr` folding erases entirely) or a `getelementptr (i8, ptr
@block, i64 ByteOffset)` `ConstantExpr` (LLVM's own canonical byte-offset
form, not a struct-member-indexed `getelementptr`). `resolveStageIOAccess`/
`getStageIOBaseAndOffset` (`Value::stripAndAccumulateConstantOffsets` plus
the block's own `StructLayout`) resolve either shape back to the member,
row and component `loadStageIOValue`/`storeStageIOValue`'s existing
recursion needs. With that fix, `dEQP-VK.multiview` goes from 0/838 passing
to 78/838; see "Roadmap H2d: measured impact" in VulkanCTSReport.md for
the full breakdown of what remains (three already-tracked buckets, three
new ones spun off as roadmap rows H2e/H2f/H2g).

**Roadmap H2e**: unlike DXIL's `loadInput`/`storeOutput` split (where an
output is genuinely write-only), SPIR-V's `Output` storage class permits
reading back a value already written earlier in the same invocation --
`input_instance`'s own vertex shader does exactly this
(`gl_Position.y += 1.0f;` guarded by an `if`, GLSL's own compound-assignment
sugar for a read-modify-write). `feme.stage.input.load`/`.output.store`'s
Input-vs-Output dichotomy has no representation for "read back what this
invocation already wrote", so the read-back was lowered into a
wrong-direction `feme.stage.input.load`, correctly diagnosed (and
rejected) by `ValidateStagePass`. `canonicalizeSPIRVStage` now routes
every `Output`-direction leaf scalar (one per (`ElementID`, `Row`,
`Component`) -- the same granularity `loadStageIOValue`/
`storeStageIOValue`'s existing recursion already decomposes every access
to) through its own shadow `AllocaInst` (`ShadowValueMap`) instead: every
rewritten store also writes through to its own shadow alloca, and a
read-back load is redirected to read from it rather than emitting a
`feme.stage.input.load` at all. Once every instruction in the function has
been rewritten, `llvm::PromoteMemToReg` converts every shadow alloca to
SSA form, resolving each read-back to the dominance-correct reaching
store -- inserting a `phi` for a real control-flow join, exactly the SSA
construction a compiler's own `mem2reg` pass performs for a local
variable, which a linear "last stored value" scan could not do correctly
in general (a read-back on one control-flow path is not necessarily
dominated by a write on another). A real `dEQP-VK.multiview` re-run
confirms the root cause is gone (the `'... refers to element N with the
wrong direction'` diagnostic no longer occurs anywhere in the group), but
does not turn `input_instance` green on its own: all 24 cases now build
and run to completion, landing in the same `Fail (Fail)` image-comparison
bucket roadmap H2g already tracks, rather than failing earlier at
`vkCreateGraphicsPipelines`. See "Roadmap H2e: measured impact" in
VulkanCTSReport.md for the full breakdown.

**Roadmap H21a**: `SignatureElement` gains three new fields --
`XfbBuffer` (`std::optional<uint32_t>`, unset unless the element captures
to a `VK_EXT_transform_feedback` buffer), `XfbOffset`, and `XfbStride`
(both plain `uint32_t`, meaningless -- and required to be `0` by
`verifySignature`'s new `checkXfbCapture` rule -- unless `XfbBuffer` is
set) -- mirroring the table's existing "Stream" row's own reserved-until-
implemented shape. `SignatureAbiVersion` moves 4 to 5 and
`NumFixedFieldsPerElement` 18 to 22 accordingly, both `serializeSignature`/
`parseSignature` appending the four new fields at the end of each
element's record per this model's established versioning convention (every
prior version bump appends rather than interleaves). The SPIR-V decoration
codes involved (`Offset` 35, `XfbBuffer` 36, `XfbStride` 37) are already
generically deserialized by MLIR's own SPIR-V importer exactly like
`Location`/`Component`/`Index` are (plain `IntegerAttr`s named `offset`/
`xfb_buffer`/`xfb_stride`), so `buildStageIODecorationsAttr` forwards them
unconditionally with no new MLIR-side work, and
`feme::graphics::CanonicalizeStagePass`'s `parseSPIRVDecorations` reads
them back into the three new fields the same way it already reads
`Location`/`Component`/`Index`. This is plumbing only: no feature bit,
extension advertisement, or actual transform-feedback buffer capture
exists yet (`checkXfbCapture` never runs during real Vulkan traffic, since
nothing sets `XfbBuffer` outside a SPIR-V module that already carries the
`TransformFeedback` capability, which this ICD does not yet accept -- see
"Roadmap H21a: measured impact" in VulkanCTSReport.md, expecting no CTS
delta). Remaining `VK_EXT_transform_feedback` work -- entry points,
pipeline creation's `VkPipelineRasterizationStateStreamCreateInfoEXT`,
actual buffer-write capture, queries, and multi-stream capture -- is
tracked as roadmap rows H21b through H21f.

### Canonical stage operations

After source raising, graphics behavior should be expressed by a small family
of canonical, typed operations represented as named calls until LLVM has an
appropriate intrinsic:

```text
feme.stage.input.load(element, row, component, vertex)
feme.stage.output.store(element, row, component, value, vertex)
feme.stage.patch.load(...)
feme.stage.patch.store(...)
feme.stage.discard(condition)
feme.stage.demote(condition)
feme.stage.is_helper()
feme.stage.derivative.x.fine(value)
feme.stage.derivative.y.fine(value)
feme.stage.derivative.x.coarse(value)
feme.stage.derivative.y.coarse(value)
feme.stage.quad.read(value, direction)
feme.stage.interpolate.at.centroid(element, component)
feme.stage.interpolate.at.sample(element, component, sample)
feme.stage.interpolate.at.offset(element, component, offset)
feme.stage.emit(stream)
feme.stage.cut(stream)
feme.stage.patch.tessfactor.store(edge-or-inside, index, value)
feme.stage.mesh.set_output_counts(vertices, primitives)
feme.stage.mesh.vertex.store(element, vertex, component, value)
feme.stage.mesh.primitive.store(element, primitive, component, value)
feme.stage.mesh.indices.store(primitive, indices)
feme.stage.mesh.dispatch(groups, payload)
feme.ray.trace(acceleration-structure, flags, mask, ray, payload)
feme.ray.report_hit(t, hit-kind, attributes)
feme.ray.ignore_hit()
feme.ray.accept_hit_and_end_search()
feme.ray.call_shader(index, parameters)
feme.ray.sysval.*(...)
feme.ray.query.*(...)
```

Three families are deliberately separate from `feme.stage.*`:

- `feme.image.*` and `feme.sampler.*` cover the load, store, sample, gather,
  query, and atomic operations described under [Images and
  Samplers](#images-and-samplers). They are not stage operations because they
  are legal in compute as well, and because their lowering target is linked
  helper bitcode rather than a stage wrapper.
- `feme.ray.sysval.*` covers ray system values (world and object ray origin
  and direction, `TMin`, current `T`, hit kind, instance and geometry
  indices, primitive index, ray flags, and the object/world transforms).
  These are invocation state supplied by the traversal executor, not
  signature elements, so they do not appear in the signature model even
  though they are system values in the source languages.
- `feme.stage.interpolate.at.*` is the pull model (HLSL
  `EvaluateAttributeAt*`, SPIR-V `InterpolateAt*`). It is distinct from the
  declared interpolation applied to `feme.stage.input.load`, because it
  re-evaluates an attribute at a caller-chosen location and therefore
  requires the wrapper to retain interpolation planes rather than only
  interpolated values.

`fwidth` and its variants are not canonical operations; they are expressed as
absolute values and a sum of the coarse or fine derivative operations above.
Fragment barycentric access is not yet canonicalized and is not part of the
first advertised capability set.

Only operations required by implemented stages are legal. The initial vertex
path needs input loads and output stores. The initial fragment path adds input
loads, output stores, discard/demote, derivatives, and quad reads. Later
milestones legalize patch, stream-emission, mesh-output, and ray operations only
for their corresponding stages. Validation also enforces uniformity rules such
as mesh output counts being set once per workgroup and payload/attribute sizes
matching the ray pipeline layout.

These calls are not the final CPU ABI. A graphics canonicalization pass
validates constant element IDs and component ranges, rewrites DXIL
`loadInput`/`storeOutput` and SPIR-V interface-variable accesses, and leaves a
source-independent module for target lowering. A non-CPU backend may lower the
same operations differently.

Status: implemented for the vertex and fragment stages (roadmap R20,
**completing G0**). `feme::StageOpKind`/`getOrInsertStageOp`/the
`createStage*` builders and matchers (`feme/include/feme/Core/StageOps.h`)
declare the `feme.stage.*` family as named calls, mangled per overload the
same way DXIL's own `dx.op.*` calling convention is (e.g.
`feme.stage.input.load.f32`). A new `FeMeTransformsGraphics` library
(`feme/lib/Transforms/Graphics`) provides the canonicalization and
validation passes this section calls for:

- `feme::graphics::CanonicalizeStagePass` (`feme-graphics-canonicalize-stage`)
  rewrites a vertex/fragment entry point's DXIL- and SPIR-V-derived stage IR
  into `feme.stage.*`. On the DXIL side, it raises `loadInput`(4)/
  `storeOutput`(5) directly (neither has an LLVM intrinsic form for
  `feme::dxil::OpRaisingPass` to raise through, since both need the entry's
  `!feme.signature` to resolve their signature-ID operand to an `ElementID`
  -- context that context-free pass does not have), along with
  `IsHelperLane`(221) and the pull-model interpolation family
  (`EvalCentroid`/`EvalSampleIndex`/`EvalSnapped`, opcodes 89/88/87); it also
  renames the `llvm.dx.discard`/derivative/quad-read intrinsic calls
  `OpRaisingPass` already produces into their `feme.stage.*` peers. On the
  SPIR-V side, it rewrites a non-builtin `Input`/`Output` stage-IO global's
  load/store (address space 7/8 with `!spirv.Decorations` metadata, from
  roadmap R19) into `feme.stage.input.load`/`output.store`, building and
  attaching the entry's `feme::EntrySignature` from those decorations along
  the way -- the piece R19's own status note explicitly left to this
  milestone -- and renames the analogous `llvm.spv.discard`/derivative/
  quad-read intrinsics the same way (mapping the unconditional
  `llvm.spv.discard` onto a constant-true `feme.stage.discard`, and SPIR-V's
  implicit-precision `llvm.spv.ddx`/`.ddy` conservatively onto the *fine*
  derivative variant, since DXIL has no implicit-precision op to pair it
  with). Roadmap E11 added `llvm.spv.demote.to.helper.invocation`
  (SPIR-V's `OpDemoteToHelperInvocation`, which needed a new MLIR
  `spirv.DemoteToHelperInvocation` op upstream before it could even be
  imported at all) to this same renaming, onto a constant-true
  `feme.stage.demote` -- unconditional exactly like `discard`, but not a
  terminator, matching the op's own non-terminating semantics. Roadmap E12
  similarly needed a new MLIR `spirv.TerminateInvocation` op for SPIR-V's
  `OpTerminateInvocation`, but that op's own `SPIRVToLLVMPatterns.cpp`
  conversion (not this pass) already lowers it directly to the same
  `llvm.spv.discard` call `OpKill` uses, followed by an explicit
  `llvm.return` (`OpTerminateInvocation`, unlike `OpDemoteToHelperInvocation`,
  is a true terminator), so this pass needs no changes of its own: the
  existing `llvm.spv.discard` renaming above already covers it. Roadmap C8
  taught the SPIR-V-side rewrite a matrix/array-typed (`ArrayType` of
  column vectors, the shape SPIRVToLLVM's `spirv.MatrixType` conversion
  produces, see SPIRVToLLVMPatterns.cpp) or single-member-struct-wrapped
  variant (glslang's own shape for a `varying`-block *member*, even a
  scalar/vector/matrix one -- e.g. a `mat4x2` member becomes the LLVM type
  `{ [4 x <2 x float>] }`): the struct wrapper is peeled first
  (`peelSingleMemberStruct`), and the resulting scalar/vector/array value
  is recursively decomposed into one `feme.stage.input.load`/
  `output.store` per (row, component), the same shape a plain vector
  already used, one level further out (`loadStageIOValue`/
  `storeStageIOValue`). The signature element gets `RowCount` set to the
  matrix's column count (1 for a plain scalar/vector, unchanged from
  before).
- `feme::graphics::ValidateStagePass` (`feme-graphics-validate-stage`)
  diagnoses (through `LLVMContext::emitError`, never rewrites) a
  `feme.stage.*` call whose element/row/component operands are non-constant,
  refer to an unknown element, use the wrong `SignatureDirection`, or fall
  outside the element's declared row/component range, and any stage
  operation that is not legal for the entry's declared stage (e.g. `discard`
  in a vertex shader).

Both passes are registered in `feme-opt`; see
`test/Transforms/Graphics/*.ll` and
`unittests/Transforms/Graphics/{CanonicalizeStage,ValidateStage}Test.cpp`.
Left for later milestones, matching "only operations required by
implemented stages are legal" above: the patch, stream-emission, mesh-output
and ray operation families; arrays/structs of stage-IO variables (the same
limitation R19's SPIR-V conversion already has); and mesh output-count/ray
payload-size uniformity validation, which needs those later operation
families to exist first. (SPIR-V's `demote`/`is_helper` are *not* on this
list: roadmap E11 already covers `demote` via `llvm.spv.demote.to.helper
.invocation`, and roadmap L270 covers `is_helper` -- since SPIR-V has no
`OpIsHelperInvocationEXT`-shaped intrinsic of its own for `OpRaisingPass`
to raise from the way DXIL's `IsHelperLane` opcode has, this pass instead
recognizes the plain `BuiltIn HelperInvocation` (`gl_HelperInvocation`)
global glslang lowers `gl_HelperInvocation` reads to, and rewrites its
loads directly into `feme.stage.is_helper()`, bypassing the ordinary
stage-IO-global/`SignatureElement` path entirely.)

Roadmap H4a extended `CanonicalizeStagePass` from the vertex/fragment-only
`run` filter above to also reflect `TessellationControl`/
`TessellationEvaluation` entry points, closing R19's own tessellation gap
the same way this milestone closed it for vertex/fragment. A domain
(tessellation-evaluation) entry point needs no new mechanism -- it is
already a single FeMe stage, `DomainWrapperPass`'s -- but a SPIR-V
tessellation-*control* entry point is not: it is one SPIR-V function that
writes both its own per-vertex outputs and the patch-constant
`TessLevelOuter`/`TessLevelInner` factors, typically separated by one
`OpControlBarrier` (imported as
`llvm.spv.group.memory.barrier.with.group.sync`), whereas FeMe's D3D-shaped
hull ABI needs *two* separately compiled entries, discriminated by
`feme::cpu::isPatchConstantPhase`'s `SignatureDirection::PatchOutput` test
(`HullWrapperPass` for the control-point phase, `PatchConstantWrapperPass`
for the patch-constant phase). `splitTessellationControlEntry`
(CanonicalizeStage.cpp) performs that split at reflection time, before
either CPU wrapper ever sees the function: it requires exactly one
group-sync barrier call in the entry, splits the CFG at that call via
`splitBasicBlock`/`CloneBasicBlock`, and clones the post-barrier region into
a new `<name>.patchconstant` function, diagnosing (rather than
mis-splitting) multiple barriers or multiple entry edges into the
post-barrier region. A *zero*-barrier entry is not automatically a
diagnostic: `OutputVertices == 1` (a single control-point invocation)
needs no cross-invocation synchronization at all, so a real
tessellation-control shader shaped that way legally never emits a
barrier, yet is still semantically a patch-constant phase in its own
right -- there is only one control point, so nothing meaningfully
distinguishes "per control point" from "per patch" here. Roadmap H4f
handles this shape: `isPatchConstantOnlyEntry` recognizes it (every
address-space-8 store the entry makes is patch-frequency --
`Patch`-decorated or a tess-factor `BuiltIn`) and
`splitBarrierlessTessellationControlEntry` clones the *whole* entry as
`<name>.patchconstant`, replacing the original with a trivial
`ret void` control-point stub, rather than treating the absence of a
barrier as an error; an entry with no barrier that writes no
patch-frequency output at all is left unsplit exactly as before
(diagnosed downstream instead). Roadmap H9c extended this to a third,
genuinely-mixed shape: a no-barrier entry writing *both* a patch-frequency
tess-factor and an ordinary per-vertex output -- the shape essentially
every real GLSL tessellation-control shader takes, since a
`layout(vertices = N) out;` shader legally omits the barrier only by
guarding its tess-factor write with `if (gl_InvocationID == 0)` and
writing its own per-vertex output(s) unconditionally, with no
synchronization needed between the two in either direction. Unlike
`isPatchConstantOnlyEntry`'s whole-function clone above,
`splitBarrierlessTessellationControlEntry` prunes *both* clones down to
their own frequency's stores (`pruneStageIOStoresByFrequency`) rather than
leaving either unpruned: this is sound for the same "no barrier means no
cross-invocation dependency" reason the zero-barrier case is sound at
all, and avoids the misclassification hazard an earlier, rejected
whole-function-clone design (considered at H4f but not implemented) would
have hit -- `classifySPIRVElement`'s `HullPatchConstant`-phase branch
treats any non-`Patch`-decorated address-space-8 write as a captured
cross-barrier value's read-back (`Direction::Input`, never a store), so
an unpruned per-vertex store surviving into the patch-constant clone
would have been misclassified, which is exactly the defect roadmap H9c
found and fixed.

Roadmap L243 closed a further gap in both shapes above: neither
`isPatchConstantOnlyEntry`'s whole-function clone nor
`pruneStageIOStoresByFrequency`'s frequency-based store pruning ever
reasoned about a side effect that is *not* a classified stage-IO store --
an `AtomicRMWInst`/`AtomicCmpXchgInst` (as SPIR-V's `OpAtomicIAdd` lowers
to, e.g. a storage-buffer invocation counter), or a store through a
pointer that resolves to neither a stage-IO global nor a
function-local `alloca`. Such a side effect must run exactly once per
real GLSL invocation, same as the entry's own per-vertex stage-IO
writes, but is invisible to both existing mechanisms: the
whole-function-clone shape moved it into the once-per-patch clone
alone (running it once per patch instead of once per invocation), and
the frequency-pruning shape left it untouched in *both* clones
(running it an extra, spurious time per invocation). `splitBarrierless
TessellationControlEntry` now checks a new `hasNonStageIOSideEffect`
predicate on the original entry before choosing which shape to take:
the whole-function-clone shape is skipped whenever the predicate is
true (falling through to the frequency-pruning shape instead, so a
real, non-empty control-point clone survives to host the side
effect), and the frequency-pruning shape now additionally calls a new
`pruneNonStageIOSideEffects` on the patch-constant clone only, since
the control-point clone's own copy of the side effect already runs
with the correct once-per-invocation multiplicity.

Roadmap H4c closed this
row's original remaining gap -- an SSA value defined before the barrier and
read back after it, the common real shape a per-patch tessellation factor
computed from control-point-body data takes -- by threading each such
captured value through a synthetic patch-scoped storage location rather
than diagnosing it: for every value the cloned post-barrier region still
references, the pass creates one new address-space-8 (`Output`-storage-
class) `GlobalVariable` with a synthetic, collision-free `Location`
decoration (`computeNextSyntheticLocation`), stores the captured value into
it immediately after the value's own definition in the control-point phase,
and loads it back at the top of a new `patchconst.captures` block prepended
to the patch-constant phase. This needed no new linking mechanism:
`classifySPIRVElement` already classifies such a global as an ordinary
per-vertex `Output` element in the control-point phase and as an ordinary,
non-`FromInputPatch` `Input` element in the patch-constant phase -- the
same "OutputPatch" shape a real `gl_out[]` read-back after the barrier
already takes -- so `PatchPipeline.cpp`'s existing `Location`-based
`HullToPatchConstant` link (`linkStageElements`) picks up the new pair
automatically. This is sound unconditionally, not merely for the common
case: SPIR-V only gives cross-invocation reads defined behavior *after* a
barrier, so anything computed before the one barrier this pass splits at
can only depend on the current invocation's own state, never another
invocation's, by the source language's own rules -- unlike this row's other
considered option, re-materializing/cloning the pre-barrier computation
into the patch-constant phase, which would only be sound when that
computation itself reads no other invocation's per-vertex output.
This is a different mechanism from the "generalize `EntryWrapperPass`'s
barrier-region-splitting machinery to the control-point batch ABI" item
`HullWrapperPass`'s own file comment and the G5 section above still list as
deferred: that item is about a control-point phase (as *received* by
`HullWrapperPass`, already a single FeMe-shaped entry) that itself contains
a barrier because one control point must read a sibling's output;
`splitTessellationControlEntry` instead removes SPIR-V's barrier before
`HullWrapperPass` ever runs, by construction (a real tessellation-control
shader's barrier always separates the per-vertex phase from the
patch-constant phase, never occurs *within* the per-vertex phase alone), so
it does not close that deferred item -- `HullWrapperPass` still diagnoses a
barrier reaching it as unsupported, exactly as before. `CanonicalizeStage.cpp`
also now maps SPIR-V's tessellation execution modes (`Triangles`/`Quads`/
`Isolines`, `SpacingEqual`/`SpacingFractionalEven`/`SpacingFractionalOdd`,
`VertexOrderCw`/`VertexOrderCcw`, `PointMode`, `OutputVertices`, captured by
`ConvertSPIRVToLLVMPass`'s `collectEntryPoints`/`applyEntryPointAttributes`
into `feme.tessellation.*` passthrough attributes) onto
`feme::graphics::TessellationState` fields via
`feme::graphics::getTessellationState` (Graphics/Tessellation.h/.cpp) --
returning only the subset of fields one entry point's attributes can
supply, since the evaluation-only fields (domain/spacing/winding/point
mode) and the control-only field (output control point count) never
co-occur on the same SPIR-V entry point; assembling a complete
`TessellationState` from both compiled stages plus
`VkPipelineTessellationStateCreateInfo::patchControlPoints` is H4b's job --
and `BuiltIn` `TessLevelOuter`/`TessLevelInner`/`TessCoord`/`PatchVertices`/
`InvocationId` onto `SignatureSystemValue::TessFactorEdge`/`TessFactorInside`/
`DomainLocation`/`PatchVertices`/`OutputControlPointID` (the latter two pairs
literal enumerator aliases, matching SPIR-V's spelling to the existing
D3D-derived system values one-for-one rather than adding parallel ones).

#### Status (roadmap L347): a genuine self-indexed read-then-write of a per-vertex `Output` across the barrier split

`classifySPIRVElement`'s `HullPatchConstant`-phase branch (for a
non-`patch`-decorated address-space-8 global) only ever recognized two
shapes: a pure cross-barrier read-back of another invocation's own
already-written value (`Input`), or this phase's own, newly-produced
per-vertex write (`Output`, when `HasStoreInPhase`). It had no case for a
*third* shape: a genuine self-indexed *read-then-partial-write* of the
*same* per-vertex `Output`, entirely within the patch-constant phase
itself -- GLSL's `gl_out[gl_InvocationID].gl_Position.xy = (... +
gl_out[gl_InvocationID].gl_Position.xy) / ...`, found via `misc_draw.
tess_factor_barrier_bug`. Such an element still correctly classified
`Output` (its own later write is real and must still be visible to the
domain stage, exactly like any other per-vertex output), but the read
*before* that write has no dominating store to recover an SSA value from
within this phase's own function: `splitTessellationControlEntry` left
the real pre-barrier write behind in the *other* (control-point) phase's
own function clone, so `ShadowValueMap`'s per-function shadow alloca,
promoted via `PromoteMemToReg`, correctly (per plain SSA rules)
synthesized `undef` for that read -- directly observed as `NaN` in this
test's own rendered output (confirmed via a new `FEME_DUMP_IR_POSTCANON`
env-gated dump, `GraphicsPipeline.cpp`, of FeMe's own post-canonicalization
LLVM IR immediately after `CanonicalizeStagePass` runs, mirroring the
pre-existing `FEME_DUMP_IR_PRECANON`).

**Fix**: rather than changing `classifySPIRVElement`'s classification
(the element genuinely *is* `Output` -- that direction is correct), seed
`ShadowValueMap`'s scalar shadow alloca with this invocation's own
already-committed value the first time it is created, for exactly this
phase. A new `StageOpKind::OutputLoad`
(`feme.stage.output.load(element,row,component,vertex) -> value`,
`StageOps.h`/`.cpp`) is the load-side counterpart of the existing
`OutputStore`: unlike an ordinary `InputLoad`, its `vertex` operand is
always a constant `0` at every call site it is ever emitted from --
`PatchConstantWrapper.cpp`'s new `lowerPatchConstantOutputLoad` always
addresses *this lane's own* flat invocation index instead (mirroring
`lowerPatchConstantSystemValue`'s `OutputControlPointID` self-addressing),
reading back the *same* `PerVertexOutputs`/`PerVertexOutputLayout`
structure-of-arrays storage (`L339`'s own addition) the sibling
`lowerPatchConstantOutputStore`'s `PerVertex` case writes. `ShadowValueMap`
gained a `SeedFromOutputLoad` constructor flag (set only when `Stage ==
Hull && Phase == HullPatchConstant`): the first time its scalar
(constant-`Row`/`Component`) alloca path creates an entry for an
`Output`-direction element (per `Sig.Elements[ElementID].Direction`), it
immediately stores a `createStageOutputLoad(...)` result into it, right
after the `alloca` itself, before any rewritten load/store in the
function body runs. This is unconditional -- every `Output`-direction
element reaching this phase's classification is, by construction,
guaranteed a real store later in this same function
(`classifySPIRVElement` only reaches that branch when `HasStoreInPhase`),
so a genuinely never-self-read element's seed is just a dead store
`PromoteMemToReg` folds away with no surviving use, identical to if it
had never been seeded. Only the scalar (promotable) shadow-alloca path
is seeded; `ShadowValueMap`'s non-promotable `DynamicAllocas` fallback
(for genuinely dynamic `Row`/`Component` indices) is not -- a documented
remaining gap, not yet hit by any known CTS case.

Four other files needed a matching case added for the new op kind, all
exhaustive `switch`es over `StageOpKind`: `SIMDize.cpp` (`widenStageOp`'s
own dispatch switch, treating `OutputLoad` exactly like `InputLoad` --
plain per-lane widening, its `element` operand kept scalar via
`FirstOperandIsElementID`), `ValidateStage.cpp` (`isStageOpLegalForStage`
and its own per-kind operand-validation switch -- not yet reachable,
since `ValidateStagePass` does not validate the hull stage at all, mirroring
existing "not yet reachable" entries for other hull/task-only kinds), and
`WaveUniformity.cpp` (treated identically to `InputLoad`: a per-lane
divergent read, `NeverUniform`). `Linearize.cpp`/`ReferenceLowering.cpp`
needed no change: neither lists `InputLoad` either, confirming a plain
value-producing stage-IO load is already handled generically by both.

#### Bounded patch-local multiphase tessellation-control programs

The compiler now accepts multiple unconditional workgroup barriers when the
entry declares 1 through `MaxPatchControlPoints` output control points and
accesses only stage I/O and static invocation-local allocations. The existing
zero-/one-barrier split remains unchanged. Barriers inside cycles, conditional
barriers, subgroup-dependent operations, external mutable memory, volatile or
atomic accesses, dynamic allocations, and uninlined calls remain diagnosed.
This is a conservative execution subset, not a feature-advertisement change.

`buildTessellationPatchProgram` creates one clone per output invocation,
substitutes its constant invocation ID, and weaves the clones' phase edges:
all invocations complete phase K before any enters phase K+1. Every invocation
retains its own SSA definitions and local allocations across all boundaries.
All clones share activation-local allocations for control-point and patch
outputs, so neighbor reads and mutable patch values observe the actual preceding
phase's writes. Stage-output pointers become private frame pointers during
cloning; retaining their stage address space would incorrectly classify them as
uniform during SIMD lowering. The original outputs are committed only after the
last phase. Code expansion is bounded by the existing 32-control-point limit.

The generated `<entry>.patchconstant` carries the internal
`feme.tessellation.patch_program` attribute. Both hull-wrapper selection and the
patch-constant wrapper honor it even if no `PatchOutput` element exists. The
wrapper invokes this entire program once per patch, with only lane 0 active,
and commits per-vertex stores using their explicit control-point operand rather
than the physical lane's own invocation index. The original control-point entry
becomes empty; existing `InputPatch`, per-vertex-output, and patch-output
linkage/ABIs still carry the real inputs and completed outputs. No runtime
phase-list ABI or temporary pointer escape is introduced.

The native six-barrier regression verifies 32 control points at widths 4 and 8,
with shared patch writers, neighbor reads, both SSA and allocation-backed values
surviving boundaries, repeated patches with different inputs, and output guards.
The actual `dEQP-VK.tessellation.shader_input_output.barrier` also passes. General
resource-sharing or cyclic multiphase execution still needs broader scheduling;
the historical phase-list survey below remains an alternative for that work,
not the implementation of this bounded subset.

#### Historical scoping (roadmap L344 item 2 / L346): multiple-group-sync-barrier tessellation-control entries

The following survey describes the former two-phase limitation, before the
bounded patch-program lowering above.

`splitTessellationControlEntry` (above) requires *exactly* one group-sync
barrier, diagnosing (`F.getContext().emitError`) any entry with more than
one. A real GLSL tessellation-control shader is not required to have only
one: `dEQP-VK.tessellation.shader_input_output.barrier` compiles a shader
with several (6), each pair of barriers bracketing a region that reads
back another invocation's own write from the region before it -- a
genuine N-phase pipeline, not just the 2-phase (control-point,
patch-constant) split this pass currently performs. This item scopes what
supporting that would need, without implementing it (see `L344`'s/`L346`'s
own `VulkanCTSReport.md`/`Roadmap.md` entries for status).

(Roadmap L347 correction: an earlier revision of this section also listed
`misc_draw.tess_factor_barrier_bug` here, alongside `shader_input_output.
barrier`, as if both needed this same N-phase generalization. That was
wrong: `tess_factor_barrier_bug`'s own TCS has exactly *one* group-sync
barrier -- `splitTessellationControlEntry` already accepts it without
diagnosing anything. Its real, distinct bug (fixed by `L347`) was
`classifySPIRVElement`'s `HullPatchConstant` branch having no case for a
genuine *self-indexed read-then-write* of the same per-vertex `Output`
within the post-barrier phase itself (`gl_out[gl_InvocationID].gl_
Position.xy` read back, then partially overwritten, both after the one
barrier) -- see that section's own new `ShadowValueMap`/`StageOpKind::
OutputLoad` write-up below. `shader_input_output.barrier` remains the
only CTS case genuinely requiring the N-phase (more-than-one-barrier)
generalization this section still scopes.)

**What currently hard-codes "exactly 2 phases":**

- `splitTessellationControlEntry` itself: finds *all* barriers but only
  ever splits at exactly one, erroring otherwise (`CanonicalizeStage.cpp`).
  Generalizing this to split at every barrier, in order, producing N+1
  regions (not just 2), is mechanically the smallest piece of this
  item -- the existing single-split machinery (block-splitting,
  reachability-flood region detection, one-entry-edge validation) already
  generalizes per-boundary with no new algorithm needed, just a loop over
  barriers instead of a single `Barriers[0]`.
- The "captured value" mechanism (threading a pre-barrier SSA value across
  the *one* boundary via a synthetic global) is currently anchored
  entirely to the single hull-to-patchconstant boundary. Each of the N-1
  boundaries in an N-phase split needs its own independent capture pass:
  a value defined in phase K and used in phase K+1 (or any later phase)
  needs its own synthetic global at that specific boundary, not
  necessarily the same one another boundary's own capture might reuse.
  Values captured across *multiple* boundaries (phase K's value read in
  phase K+2, skipping K+1 entirely) need either re-threading through an
  intermediate phase's own synthetic global (store/load-through, a
  "relay" global) or a separate global visible across the whole span --
  the former matches the existing per-boundary mechanism better, at the
  cost of one extra store/load pair per intermediate phase for a
  value that outlives it.
- `PatchPipelineStages`/`PatchPipelineLinkage` (`PatchPipeline.h`) are
  fixed, 2-member structs (`Hull`/`PatchConstant` compiled stages, a fixed
  set of named link tables between exactly those two). An N-phase split
  needs these generalized to an ordered list of N compiled phases plus
  N-1 link tables (one per adjacent boundary), with `runPatchPipeline`
  (`PatchPipeline.cpp`) looping over that list instead of its current
  fixed two-step sequence (build hull input storage, invoke hull, build
  patch-constant input storage via the hull-to-patchconstant links,
  invoke patch-constant).
- `classifySPIRVElement`'s `HullPatchConstant`-phase branch
  (`CanonicalizeStage.cpp`) and `copyLinkedPatchFrequencyElements`'s own
  diagonal-gather (`StageLink.cpp`, roadmap `L344` item 1) both reason
  about "the hull phase" and "the patch-constant phase" as the only two
  possible phases a stage-IO element's read/write can belong to. Each
  would need to become phase-K-aware (which of the N phases produced this
  element's value, which phase(s) read it back) rather than a fixed
  two-way distinction.
- `GraphicsPipeline.cpp`'s compile path (~line 2213) hard-codes the
  `<entry>.patchconstant` sibling name/count when assembling a compiled
  tessellation-control stage. Generalizing to N phases needs either N
  distinct, predictably-named siblings (`<entry>.patchconstant.0`,
  `.1`, ...) or a single list-valued metadata/naming scheme
  `compileAndValidateStages` can discover without hard-coding a count.

**Recommended approach for a future dedicated session:** implement the
block-splitting generalization first (smallest, most mechanical piece),
behind a size check that still diagnoses N>1 *unless* a to-be-added
opt-in demonstrates the rest of the pipeline (capture threading, phase
list plumbing, classification) has also been generalized -- i.e. land the
splitting change inert/untested-by-CTS first, then build the storage/
linkage/classification generalization on top incrementally, each piece
independently unit-testable the same way the existing 2-phase split's
individual pieces are (`CanonicalizeStageTest.cpp`'s existing coverage of
`splitTessellationControlEntry`/capture-threading is a direct template).
Same subsystem/scope class as the long-carried-over `L335`
(`line_continuity` region-splitting pass gap) -- both need a similar
control-flow-region-generalization survey, and tackling them in the same
session may surface shared infrastructure worth factoring out once
rather than building twice.

#### Status (roadmap L37/L77): this section's own "never co-occur" premise is wrong for real DXC output; fixed by a merge, not an import-time change

Roadmap L37 closed `HullWrapperPass`'s own masked-input-read gap (see
`HullWrapper.cpp`'s file comment) and, in doing so, let a real
`dxc -spirv`-compiled hull/domain pair reach this section's own
attribute-merging code (`GraphicsPipeline.cpp`'s tessellation-state
assembly) for the first time -- exposing that this paragraph's own stated
assumption above ("the evaluation-only fields ... and the control-only
field ... never co-occur on the same SPIR-V entry point") does not hold
for a real DXC compile: `spirv-dis` on a real hull/domain `.o` pair shows
DXC puts *every* tessellation execution mode (`Triangles`/`SpacingEqual`/
`VertexOrderCw`/`OutputVertices`) on the **hull** (`TessellationControl`)
entry point -- the one whose HLSL source actually wrote
`[domain(...)] [partitioning(...)] [outputtopology(...)]
[outputcontrolpoints(...)]` -- duplicating only `Triangles` onto the
**domain** (`TessellationEvaluation`) entry, not splitting evaluation-only
fields onto the domain entry and the control-only field onto the hull
entry as this section assumed. Since `feme::graphics::getTessellationState`
is queried once per compiled entry point independently, and
`GraphicsPipeline.cpp`'s merge step requires the domain entry's own
`TessellationState` to already have `Domain`/`Partitioning`/
`OutputPrimitive` populated before accepting it, this real DXC shape's
domain entry -- which only ever carries `Triangles`, never
`SpacingEqual`/`VertexOrderCw` -- fails that check outright
(`"the tessellation-evaluation stage declares no tessellation domain
execution mode"`), even though the *pair's* combined attributes are
completely valid and complete.

**Fixed for L77** without touching `ConvertSPIRVToLLVMPass.cpp`'s
per-entry-point attribute logic at all: that pass has no way to
correlate a hull entry with its domain sibling (they are independently
converted SPIR-V modules, with no cross-module linkage information
available at that stage), so merging the two *there* is not viable.
Instead, `feme::graphics::TessellationState` grew a `HasDomainShape` flag
(`PatchPipeline.h`), set by `getTessellationState` (`Tessellation.cpp`)
whenever a function's own domain-shape attribute group (`Triangles`/
`Quads`/`Isolines` + spacing + vertex-order/point-mode) is present --
which, given the real DXC shape above, now correctly fires for the
**hull** entry too, not just a domain entry. `GraphicsPipeline.cpp`'s
merge step (the block right after compiling both halves) prefers the
domain entry's own domain shape when it has one (the original
Khronos-spec-implied split this section described, still valid for any
module that really does declare it there), falling back to the hull
entry's `ControlPointState` when it doesn't, and only rejects the
pipeline when *neither* half declares a domain shape at all. This keeps
`getTessellationState`'s own per-function contract simple (still a pure,
independent function of one entry point's own attributes) while letting
the one place that actually has both halves in hand -- `GraphicsPipeline
.cpp`, since a hull/domain pair is always compiled and linked together --
do the real merging.

Confirmed via a real before/after `FEME_VULKAN_LOG_CREATION_ERRORS=1`
comparison against both of L77's own named repros
(`Feature/Semantics/{HullSystemValues,DomainSystemValues}.test`): without
the fix, `vkCreateGraphicsPipelines` fails with exactly this section's
own diagnostic; with the fix, pipeline creation and command submission
both succeed. Both repros still separately fail their own output-buffer
comparison after that point -- a new, distinct, further-downstream gap,
filed as roadmap L78, out of scope for this fix.

#### Status (roadmap L80): `SV_PrimitiveID`/`gl_PrimitiveID` needs its own non-storage-backed lowering, in both hull-stage phases

L79's own investigation left `HullSystemValues.test` (L77/L78/L79's own
named repro) failing its `SystemValues` result check with the shader's
own forwarding of `SV_PrimitiveID` (`PCPrimID`/`HSMainPrimID`) reading
back a leaked `POSITION`-attribute bit pattern rather than the real
patch index. `SignatureSystemValue::PrimitiveID` (a per-patch, uniform
value with no vertex-stage-forwarded storage of its own) had no
dedicated case in either `HullWrapperPass`'s control-point-phase
input-load dispatch or `PatchConstantWrapperPass`'s patch-constant-phase
system-value dispatch, so it fell into the generic storage-addressed
path, whose layout-table entry for it was never populated by
`feme::graphics::buildStageStorage` -- leaving `DataOffset=0`, aliasing
whatever real element occupies byte offset 0 of `Inputs` (`POSITION`,
in this test). A real `hull.hlsl` reads `SV_PrimitiveID` as a parameter
of *both* the control-point-phase `main()` and the separate
`PatchConstants()` function independently, so both wrappers needed
their own fix, not just one.

Fixed by threading a new, plain scalar `PrimitiveID` end-to-end through
the CPU-target ABI (reusing each `Feme*Args` struct's existing
`Reserved32` padding field, renamed rather than resized):
`Executor.cpp`'s per-patch dispatch loop supplies the patch's own index,
forwarded through `PatchResources`/`PatchConstantResources` and
`PreparedPatchBatch`/`PreparedPatchConstantBatch` into
`FemePatchArgs::PrimitiveID`/`FemePatchConstantArgs::PrimitiveID`. Both
wrapper passes gained a new `stage_primitive_id` parameter and a
dedicated lowering case that simply broadcasts this scalar, mirroring
the existing `PatchVertices`/`OutputControlPointID` special cases --
this system value has exactly the same "no real per-control-point
storage to address" shape those two already handle, just not
previously recognized as such.

Writing a unit test for H4c's own captured-cross-barrier-value
read-back addressing fix (`SignatureElement::CapturedSelfIndex`,
implemented in an earlier session but never covered) surfaced a second,
independent, latent bug in the same area: that flag was never threaded
through `feme::serializeSignature`/`parseSignature`, so it silently
reset to `false` every time a signature round-tripped through a
function's `!feme.signature` metadata (which every wrapper pass does),
defeating the addressing fix entirely at runtime despite the in-memory
struct field and `CanonicalizeStage.cpp`'s own code setting it both
being correct. Fixed by bumping `SignatureAbiVersion` to 6 and adding
`CapturedSelfIndex` as the signature's 23rd fixed per-element field.

Confirmed via a real `offloader` re-run of `HullSystemValues.test`
(reproducing its own `RUN:` lines manually, since no offload-test-suite
build directory exists in this checkout) that `ResultBuffer` now
exactly matches `ResultBuffer_Expected`. `DomainSystemValues.test`'s
own separate `vk.queueSubmit` failure (roadmap L81) is unaffected,
confirmed pre-existing via `git stash` before/after.

#### Status (roadmap L81): Domain-stage `SV_PrimitiveID` misclassified as patch-constant-forwarded input

L80's own investigation left `DomainSystemValues.test` (L77/L78/L79/L80's
own named repro) failing at `vk.queueSubmit` with `VkResult = -3` once
L79's fix let it reach real execution for the first time.
`FEME_VULKAN_LOG_CREATION_ERRORS=1` revealed the real diagnostic:
`patch-constant output -> domain stage patch input: element 2 has no
matching producer element`. `CanonicalizeStage.cpp`'s
`classifySPIRVElement` (Domain-stage branch) only special-cased
`SignatureSystemValue::DomainLocation`/`PatchVertices` as
genuinely-synthesized (non-forwarded) inputs; any other `Patch`-decorated
input -- including a domain-stage `SV_PrimitiveID` read, which a real
`dxc -spirv` compile decorates `Patch` (uniform per patch) exactly like a
genuine patch-constant-forwarded tessellation factor -- fell through to
`isPatchOutputDecoration(D)`'s check and was wrongly classified
`SignatureDirection::PatchInput`, which `PatchPipeline.cpp`'s
`linkStageElements` then rejected since no patch-constant-stage output
ever actually produces this pipeline-supplied value. The exact same bug
category as roadmap L80's Hull-stage mistake, just manifesting in the
Domain stage's classification/lowering instead.

Fixed by recognizing `SV_PrimitiveID` alongside `DomainLocation`/
`PatchVertices` in the Domain-stage classification as a synthesized,
`Direction::Input`/`Frequency::PerPatch` element. Since Domain-stage
system values are already delivered per-invocation through the existing
`FemeDomainInvocation` record array (unlike Hull's single scalar
argument), threaded a new `PrimitiveID` field through that record
end-to-end (`RuntimeABI.h`, repurposing one `Reserved[5]` slot;
`StageArgsLayout.h`'s `DomainInvocationFieldPrimitiveID`/
`getDomainInvocationType`; `DomainInvocations.h`/`.cpp`'s
`buildDomainInvocations`; `PatchPipeline.cpp`'s call site; and a new
`lowerDomainPrimitiveID` in `DomainWrapper.cpp`).

Confirmed via a real `offloader` re-run of `DomainSystemValues.test`
that the `vk.queueSubmit` failure is gone and the pipeline now runs to
completion, with every `SV_PrimitiveID`-forwarded value in the result
buffer now matching exactly. A residual, distinct 1-ULP
floating-point-rounding mismatch in the interpolated position/`uv` data
was found downstream of this fix -- out of scope for it -- and filed
separately as roadmap L82.

### Builtins and system values

System values use the same signature model when they are stage inputs or
outputs, but the CPU target may lower frequently used scalar values directly
from invocation state. The distinction must remain invisible to shaders.

The first vertex milestone supports:

- vertex ID and instance ID;
- base vertex, base instance, and draw ID where the source language exposes
  them;
- user vertex attributes;
- clip-space position and user varyings as outputs.

The first fragment milestone supports:

- interpolated user varyings and position;
- front-face, primitive ID, sample ID/position, coverage, and helper status;
- point-sprite coordinate (`gl_PointCoord`), synthesized per point-topology
  quad corner and barycentric-interpolated like any other varying (roadmap
  L280);
- color, depth, and coverage outputs;
- discard/demote and derivative operations.

Unsupported system values are diagnosed during stage compilation. They are not
silently replaced with zero because doing so can produce plausible but wrong
images.

#### Status (roadmap H7e)

`gl_PointSize`/`SPIR-V`'s `PointSize` `BuiltIn` (value 1) now maps to
`SignatureSystemValue::PointSize` (`CanonicalizeStage.cpp`'s
`getSystemValueForBuiltIn`), a real vertex-stage output the executor's
point-topology quad expansion reads to derive a point primitive's
screen-space size (`largePoints`, `PhysicalDeviceInfo.cpp`). It needed no
new wrapper-pass code: every vertex-stage output, builtin or not, already
flows through one fully generic store path (`VertexWrapper.cpp`'s
`lowerVertexOutputStore`), so adding a new output system value is purely a
signature-mapping change. `ClipDistance`/`CullDistance` remain unmodeled
(`None`), tracked separately under roadmap H7 (`shaderClipDistance`/
`shaderCullDistance`).

#### Status (roadmap H7h)

`gl_ClipDistance`/`gl_CullDistance` (SPIR-V `BuiltIn` `ClipDistance`/3 and
`CullDistance`/4) now map to `SignatureSystemValue::ClipDistance`/
`CullDistance` (`CanonicalizeStage.cpp`'s `getSystemValueForBuiltIn`),
mirroring roadmap H7e's `PointSize` precedent: a `gl_PerVertex` interface
block's `float gl_ClipDistance[8]`/`gl_CullDistance[8]` members already
decompose generically into a `RowCount`-shaped `SignatureElement`
(`getStageIORowShape` folds the array dimension into `RowCount` with no
new code), so only the builtin-to-system-value mapping itself was a real
gap.

The executor (`Executor.cpp`) is the real consumer, added as part of this
same roadmap row:

- `gl_ClipDistance` becomes one additional Sutherland-Hodgman half-space
  clip per declared plane (up to 8, `clipTriangle`'s new
  `ClipDistanceCount` parameter), run after the existing 7 fixed frustum
  planes (their relative order is unconstrained by the spec, matching
  this file's existing guard-band-plane note), evaluated directly
  against the shader's own per-vertex value via `RasterVertex`'s new
  `ClipDistances` array (linearly interpolated like any other varying).
- `gl_CullDistance` discards a whole primitive outright, before it ever
  reaches clipping, when one declared cull-plane index is negative for
  every one of its (pre-clip) vertices (`isCulledByCullDistance`), per
  the Vulkan spec's per-plane, all-vertices-negative rule.

This is scoped to the **vertex stage only**, with **compile-time-constant
array indices only**, and does **not** include fragment-stage read-back of
the interpolated value. A real
`dEQP-VK.clipping.user_defined.{clip_distance,clip_cull_distance}.*`
re-run (see "Roadmap H7h: measured impact" in `VulkanCTSReport.md`) found
that scope is real (16/16 passing) but confirmed three further, separate
gaps this row does not close:

- **dynamic indexing** (`*_dynamic_index`): a non-constant
  `gl_ClipDistance[i]`/`gl_CullDistance[i]` array index is not
  canonicalized by `CanonicalizeStagePass` at all -- tracked as roadmap
  H7w.
- **fragment-shader read-back** (`*_fragmentshader_read`): the fragment
  stage has no system-value-linked input path for the interpolated
  clip/cull-distance value -- tracked as roadmap H7x.
- **tessellation/geometry-stage clip/cull-distance** (`vert_tess`/
  `vert_geom`): writing `gl_ClipDistance`/`gl_CullDistance` from a
  tessellation-evaluation or geometry stage hits an unrelated,
  pre-existing LLVM lowering gap (a `getelementptr` into an
  array-of-struct-typed SSA value, not a pointer) -- tracked as roadmap
  H7y.

Because only a small fraction of this feature's real mandatory CTS
surface passes today, `shaderClipDistance`/`shaderCullDistance`
(`PhysicalDeviceInfo.cpp`) stay at `VK_FALSE` -- advertising either bit
before H7w/H7x/H7y close would be a conformance violation, the same
standard set by roadmap H7o/`sampleRateShading`.

#### Status (roadmap H7w)

A non-constant (loop-carried) index into `gl_ClipDistance`/
`gl_CullDistance`'s own row dimension -- `gl_ClipDistance[i]` with a
runtime `i`, as opposed to H7h's own compile-time-constant-index-only
scope -- is now canonicalized: `CanonicalizeStage.cpp`'s new
`getDynamicRowIndexedAccess` recognizes a `GetElementPtrInst` rooted
directly at a stage-IO global with every index up to the final one
constant (resolving struct-member selection and/or nested array
peeling) and exactly one trailing non-constant index selecting a row
within an `ArrayType` member, threading that index through as
`StageIOAccess::Row` (already a `Value*`, not required constant --
`resolveStageIOAccess`'s other paths just never produced a non-constant
one before this row).

This is a genuinely different dimension from roadmap H5b/H6b's own
`getDynamicVertexIndexedAccess` (a non-constant index into a stage-IO
global's *outer* per-vertex/per-primitive array dimension, e.g.
geometry's `gl_in[i]` or mesh's `gl_MeshVerticesEXT[i]`): H7w's own
shape is a non-constant index one level *inside* a `gl_PerVertex`
interface block *member*'s own array (`ClipDistance`/`CullDistance`),
not the block's own outer dimension (`gl_PerVertex` is a `StructType`,
not itself an `ArrayType`), so the two recognizers cannot collide for
any real shape glslang produces.

**Deviation from the roadmap row's own text**: the row's text speculated
this "likely" needs "lowering to a bounds-checked runtime read/write";
no bounds check was added, matching this file's own established
precedent for `getDynamicVertexIndexedAccess`'s equally unchecked
`Vertex` index (out-of-range is undefined behavior for both, exactly as
SPIR-V's own default `OpAccessChain` semantics permit -- `RelaxedGL`-style
robustness clamping is a separate, currently-unimplemented concern, not
one this row's own CTS reproduction needed).

**`ShadowValueMap` (roadmap H2e's own `Output`-direction read-back
scheme) needed a real extension**, not just `CanonicalizeStage.cpp`'s own
pattern recognition: its per-(`ElementID`, `Row`, `Component`) shadow
`AllocaInst` scheme assumed `Row` was always a compile-time constant (a
distinct alloca per array element, promoted to SSA registers by
`PromoteMemToReg`, which requires `llvm::isAllocaPromotable` -- no
variable-index GEP into the alloca at all). A non-constant `Row` has no
compile-time value to key such an alloca on, so it instead gets one
`RowCount`-sized array alloca per (`ElementID`, `Component`), GEP'd by
the runtime `Row` index for both its store and its read-back load; that
array alloca is deliberately left out of the list `PromoteMemToReg`
consumes (its own GEP is not promotable), so it stays ordinary stack
memory rather than SSA registers -- correct, if a little less optimized,
mirroring how a real GPU driver's own dynamically indexed local array
likewise cannot live in registers.

Confirmed via a new `CanonicalizeStageTest.cpp` case,
`ThreadsDynamicRowIndexIntoClipDistanceOutputStore`, and via a real
`glslangValidator`/`feme-translate` IR reduction of the exact
`clip_distance_dynamic_index`/`clip_cull_distance_dynamic_index` CTS
shape (a loop-carried `gl_ClipDistance[i]`/`gl_CullDistance[i]` write),
which reproduced the pre-fix "unresolved stage-IO global-variable
access" diagnostic and confirmed it no longer fires post-fix.

A real CTS re-run (see "Roadmap H7w: measured impact" in
`VulkanCTSReport.md`) confirms the canonicalization gap this row targets
is closed -- the "unresolved stage-IO global-variable access" failure no
longer occurs anywhere -- but every sampled case still fails to reach a
final image, now for a wholly different, pre-existing, unrelated reason:
`feme::cpu::LinearizePass` (roadmap R27) rejects the CTS shader's own
loop shape outright ("has an internal branch ...; unsupported (roadmap
milestone 6 deviation)"), a design-scoped limitation of that pass (not
introduced or widened by this row) that blocks any stage entry with this
particular loop shape, stage-IO or not. `shaderClipDistance`/
`shaderCullDistance` stay `VK_FALSE` (H7w's own canonicalization fix
alone does not flip a feature bit whose bulk of mandatory CTS surface
still fails, the same standard as H7h/H7o).

**Update (roadmap H113)**: a later real re-run of the full
`_dynamic_index` matrix (`vert_geom`/`vert_tess`/`vert_tess_geom`
combos, not just the `vert`-only subset this row's own original
reproduction covered) found a second, distinct gap in the same
`RowIndex` branch this row added: `getDynamicVertexIndexedAccess`'s own
*combined* dynamic-vertex-index-plus-dynamic-row-index shape
(`gl_in[vertNdx].gl_ClipDistance[i]`, a genuinely dynamic *outer*
per-vertex index on top of this row's own dynamic *inner* row index)
hit a hard-required "exactly one signature element, zero `ByteOffset`"
check in `resolveStageIOAccess` that this row's own `getDynamicRowIndexed
Access` path never needed (its own shape has no outer dynamic vertex
index to combine with). See roadmap H113 and "Roadmap H113: measured
impact" in `VulkanCTSReport.md` for the fix (a `Member` field on
`DynamicVertexIndexedAccess`) and a second, related dead-GEP cleanup bug
found alongside it.

#### Status (roadmap H7x)

A fragment stage's own read of `gl_ClipDistance`/`gl_CullDistance` --
H7h's own vertex-stage consumer never made the interpolated value
reachable from the fragment side at all -- needed two real fixes, one at
each of the two layers this row's own investigation found blocking it:

1. **`SPIRVToLLVMPatterns.cpp` (one layer below `CanonicalizeStage.cpp`
   entirely).** Unlike the vertex-stage `Output` side (always wrapped in
   the `gl_PerVertex` interface block), glslang emits a fragment-stage
   `gl_ClipDistance`/`gl_CullDistance` *read* as a standalone,
   `BuiltIn`-decorated `Input`-storage-class array global --
   `StageIOAddressOfPattern` (roadmap R19) already eagerly loads any
   non-builtin `Input` variable's whole value at its own
   `spirv.mlir.addressof` site (mirroring how a compute builtin `Input`
   is value-modeled, since SPIR-V's own `Input` pointer type cannot tell
   the two apart), which works for a variable loaded directly but
   crashed MLIR's own generic, pointer-assuming `spirv.AccessChain`
   pattern once one indexes into the resulting aggregate value
   (`'llvm.getelementptr' op operand #0 must be LLVM pointer type ...
   but got '!llvm.array<N x f32>'`) -- reproduced via a real
   `glslangValidator`/`feme-translate --spirv-to-llvmir` IR reduction of
   the exact shape. At the time, a new `StageIOArrayAccessChainPattern`
   legalized a single-constant-index `spirv.AccessChain` into a
   value-modeled array directly to `llvm.extractvalue`, mirroring
   `BuiltInAccessChainPattern`'s vector/`extractelement` precedent, with a
   non-constant index deliberately left unmatched (roadmap H7w's own
   already-tracked dynamic-index gap). **This `extractvalue`-based fix was
   superseded by roadmap H7y's own, more general one**: an array-typed
   `Input` variable (this one included) now stays a real pointer instead
   of an eagerly-loaded value at all -- see `StageIOAddressOfPattern`'s
   own comment -- so `StageIOArrayAccessChainPattern` (same class name,
   rewritten) now legalizes both a constant *and* a genuinely dynamic
   leading index uniformly into an ordinary pointer-result
   `getelementptr` instead, which is what H7y's own gap (a
   tessellation-evaluation/geometry-stage *output* composition needing a
   real pointer into the same kind of array) actually required. This
   fragment-stage *read* case still legalizes correctly under the new
   scheme (see this file's own "Status (roadmap H7y)" section) with no
   further changes needed here.
2. **`Executor.cpp`'s fragment/vertex varying-linking loop.** Extended to
   recognize a fragment input whose `SystemValue` is `ClipDistance`/
   `CullDistance` (these builtins carry no `Location`, so the loop
   previously skipped them outright) and link it against the
   already-resolved `VSClipDistance`/`VSCullDistance` vertex output by
   `SystemValue` instead, with a clear error if the vertex stage doesn't
   declare the matching output. Once linked as an ordinary
   `LinkedVarying`, no further special-casing is needed: both the
   per-vertex flatten and the per-fragment barycentric/perspective
   interpolation loop already operate generically over
   `LinkedVarying::RowCount`.

Two supporting pieces, both previously assuming every fragment
system-value input is sourced from the per-invocation
`FragmentInvocation` record rather than ordinary stage storage, needed a
narrow carve-out for these two builtins specifically:
`StageStorage.cpp`'s `buildStageStorage` (which otherwise skips
allocating storage for *any* system-value input) and
`FragmentWrapper.cpp`'s `lowerFragmentInputLoad` (which otherwise routes
every system-value input through `loadFragmentSystemValue`, which has no
`ClipDistance`/`CullDistance` case). Both now treat `ClipDistance`/
`CullDistance` fragment inputs as an ordinary linked varying instead.

Confirmed via a new `ExecutorTest.cpp` case,
`FragmentShaderReadsBackInterpolatedClipAndCullDistance`, and via the
same real IR reduction above, which no longer reproduces the
`getelementptr` verifier crash post-fix.

**A real CTS re-run reveals a third, deeper, previously-hidden blocker**
this row's own two fixes above do not reach: `feme-cpu-simdize`
(`SIMDize.cpp`) rejects the resulting IR with `"function 'main' has a
divergent value '' of aggregate type; component decomposition is not yet
supported (roadmap milestone 7 deviation)"` -- a per-fragment-lane
divergent `load [N x float]` (the whole `gl_ClipDistance`/
`gl_CullDistance` array, loaded once at the `StageIOAddressOfPattern`
site before this row's own `extractvalue` ever narrows it to a scalar)
is an aggregate-typed divergent value, a shape `SIMDize.cpp`'s own
producer/consumer classification (see its file comment) does not yet
decompose into per-lane widened components at all -- unrelated to, and
one layer below, both of this row's own fixes, which already resolved
their own targeted `getelementptr`-crash/no-linking-path gaps cleanly.
Broken out as a new, separate roadmap row (H7z) rather than folded into
this one, since `SIMDize.cpp`'s own aggregate-decomposition gap is
generic (any divergent aggregate-typed value hits it, not just
`gl_ClipDistance`/`gl_CullDistance`) and substantial enough to warrant
its own investigation. `shaderClipDistance`/`shaderCullDistance` stay
`VK_FALSE` (this row's own fixes, while real and independently tested,
do not by themselves clear a real passing CTS case end to end).

**Final closure.** Once H7z's own fix let the exact CTS case clear every
earlier compilation gate, a real-CTS-image channel reduction of
`dEQP-VK.clipping.user_defined.clip_cull_distance.vert_tess.
1_7_fragmentshader_read`'s actual rendered pixels found this row's own
fourth and final blocker -- a real rendering-correctness bug this time,
not a compilation one, and it lives one layer below this file entirely,
in `Tessellator.cpp`. `tessellateTriangle`'s general inset/bridge
subdivision always ran, even at the fully unsubdivided
`TessLevelInner`/`TessLevelOuter == 1` factor, synthesizing 7
sub-triangles out of one real input triangle. Ordinary affine
position/varying interpolation cannot see that split (any consistent
subdivision reproduces the same values), but `gl_CullDistance`'s
whole-*primitive* culling rule (`isCulledByCullDistance`) can: a
synthetic sub-triangle whose 3 vertices all land near one real edge of
the un-subdivided triangle can be all-negative even when the real,
un-subdivided triangle's own 3 control points are not, spuriously
culling a sliver along that edge. The captured image showed exactly
that: a full-width band of spuriously culled pixels along the
`gl_Position.y == -1` patch edge shared by every one of the CTS test's 8
bars, with every other pixel already matching the test's own analytic
expected value (`vktClippingTests.cpp`'s `checkFragColors`) exactly.
`tessellateTriangle` now special-cases the fully-unsubdivided factor to
emit the real, single triangle directly, never creating that spurious
internal boundary -- see `Tessellator.cpp`'s own comment and the new
`TessellatorTest.cpp` case `TriangleFullyUnsubdividedFactorEmitsOneRealTriangle`.
A real CTS re-run confirms the full `dEQP-VK.clipping.user_defined.*`
matrix (256 cases -- every `_dynamic_index`/`_fragmentshader_read`/
`vert`/`vert_geom`/`vert_tess`/`vert_tess_geom` combination) now passes
256/256, with no regressions found across a broad
`dEQP-VK.tessellation.*` re-run. `shaderClipDistance`/`shaderCullDistance`
are therefore now genuinely `VK_TRUE`, closing this row, H7w, H32 and
H53.

#### Status (roadmap H7y)

Writing `gl_ClipDistance`/`gl_CullDistance` from a tessellation-evaluation
or geometry stage (rather than the vertex stage) crashed at
shader-compilation time with `"'llvm.getelementptr' op operand #0 must be
LLVM pointer type ... but got '!llvm.array<N x ...>'"`. The real root
cause, found via a `glslangValidator`/`feme-translate --spirv-to-llvmir`
IR reduction of the exact CTS shape, turned out to be a foundational bug
in `StageIOAddressOfPattern` itself, not anything specific to a
non-vertex pre-rasterization stage or to clip/cull-distance: that pattern
eagerly loaded *any* `Input`-storage-class stage-IO variable's whole
value at its own `spirv.mlir.addressof` site, including an array-typed
one (`gl_in[]`'s own per-vertex input array, or a standalone
`gl_ClipDistance`/`gl_CullDistance` array read -- roadmap H7x), which
cannot represent a genuinely dynamic (loop-carried) index at all, since
`llvm.extractvalue`'s own index operands are compile-time-constant only.

The fix -- an array-typed `Input` variable now stays a real pointer
instead, exactly like the `Output` case already does -- required three
coordinated changes, discovered iteratively via
`feme-opt --debug-only=dialect-conversion` traces once the first attempt
alone produced silently-mistyped IR rather than an immediate error:

1. **`StageIOAddressOfPattern`** itself: an array-typed `Input` variable's
   `spirv.mlir.addressof` now replaces with the real pointer directly,
   instead of eagerly loading it.
2. **The `addConversion(spirv::PointerType)` callback** registered in
   `populateSPIRVToLLVMTargetTypeConversions` -- a separate, parallel
   source of truth from what patterns actually produce, which MLIR's
   dialect-conversion framework and other patterns query for a SPIR-V
   pointer type's "declared" converted type -- needed the same
   array-pointee-stays-a-pointer special case for `Input`, or the
   framework's own type-consistency bookkeeping silently produces
   wrongly-typed remapped values instead of erroring.
3. **A new, dedicated `StageIOArrayAccessChainPattern`.** MLIR's own
   generic, upstream `AccessChainPattern` cannot be reused here: it
   computes its GEP's *result* type by re-converting the access chain's
   *leaf* SPIR-V pointer type through the same type converter, which, for
   a scalar/vector leaf (e.g. `!spirv.ptr<f32, Input>`), is inherently
   ambiguous -- it could be a standalone scalar `Input` variable's own
   address (must stay a value) or the leaf of an access chain into this
   array (must be a pointer, since the base is one) -- and there is no
   way to tell the two apart by SPIR-V type alone. `StageIOArrayAccessChainPattern`
   sidesteps the ambiguity by building the `getelementptr` directly, with
   an explicit real-pointer result type, for exactly the case where the
   access chain's base is an array-typed `Input` pointer (a leading
   constant-`0` index, plus the chain's own constant or dynamic indices
   unchanged) -- covering both `gl_in[i].gl_Position`-shaped two-level
   accesses (dynamic outer index, constant inner member index) and a
   plain dynamic-index array read uniformly.

   The *load* that always follows such an access chain still sees the
   same ambiguity one level up (the framework's own operand-remapping
   bookkeeping keys off the type converter's "expected" answer for the
   leaf type, regardless of what this pattern's own real result type is),
   which needed a fourth piece: an **`addTargetMaterialization` callback**
   on the `LLVMTypeConverter`, resolving exactly this scenario -- when the
   framework needs a value of some expected scalar/vector type but only
   has a real `llvm.ptr` (address space 7, `Input`) on hand -- by emitting
   an ordinary `llvm.load` right there. This lets the existing,
   unmodified `LoadValuePattern` handle the resulting load correctly, with
   no bespoke load-legalizing pattern needed.

Confirmed by three lit tests in
`Conversion/SPIRVToLLVM/spirv-to-llvm-stage-io.mlir` (a constant-index
`gl_ClipDistance[0]` read, a genuinely dynamic-index read, and a
two-level `gl_in[i].gl_Position` read), and by a real IR reduction
(`glslangValidator`/`feme-translate --spirv-to-llvmir`) of a plain
geometry-shader `gl_in[i].gl_Position` read, which no longer crashes
post-fix.

**A real CTS re-run (`dEQP-VK.clipping.user_defined.{clip_distance,
clip_cull_distance}.vert_tess.*`/`vert_geom.*`, feature bits provisionally
flipped on to measure) confirms this row's own targeted `getelementptr`
crash is genuinely gone** -- it no longer occurs anywhere in either case
list -- but reveals three further, separate, already-distinguishable
blockers one layer below, none of which this row's own fix could have
addressed:

- `vert_geom` (non-`_fragmentshader_read`): `vkQueueSubmit` fails with
  `"vertex/domain stage output -> geometry stage input: element N and its
  producer element M disagree on component/row count or type"` -- a
  stage-linkage signature-matching gap in how a geometry stage's own
  `gl_ClipDistance`/`gl_CullDistance` *input* (per-vertex-arrayed, since a
  geometry stage reads every input per-primitive-vertex) is matched
  against the vertex stage's single, non-arrayed output of the same
  builtin.
- `vert_tess`: `vkCreateGraphicsPipelines` fails with
  `"feme-cpu-wrap-patch-constant: unsupported patch-constant input system
  value"` -- a tessellation-evaluation-stage system-value-input gap,
  unrelated to the array/pointer representation this row fixed.
- `*_fragmentshader_read` (both `vert_tess` and `vert_geom`):
  `vkCreateGraphicsPipelines` fails with `"feme-cpu-wrap-fragment:
  synthetic fragment layouts only support vertex operand 0"` -- a
  fragment-stage-linkage gap specific to a non-vertex-stage producer of a
  fragment-consumed varying.

These three are broken out as new roadmap follow-ons under a new
top-level milestone, **H13** (roadmap H7's own single-letter suffix space
is now fully used, `H7a`-`H7z`, and per the project's own one-letter-deep
nesting convention this cannot become `H7aa`), rather than folded into
this row: each is a distinct subsystem (stage-linkage signature matching,
tessellation patch-constant system values, and fragment-stage synthetic
layout construction respectively), none is specific to clip/cull-distance
by itself (though clip/cull-distance is the first real CTS case to reach
any of them), and none was in this row's own stated scope (the
`getelementptr`-into-a-non-pointer crash, now closed). `ninja check-feme`
passes in full, 2049/2108 (59 pre-existing, unrelated `Unsupported`, 0
`Failed`). `shaderClipDistance`/`shaderCullDistance` stay `VK_FALSE`
(this row's own fix, while real and tested, does not by itself clear a
real passing CTS case end to end -- the same standard as H7h/H7w/H7x).
See "Roadmap H7y: measured impact" in `VulkanCTSReport.md` for the full
reproduction.

#### Status (roadmap H7z)

`SIMDize.cpp`'s own producer/consumer precondition-checking loop
diagnoses, rather than miscompiles or asserts on, any divergent
(per-lane) SSA value of aggregate type it does not yet know how to
decompose into `N` per-lane, per-field scalars -- roadmap H7x's own CTS
re-run of the fragment-stage `gl_ClipDistance`/`gl_CullDistance`
read-back cases hit exactly this diagnostic, since `StageIOAddressOfPattern`
at the time loaded the whole `[N x f32]` array as one aggregate value
before H7x's own `extractvalue` ever narrowed it to a scalar.

This row's own investigation found **no code change was needed here**:
roadmap H7y's own fix -- made for an entirely unrelated reason
(supporting a genuinely dynamic array index for `gl_in[]`) -- keeps an
array-typed `Input` stage-IO variable as a real pointer instead of
eagerly loading it, so the fragment-stage read now reads exactly one
`f32` element through an ordinary scalar `llvm.load`, never the whole
array as a single aggregate value. This incidentally means the specific
shape this row's own text names no longer reaches `SIMDize.cpp` at all.
Confirmed by a real CTS re-run of the exact 16
`dEQP-VK.clipping.user_defined.{clip_distance,clip_cull_distance}.vert.
*_fragmentshader_read` cases this row's own text names (feature bits
provisionally flipped on to measure, then reverted): the `"has a
divergent value ... of aggregate type"` diagnostic no longer occurs
anywhere in either case list.

`SIMDize.cpp`'s own generic aggregate-diagnostic check is deliberately
left in place (not removed) -- it remains real, load-bearing protection
against any *other* divergent-aggregate producer this pass does not yet
support (a struct-typed load, or an array reached some other way), which
was previously only reachable -- and therefore only exercised by this
project's own test suite -- via this now-closed clip/cull-distance path.
A new, direct `SIMDizeTest.cpp` case,
`DiagnosesUnsupportedDivergentAggregate` (a synthetic divergent array
load through a thread-ID-derived address, independent of any stage-IO
machinery), gives this diagnostic real, dedicated coverage of its own
rather than relying on an indirect path that no longer reaches it.

**The CTS re-run's own remaining 16/16 failures are the already-tracked
roadmap H13c gap**, not a new blocker: `feme-cpu-wrap-fragment`'s own
synthetic fragment-input layout construction still only supports a
vertex-stage producer of the varying being read, confirmed by the
`FEME_VULKAN_LOG_CREATION_ERRORS=1` diagnostic text
(`"feme-cpu-wrap-fragment: synthetic fragment layouts only support
vertex operand 0"`) matching H13c's own exactly. `ninja check-feme`
passes in full, 2050/2109 (59 pre-existing, unrelated `Unsupported`, 0
`Failed`, up 1 test from this row's own new case). `shaderClipDistance`/
`shaderCullDistance` stay `VK_FALSE` (H13c alone still blocks a real
passing case end to end). See "Roadmap H7z: measured impact" in
`VulkanCTSReport.md` for the full reproduction.

### Tessellation and geometry stage model

DXIL hull/domain stages and SPIR-V tessellation-control/evaluation stages map
onto one patch model. A patch record contains input control points, output
control points, per-patch values, outer and inner tessellation levels, and the
normalized tessellator state. Signature frequency distinguishes per-control-
point from per-patch data.

The control stage executes as a workgroup-like patch invocation. Its lanes
write output control points and patch values into bounded patch storage;
barriers synchronize invocations exactly as required by the source model. DXIL
hull shader control-point and patch-constant phases are separate canonical
entry phases even when they originated in one function. SPIR-V tessellation-
control invocations use the same storage and synchronization contract.

After the control stage completes, an API-neutral fixed-function tessellator
uses the normalized domain, partitioning/spacing, winding, point-mode, and
maximum-factor state to generate domain coordinates and primitive connectivity.
The evaluation/domain stage runs over those coordinates and produces ordinary
primitive vertices. The frontend maps Vulkan and Direct3D rules into normalized
state only where their semantics agree; an unmappable combination is rejected
rather than approximated.

Geometry stages consume assembled primitives plus adjacency and run as bounded
invocations with one or more output streams. `emit` snapshots the current
output signature into a stream record and `cut` terminates a strip. The wrapper
checks the declared maximum output count before every emission. Stream output
and rasterization consume the same emitted records but retain their distinct
API ordering and capture rules.

#### Status (roadmap R34)

The signature/stage-op model this section needs is in place
(`SignatureSystemValue::TessFactorEdge/TessFactorInside/DomainLocation/
OutputControlPointID`, `StageOpKind::StreamEmit/StreamCut`), alongside the
host-side, standalone-tested tessellator (`feme::graphics::tessellate`,
Tessellator.h), patch storage (`feme::graphics::PatchRecord`, Patch.h),
adjacency topologies (Pipeline.h), and geometry stream builder
(`feme::graphics::GeometryStreamBuilder`, GeometryStream.h). Compiling a real
hull/domain/geometry entry point into an invokable `CompiledStage` batch --
this section's "wrappers" -- is now done for all three stages
(`HullWrapperPass`/`PatchConstantWrapperPass`/`DomainWrapperPass`/
`GeometryWrapperPass`); driving the tessellator through
`feme::graphics::executeDraws` (roadmap H4) and, in turn, driving the
geometry stage's stream builder from *its* output (roadmap H5d) are now both
done. `GraphicsPipeline::setGeometryStage`/`hasGeometryStages` mirror
`setTessellationStages`/`hasTessellationStages`; when bound, the geometry
stage's own signature becomes the new "last pre-rasterization stage" exactly
as the domain stage already does for a tessellating pipeline, and its merged
emitted-vertex stream (`feme::cpu::collectGeometryStreams`,
`feme::graphics::mergeGeometryStreamsInLaneOrder`) replaces the vertex/domain
stage's output for clipping, the viewport transform and the interpolator.

Deviation from a literal reading of the roadmap: `Executor::executeDraws`
gathers a geometry stage's per-primitive input vertex attributes with
`feme::graphics::linkStageElements`/`copyLinkedElements` (StageLink.h, the
general cross-stage attribute linker H4's own patch-pipeline chaining
introduced) rather than `feme::graphics::buildGeometryInputs`
(GeometryInputs.h). `buildGeometryInputs` takes a flat, already-ordered
scalar array and a caller-supplied `ScalarsPerVertex`; deriving the scalar
order it requires still needs a `Location`/system-value-based match between
the producing stage's output signature and the geometry stage's own input
signature -- exactly what `linkStageElements` already implements and what
every other stage transition in this codebase (vertex output -> fragment
input, hull output -> domain input) already uses. `buildGeometryInputs`
remains available for a caller that already has its own flat scalar layout
in hand; `buildGeometryInvocations` (the same header) is still used here to
build the per-primitive `FemeGeometryInvocation` records.

`GeometryState::Invocations` (SPIR-V's `Invocations` execution mode /
`gl_InvocationID`, letting one geometry entry point run more than once per
assembled input primitive) is modeled at the `FemeGeometryArgs`/
`FemeGeometryInvocation` ABI level: each record carries both `PrimitiveID`
and `InvocationID` fields, and `GeometryWrapperPass` lowers
`SystemValue::InvocationID` input loads the same way it already lowers
`SV_PrimitiveID` (roadmap H5d-a). `executeDraws` builds
`Invocations * PrimitiveCount` records for a bound geometry stage --
repeating each primitive's own input vertex attributes once per invocation,
primitive-major/invocation-minor (row `= P * Invocations + Inv`), each
stamped with its own `gl_InvocationID` -- rather than always exactly one
record per primitive. `collectGeometryStreams`/
`mergeGeometryStreamsInLaneOrder` needed no changes to support this: both
already treat `Args.PrimitiveCount` (i.e. the ABI record/row count) generically
as "row count" and merge lanes in array order, so N invocations per primitive
simply become N consecutive lanes for that primitive, verified with a real
end-to-end test (`ExecutorTest.
GeometryStageInvocationsRunOncePerDeclaredInvocationCount`). That test also
exposed a latent bug, now fixed: the merged `GeometryStreamBuilder`'s own
capacity must be sized from the combined `RowCount * GState.MaxOutputVertices`
total across every row, not a single row's own `GState.MaxOutputVertices`
bound alone, or later rows' emissions are silently truncated by the merge's
checked prefix sum once an earlier row's own budget is exhausted.

`GeometryState::StreamCount` (`L403`) models the multi-stream
(`GL_ARB_gpu_shader5`-style `EmitStreamVertex`/`EndStreamPrimitive`) case: a
geometry entry point's output-stream *count* has no SPIR-V execution mode
of its own, and is observable from signature elements' own `Stream`
decorations only when a stream's output actually writes an interpolated
variable at all -- a shader that calls, e.g., `EmitStreamVertex(1)` purely
to drive `VK_EXT_primitives_generated_query`'s per-stream counter, writing
no output variable whatsoever, has no `Stream`-decorated signature element
for *any* stream to derive a count from. `ConvertSPIRVToLLVMPass` closes
this gap by directly scanning a geometry entry point's own body for its
`EmitStreamVertex`/`EndStreamPrimitive` calls' constant stream operands,
attaching the result (when more than 1) as a `feme.geometry.stream_count`
passthrough attribute -- mirroring `feme.geometry.invocations`'s own
"absence means the non-multi-stream default" convention exactly.
`Executor.cpp`'s own `StreamCount` then takes the larger of this and the
signature-derived count, and its per-stream `PrimitivesGeneratedByStream`
loop iterates every stream below that count directly (via
`GeometryStreamBuilder::getVertices(Stream)`/`getStrips(Stream)`, which are
independent of the signature) rather than only streams that happen to
have their own signature element.

Roadmap H5e closes the Vulkan-API acceptance half of this model:
`vkCreateGraphicsPipelines` now accepts `VK_SHADER_STAGE_GEOMETRY_BIT`
alongside vertex/fragment/tessellation, compiling the module into a
`feme::ShaderStage::Geometry` `CompiledStage` and feeding its reflected
`GeometryState` into `GraphicsPipeline::setGeometryStage` exactly as this
section describes; `mapTopology` gains the four `*_WITH_ADJACENCY`
topologies (previously rejected unconditionally, even though the executor
side above has been ready to consume them since H5d); and
`PhysicalDeviceInfo.cpp`/`EntryPoints.cpp` advertise `geometryShader`,
`maxGeometry*` (already true, unbounded-by-design ceilings -- see this
row's own `PhysicalDeviceInfo.cpp` comment -- so left at core 1.0's own
mandatory minimums) and `multiviewGeometryShader`. This was deliberately
*not* the point at which real `dEQP-VK.geometry.*` shaders started passing:
`ConvertSPIRVToLLVMPass`/`SPIRVToLLVMPatterns` had no lowering for
SPIR-V's `spirv.EmitVertex`/`spirv.EndPrimitive` ops into the
`feme.stage.stream.emit`/`.cut` intrinsics this section's own paragraph
above already describes as fully implemented -- almost every real
geometry shader calls both, so this was the dominant blocker (122 of
H5e's own measured 167 failures). Roadmap H5e-a closes that gap:
`EmitVertexConversionPattern`/`EndPrimitiveConversionPattern`
(`SPIRVToLLVMPatterns.cpp`) convert each op directly into a call to
`feme.stage.stream.emit(0)`/`feme.stage.stream.cut(0)`, the constant
stream index matching both ops' own SPIR-V restriction to "only one
stream present". A real `dEQP-VK.geometry.*` re-run confirms the
`EmitVertex`/`EndPrimitive` failure bucket is gone entirely,
redistributing into several smaller, still-open buckets (roadmap H5e-b
through H5e-e; see `VulkanCTSReport.md`'s "Roadmap H5e-a: measured
impact" for the full breakdown). Roadmap H5e-c closes one of those:
every `dEQP-VK.geometry.layered.{1d_array,2d_array,cube,cube_array}.*`
case using a geometry stage's own `gl_Layer` output (`multiple_layers_
per_invocation`, `render_to_one`, `render_to_default_layer`) failed at
`vkQueueSubmit`, not because of anything geometry-stage-specific at all,
but because `RenderPass.cpp`'s `resolveAttachmentView` (see "Render
passes and dynamic rendering" in `FeMeVulkanDesign.md`) rejected any
render-target view whose dimension was not 2D/2D-array outright -- a
`VK_IMAGE_VIEW_TYPE_1D`/`_1D_ARRAY`/`_CUBE`/`_CUBE_ARRAY` attachment (all
four of which Vulkan permits as a color attachment) never had a chance to
render regardless of whether a geometry stage ever wrote `gl_Layer` into
it. Fixed by accepting all four dimensions, addressed identically to the
already-accepted 2D/2D-array case (see `FeMeVulkanDesign.md`'s own updated
status note). All 18 cases this row flagged now run to completion,
reclassified into the pre-existing `Rendered images are incorrect`
bucket roadmap H5e-e already tracks -- a real rendering-correctness gap,
left to that row.

Roadmap H5h fixed a latent bug in exactly the "gathers a geometry stage's
per-primitive input vertex attributes with `linkStageElements`/
`copyLinkedElements`" step described above: `buildStageStorage` (this
model's own storage layer, `StageStorage.h`/`.cpp`) had always skipped
allocating real storage for any `SystemValue`-tagged Input element,
correctly for a vertex/fragment stage's own fixed-per-invocation-record
system values but incorrectly for a geometry entry's own `gl_in[]`-shaped
ones (`gl_Position`/`gl_PointSize`/etc.), which `GeometryWrapperPass`
always addresses with a genuinely dynamic per-vertex-in-primitive index
-- causing `copyLinkedElements` to write past an unallocated buffer and
crash a real `dEQP-VK.geometry.basic.*` case. Fixed with a new
`AllInputSystemValuesAreStorageBacked` parameter on `buildStageStorage`,
set only by the geometry-input call site in `executeDraws`; see
`VulkanCTSReport.md`'s "Roadmap H5h: measured impact" for the full
reproduction and before/after CTS numbers.

### Amplification/task and mesh stage model

Amplification (Direct3D) and task (SPIR-V) stages are normalized as workgroups
that read resources, use groupshared memory and barriers, construct a bounded
payload, and request a three-dimensional grid of mesh workgroups. The payload
layout is pipeline reflection, not an opaque host pointer. Dispatch requests
are appended to a checked executor-owned queue after the amplification
workgroup completes.

A mesh stage is likewise a workgroup, but its result is a bounded meshlet:

- a uniform vertex and primitive count set once for the workgroup;
- per-vertex outputs, including position;
- per-primitive outputs, including cull and shading-rate data where supported;
- point, line, or triangle connectivity using indices into the emitted vertex
  array.

The CPU wrapper reuses compute's group ID, local invocation, groupshared, wave,
and barrier machinery, then adds mesh-output storage and validation. Counts and
indices are checked against shader declarations and device limits before the
meshlet enters clipping and rasterization. A failed or out-of-range emission
becomes a draw failure; it must not corrupt the executor's primitive queues.

The executor schedules amplification and mesh work breadth-first from bounded
queues. It does not recursively invoke mesh work on worker stacks. This gives
deterministic resource limits and prevents a shader-controlled dispatch tree
from exhausting host stack or address space.

### Ray-tracing stage model

Status (RT-D2): the implemented model uses native host recursion with checked
limits instead of the continuations described in this section and in "Ray
continuation wrappers". Ray stages compile at wave width 1 to
`feme_cpu_entry_<name>(FemeRayStageArgs *)`, and `TraceRay` and `CallShader` are
host calls that run traversal and invoke stage functions recursively. The
recursion is bounded by the pipeline's maximum recursion depth and a checked
stack budget. The contract, the DXIL and SPIR-V mapping tables and the ABI
are in FeMeCPUDesign.md's "Ray tracing". Continuations remain a possible
later step toward wavefront scheduling.

The core stage set explicitly names ray generation, intersection, any-hit,
closest-hit, miss, and callable stages. A ray pipeline also describes hit
groups, payload and attribute layouts, callable parameter layouts, maximum
recursion depth, and shader-record requirements. DXIL library exports and
SPIR-V ray-tracing entry points converge on this reflection after frontend
linking.

Ray operations are not ordinary function calls. `trace`, callable invocation,
intersection reporting, any-hit decisions, and ray queries suspend or resume
shader state across acceleration-structure traversal. FeMe canonicalizes them
as explicit operations and lowers them through a continuation transform. The
initial implementation may use heap-allocated continuation frames and scalar
ray lanes. Native host recursion is not the ABI: recursion depth and frame
bytes must be checked before scheduling further work.

Payloads, hit attributes, callable parameters, and shader-record data are
typed, size-bounded byte layouts recorded in pipeline reflection. Canonical
operations access validated offsets in those layouts. Pointer identity from a
Vulkan shader binding table or Direct3D shader table never enters compiled
shader code.

Inline ray queries use the same traversal core but keep their state in the
calling stage. They require a resumable query object with explicit initialize,
proceed, candidate inspection/confirmation, and committed-hit operations.
Supporting ray queries is therefore separable from supporting a full ray
pipeline and should land with traversal foundations.

## CPU Lowering Pipeline

The CPU pipeline becomes a shared middle end with stage-specific ends:

```mermaid
flowchart TD
    Raised[Raised source IR] --> Canon[Graphics canonicalization and validation]
    Canon --> Prepare[Stage-aware PreparePass]
    Prepare --> Normalize[BoundResourceNormalizationPass]
    Normalize --> Resources[ResourceLoweringPass]
    Resources --> Uniformity[Uniformity analysis]
    Uniformity --> Linearize[LinearizePass, live and side-effect masks]
    Linearize --> SIMD[SIMDizePass]
    SIMD --> Wave[WaveLoweringPass and quad lowering]
    Wave --> Wrapper{Shader stage}
    Wrapper -->|Compute| Compute[EntryWrapperPass dispatch wrapper]
    Wrapper -->|Vertex| Vertex[Vertex wave wrapper]
    Wrapper -->|Fragment| Fragment[Fragment quad wrapper]
    Wrapper -->|Patch or geometry| Patch[Patch and stream wrapper]
    Wrapper -->|Amplification or mesh| Mesh[Workgroup and mesh-output wrapper]
    Wrapper -->|Ray stage| Ray[Continuation entry and resume wrappers]
```

The pass sequence up to the wrapper is exactly the one
[FeMeCPUDesign.md](FeMeCPUDesign.md) already defines
(`feme-cpu-prepare`, `feme-cpu-normalize-bound-resources`,
`feme-cpu-lower-resources`, `feme-cpu-linearize`, `feme-cpu-simdize`,
`feme-cpu-lower-wave`, `feme-cpu-wrap-entry`). Graphics adds one pass in front
of it and replaces the last one per stage. The reference path substitutes
`feme::cpu::ReferenceLoweringPass` and `feme::cpu::ReferenceEntryWrapperPass`
for the widening and wrapper phases and needs the same stage extension.

`feme::cpu::runPipeline` should take a `StageCompileOptions` value rather than
assuming a compute shader. Its result identifies the stage and exported symbol
plus complete reflection. The existing
`runPipeline(llvm::Module &, llvm::StringRef, unsigned)` signature can remain
as a compute-only compatibility overload.

Status (roadmap R27): implemented. `feme::cpu::StageCompileOptions`
(feme/include/feme/Target/CPU/Pipeline.h) carries `Stage`, `EntryPoint`, and
`WaveSize`; `runPipeline(llvm::Module &, const StageCompileOptions &)` selects
the entry point by `feme::ShaderStage` instead of assuming compute, and its
`PipelineResult` gains a `Stage` field. The original
`runPipeline(llvm::Module &, llvm::StringRef, unsigned)` signature is kept,
unchanged in behavior, as the compute-only compatibility overload this
section asks for, and every existing caller (`feme::cpu::JITEngine`/
`CompiledStage`, `feme::Driver`) still goes through it, always selecting
`ShaderStage::Compute`.

Status (roadmap R28): completed for the stages this section scoped to.
`runPipeline` now selects the final wrapper by stage as this diagram asks:
`EntryWrapperPass` for compute, `VertexWrapperPass` for vertex, and
`FragmentWrapperPass` for fragment. `CompiledStage::create(Context &, Module,
const StageCompileOptions &)` is stage-aware too, and the non-compute path now
reaches the same shared middle-end phases before those new wrappers instead of
forking a separate lowering pipeline.

### Preparation and validation

`PreparePass` should select any supported `feme.shader.stage` entry and retain
stage attributes needed by later passes. A new graphics validation step runs
before mutation and checks:

- the signature exists and every canonical operation references it legally;
- only operations legal for the selected stage are present;
- interpolation and system-value declarations are internally consistent;
- the wave size is one of the sizes `FeMeCPUDesign.md` supports (every power
  of two in `[4, 128]`, all of which are multiples of four, which is what
  fragment quad packing requires);
- required resource kinds, formats, image operations, and sampler operations
  are implemented;
- patch sizes, mesh output limits, and ray payload/attribute/call layouts are
  internally consistent and within configured limits;
- unsupported control-flow side effects are rejected before linearization.

The validation result should be structured reflection used by both JIT and AOT
paths, not only diagnostics recreated independently by each caller.

Status (roadmap R27): `PreparePass` selecting by `feme::ShaderStage` was
already implemented (roadmap R16); the stage-aware `runPipeline` overload
above now actually passes its `Stage` through to it, rather than always
requesting `Compute`. The pre-mutation graphics validation gate is
implemented for the part of this list that already has a real check: a
non-`Compute` `runPipeline` call runs `feme::graphics::ValidateStagePass`
(roadmap R20) against the incoming module before `PreparePass` or any other
pass mutates it, catching a `feme.stage.*` operand/signature/stage-legality
violation while the module is still in its as-authored shape. The remaining
bullets -- wave-size-range checking, required resource/image/sampler kinds,
patch/mesh/ray layout limits -- have no implementation to gate on yet (their
own stages/kinds do not exist), and structured (non-diagnostic-only)
validation reflection shared by JIT and AOT is left to whichever milestone
first needs a caller to act on a validation result rather than merely fail
on one.

Deviation (roadmap C8): the R27 status note above described only half of
what "CPU Lowering Pipeline"'s own diagram draws as one
"Graphics canonicalization and validation" box ahead of `PreparePass` --
`feme::graphics::CanonicalizeStagePass` (see "Canonical stage operations"
above) was never actually run by `runPipeline` at all, only by the separate
Vulkan graphics pipeline (`feme::vulkan`'s
`GraphicsPipeline.cpp`). A vertex/fragment entry point imported and run
through `feme-run`/`feme-cpu-simdize` directly therefore reached
`ValidateStagePass` (and, past it, `LinearizePass`/`SIMDizePass`) with its
DXIL `loadInput`/`storeOutput` calls or SPIR-V `Input`/`Output`-global
loads/stores still in their raw, un-canonicalized form -- not a validation
gap (there were no `feme.stage.*` calls yet to validate), but a real
correctness gap once `SIMDizePass` reached that shader's stage IO expecting
one. `runPipeline` now runs `CanonicalizeStagePass` immediately before
`ValidateStagePass`, so both import paths reach every later pass in their
already-canonical `feme.stage.*` form, matching the diagram. This closes a
real gap between `runPipeline`'s two callers, but -- measured against a
real `deqp-vk` run -- moves no CTS case: `feme::vulkan::compileGraphicsStage`
(`GraphicsPipeline.cpp`) already calls `CanonicalizeStagePass` directly,
since roadmap V6, before every real `vkCreateGraphicsPipelines` call
reaches `runPipeline` at all, so only `feme::cpu::JITEngine`/`feme-run`'s
direct entry points -- never a `dEQP-VK` case -- were ever routed through
this gap. See Roadmap.md's C8 row and VulkanCTSReport.md's "Roadmap C8:
measured impact" for the full before/after comparison.

### Shared middle-end phases

Uniformity analysis, control-flow preparation, linearization, SIMDization, and
ordinary wave operations remain shared for raster and mesh stages. The first
implementation must prove that claim with vertex, fragment, tessellation, and
mesh shaders run through the standalone passes, rather than cloning the passes
into stage variants.

Ray stages use the shared phases between continuation boundaries. The
continuation transform must run before a suspension point is lowered into
executor calls, and resumed regions may then pass through the ordinary SIMD
pipeline. G8 explicitly tests whether packetized ray continuations compose
with the current linearizer; scalar-per-lane continuation execution is the
required correctness fallback if they do not.

The important extension is mask semantics. Compute and vertex execution need
one live-lane mask. Fragment execution needs at least two:

- **live mask**: invocations that execute instructions and contribute values,
  including helper invocations;
- **side-effect mask**: invocations allowed to write resources, atomics,
  fragment outputs, depth, stencil reference, or coverage.

Discard removes a lane from both masks for subsequent operations. Demote keeps
the lane live for derivatives while removing it from the side-effect mask.
Control-flow linearization must update both masks explicitly. Every lowered
side effect consumes the side-effect mask; ordinary arithmetic and derivative
inputs consume the live mask.

This replaces the current implicit assumption that one active mask controls
both execution and stores. A fragment shader is accepted only after verifier
checks prove that no masked-off helper lane can reach an unguarded side effect.

Status (roadmap R27): the live/side-effect mask split is implemented in
`feme::cpu::LinearizePass` (`DiamondFlattener`/`LoopLinearizer` now thread a
`MaskPair` instead of a single scalar mask): `feme.stage.discard(cond)`
narrows both masks by `!cond`, `feme.stage.demote(cond)` narrows only the
side-effect mask, and `feme.stage.is_helper()` lowers to
`live && !sideeffect`. A plain `load` and a resource load use the live mask; a
`store`, `atomicrmw`, and resource store use the side-effect mask.
`--reference` mode gets its own counterpart in
`feme::cpu::ReferenceLoweringPass`: one invocation at a time has no mask to
narrow, so `discard` becomes a real conditional early return and
`demote`/`is_helper` read/write a per-invocation `helper` flag instead.
Deviation: the mask split (and `--reference`'s early return) only covers the
same divergent-diamond/divergent-loop-exit shapes this milestone's
`LinearizePass` already supported before R27 -- a `discard`/`demote`/
`is_helper` call inside an otherwise-uniform loop is diagnosed rather than
silently mis-widened; and `--reference` mode does not yet suppress a
`demote`d invocation's later side effects (only `is_helper` and the
side-effect summary bits are correct there), since doing so needs the same
predication machinery this deliberately-unwidened ground-truth mode has no
other use for. The verifier check that "no masked-off helper lane can reach
an unguarded side effect" this paragraph asks for is left to a later
milestone, once `feme::graphics::ValidateStagePass` or a sibling pass has a
concrete shape to check that against.

Status (roadmap R28): the shared-middle-end claim held, but not at literally
zero code change. The localized extensions that turned out to be necessary were
still confined to the shared phases themselves: `WaveUniformity` now treats
stage IO, derivatives, quad reads, and pull-model interpolation as per-lane;
`LinearizePass` rewrites `feme.stage.output.store` into a masked CPU-internal
helper and records fragment return masks; and `SIMDizePass` widens those stage
ops/helpers while carrying *two* entry masks (`wave_entry_mask` for live lanes,
`wave_sideeffect_mask` for stores). `PreparePass`, `ResourceLoweringPass`, and
the resource/root-constant lowering path needed no stage-specific changes, so
this remained a localized extension rather than a shared-middle-end boundary
revision.

### Vertex wrapper

The vertex wrapper receives a batch of vertex invocations prepared by input
assembly. Lanes map monotonically to invocation records; unlike fragment
waves, no 2D quad meaning is imposed. Each invocation record supplies vertex,
instance, draw, base-vertex, and base-instance IDs plus access to fetched
attributes.

Status (roadmap R28): implemented for synthetic in-memory stage layouts.
`feme::cpu::VertexWrapperPass` lowers `feme.stage.input.load` from a
structure-of-arrays `Inputs` block plus `FemeVertexInvocation` system values,
forms waves over `InvocationCount`, computes the partial-final-wave live mask,
and lowers masked stage output stores into the `Outputs` block through
`FemeStageLayout`. Deviation: the stage-op `vertex` operand is still required
to be 0 in this synthetic-layout path; the multi-vertex-per-invocation forms
that later patch/geometry work needs remain out of scope for this row.

The wrapper:

1. forms waves up to the compiled wave size;
2. creates a live mask for a partial final wave;
3. lowers input loads from structure-of-arrays stage storage;
4. invokes the widened shader body;
5. writes position and varyings to structure-of-arrays output storage.

Structure-of-arrays storage matches SIMD access and allows the rasterizer to
consume only outputs present in the linked interface. The ABI description,
not a C++ struct compiled into the shader, supplies offsets and strides.

Vertex reuse and post-transform caching belong to the graphics executor. The
compiled vertex stage is a pure batch operation with shader-visible resource
side effects; it does not know whether indices were cached.

### Fragment wrapper

The rasterizer supplies fragment work in 2x2 quads. Lanes `4k..4k+3` use the
quad ordering already fixed by `FeMeCPUDesign.md`; a wave contains one or more
whole quads and the wave size is a multiple of four.

Status (roadmap R28): implemented for the synthetic quad-record ABI this row
introduced. `feme::cpu::FragmentWrapperPass` seeds the widened body's live and
side-effect entry masks from `FemeFragmentInvocation::{LiveMask,SideEffectMask}`,
keeps helper lanes live, lowers `feme.stage.input.load` from the linked input
layout or fragment system-value records, lowers masked stage output stores into
`Outputs`, and writes the widened body's final live/side-effect masks to
`FemeFragmentResult` through the lowered `feme.cpu.stage.return.masks` helper.
Deviation: pull-model interpolation (`InterpolateAtCentroid/AtSample/AtOffset`)
is still diagnosed as unsupported here rather than miscompiled; that remains a
later milestone's work.

Each quad record supplies pixel/sample coordinates, interpolants or their
planes, primitive-facing data, coverage, depth, and initial live and
side-effect masks. The wrapper:

1. materializes interpolated inputs according to the pipeline's
   `StageInterfaceMap`;
2. executes the widened fragment body with helper lanes live;
3. lowers derivatives and quad reads using the fixed lane mapping;
4. collects color, depth, stencil-reference, and coverage outputs;
5. returns final masks and outputs to output merge.

The wrapper does not blend or write attachments. This permits the graphics
executor to select legal early/late depth behavior and preserve ordering
requirements without recompiling shader semantics into every API frontend.

### Derivatives and quad operations

Fine derivatives use the immediate 2x2 quad values. With lanes ordered as
`(0,0), (1,0), (0,1), (1,1)`:

Status (roadmap R28): implemented in `feme::cpu::WaveLoweringPass` for wave
sizes 4 and 8 only, the two widths this row scoped in. Fine derivatives use
the row/column-local differences this section specifies; coarse derivatives use
the top-row (`ddx`) or left-column (`ddy`) difference for all four lanes of one
quad, and wider wave-8 shaders simply repeat the same mapping independently for
the second quad. Any other wave size reaching a derivative or quad-read call is
diagnosed through `LLVMContext::emitError` instead of being mis-lowered or
crashing.

```text
ddx_fine = value[x=1] - value[x=0] on the same row
ddy_fine = value[y=1] - value[y=0] in the same column
```

Coarse derivatives select one horizontal or vertical difference for the quad
according to the source specification. Exact selection is part of the CPU
target contract and tested independently for DXIL and SPIR-V source forms.

Derivatives execute for helper lanes. Values are undefined where the source
specification makes them undefined, such as non-uniform control flow, but the
implementation must not read outside the allocated wave. A partial tile still
provides complete helper quads at framebuffer edges, with attachment writes
suppressed by the side-effect mask.

Quad operations are lowered separately from general wave shuffles. They never
cross a four-lane quad even when the compiled wave is wider than four.

### Patch and geometry wrappers

The patch wrapper allocates one bounded patch record, invokes the control
stage with workgroup barrier semantics, validates tessellation factors, and
hands the record to the tessellator. Evaluation invocations are batched over
generated domain coordinates and use the same structure-of-arrays output
layout as vertex waves. Patch records never outlive the draw work that consumes
them.

Landed for the control-point phase (`feme::cpu::HullWrapperPass`,
HullWrapper.h/.cpp, see G5 above): batching one invocation per output control
point, structure-of-arrays addressed exactly like a vertex wave, for the
common shape where a control point depends only on its own input control
point's attributes. "Workgroup barrier semantics" for *this* phase reduces to
nothing more than `feme::cpu::CompiledStage::invokePatch` running the whole
phase to completion before a patch-constant invocation reads its output -- a
hull shader whose control points cooperate through groupshared memory
*within* the control-point phase itself still needs a real group-sync
barrier, which needs `feme::cpu::EntryWrapperPass`'s barrier-region-splitting
machinery generalized to this batch ABI, not yet done (diagnosed rather than
silently mishandled, see HullWrapper.cpp).

#### Status (roadmap L37): a literal-constant input control point is addressed directly, not just the invocation's own

`lowerHullInputLoad` (HullWrapper.cpp) originally required an input
`feme.stage.input.load`'s control-point-index operand to be either the
invocation's own lowered `OutputControlPointID` read or (only when the
shader never reads that system value at all) the literal constant `0` --
rejecting any other literal control-point index outright, on the
assumption that a control point reading a *different* control point's
input needed the same kind of cross-lane addressing model this milestone
never built for *output* writes (see HullWrapper.cpp's file comment).
That assumption does not actually hold for an **input** read: every input
control point's attributes are fully materialized up front, before this
phase runs at all, for every invocation simultaneously, so reading a
fixed, compile-time-known control point's own input needs no cross-lane
communication at all -- just addressing storage at that literal control
point's own fixed offset instead of the invoking lane's own flat index.
This is exactly the "materialize-then-select" pattern a real
dynamically-indexed `InputPatch<T, N>` read lowers to once SPIR-V
import/legalization has unrolled it into one constant-indexed load per
(component, control-point) pair, which the shader's own code then selects
among *after* loading using the real dynamic index -- `HullSystemValues.test`
(roadmap L27) is exactly this shape, and was rejected by the old, stricter
check even though every literal load it produces genuinely resolves to an
in-bounds control point of the current patch.

The fix generalizes `lowerHullInputLoad`'s acceptance check to accept
*any* literal constant (a scalar `ConstantInt`, or a uniform splatted
`<W x i32>` constant vector once `SIMDizePass` has run, recovered via
`Constant::getSplatValue`), and, when the operand is such a literal
rather than a self-index match, addresses storage directly at that
literal value -- the same value for every active lane -- instead of
`getFlatInvocationIndex`. This is sound because `HullWrapperPass`'s whole
execution model already scopes exactly one patch's `Inputs`/`Outputs`
storage per compiled-function invocation (`feme::cpu::CompiledStage::
invokePatch`, `PatchPipeline.cpp`'s `runPatchPipeline`), so there is only
ever one patch's storage in scope regardless of which literal control
point within it a load addresses -- no patch-relative or cross-patch
offset math is ever needed, unlike what this row's own roadmap filing
originally speculated (an `HEnv.InputPatchControlPointCount`-based
offset). It also mirrors `PatchConstantWrapper.cpp`'s
`lowerPatchConstantInputLoad`, which already has no self-indexing
restriction at all, for the identical underlying reason (that phase's own
`InvocationIndex` is simply the load's own control-point operand, with no
substitution). The restriction on an **output** write remains unchanged
and correct: one invocation genuinely cannot see another's
not-yet-computed output, so `lowerHullOutputStore` still requires an
output's control-point-index operand to be the invocation's own. What
remains genuinely out of scope, and is still diagnosed, is a *dynamic*
(non-constant, non-self) control-point index on an input read, which would
need a real runtime cross-lane gather this milestone does not build.

#### Status (roadmap L78): a literal-constant input read must not be masked by an inactive SIMD lane

L37's fix (above) made `lowerHullInputLoad` address a literal-constant
control-point input read directly, using that literal value for *every*
active lane rather than each lane's own flat invocation index -- correct
for computing *where* to read, but incomplete for *what value to return*.
The generated per-lane loop still unconditionally applied `SIMDizePass`'s
usual inactive-lane masking (`Active ? LaneResult : 0`) to whatever the
underlying `feme.stage.input.load` returned, regardless of which of
`lowerHullInputLoad`'s two branches (self-index vs. literal-constant)
produced it. That masking is necessary for a *self-indexed* read: an
inactive (padding) lane's own flat invocation index can genuinely be
out-of-range, so its load result is meaningless and must not leak into
real output. It is actively harmful for the materialize-then-select
pattern L37 targets, though, once `SIMDizePass` is considered together
with *where* that pattern's materializing stores write to: each literal
control point's attribute is first loaded, once per (component,
control-point) pair, into a small local array/`alloca` that is *not*
per-lane-duplicated (its address is identical, lane-independent), before
the shader's own code dynamically re-indexes that array by the real
per-invocation `OutputControlPointID`. `SIMDizePass` widens that single
materializing store into a sequential per-lane scatter-store loop, every
lane writing to the *same* shared address -- so whichever lane's iteration
happens to run last in that loop wins, unconditionally overwriting every
earlier lane's write to that address. When the real output control point
count does not evenly divide `WaveSize` (e.g. 3 output control points
against a wave size of 4, `HullSystemValues.test`'s own real shape), the
trailing lane(s) are inactive padding, and -- critically -- an inactive
lane's iteration still runs, and still runs last, in this scatter-store
loop; the old unconditional masking forced its "loaded" value to zero, so
that zero silently clobbered the real, already-correctly-written data from
every earlier, active lane at that same shared address. This is exactly
why `Feature/Semantics/{HullSystemValues,DomainSystemValues}.test` (L27's
own cases, whose fix chain runs L27 -> L37 -> L77 -> here) still read back
an entirely-zero hull-stage output `position` even after L37's and L77's
fixes let both cases reach real per-patch execution for the first time:
every one of the materializing stores for *every* control point's
position, not just one, was clobbered the same way, since each one
follows this same lane-loop shape regardless of which literal
control-point offset it targets.

The fix narrows `lowerHullInputLoad`'s inactive-lane masking to the
self-index branch only; the literal-constant branch now always returns
the real loaded value unconditionally, for every lane, active or not. This
is sound for the same reason L37's own addressing fix was sound: a
literal control-point index is always in range for the one patch in
scope, so there is no out-of-bounds read for *any* lane, active or
padding, to guard against in the first place -- the masking was never
actually protecting anything on this branch, only actively destroying
real data once the underlying store this load's result eventually feeds
happens to be lane-shared rather than lane-private. Confirmed via direct
runtime `printf` instrumentation injected into the JIT-compiled IR itself
(the same technique used throughout this project's H6/H8/H9/L-series
"real IR reduction" investigations, but pushed one step further here from
static IR reading to live runtime tracing, since the self-index
substitution, `FemePatchArgs` ABI, wave-count computation, and wrapper
call marshaling were all painstakingly confirmed correct by static
reading alone and were not the bug) that, before this fix, every
materialized control point's position value printed as `0.0` for every
lane; after the fix, each printed its own correct, non-zero, real value.

Landed for the patch-constant phase, added after R34's initial landing
(`feme::cpu::PatchConstantWrapperPass`, PatchConstantWrapper.h/.cpp): a
single, non-batched invocation per patch that reads any (not just "its own")
output control point of the completed `OutputPatch` and writes tessellation
factors/patch constants to unbatched per-patch storage
(`FemePatchConstantArgs`). `feme::cpu::isPatchConstantPhase` (HullPhase.h)
discriminates a hull-stage function's two phases -- Direct3D/Vulkan give the
patch-constant function no stage of its own -- by checking for a
`SignatureDirection::PatchOutput` element, which only the patch-constant
phase ever writes. A group-sync barrier is diagnosed here too, for a simpler
reason than the control-point phase's own: a single invocation has no
sibling to synchronize with. An `InputPatch` parameter (the original,
pre-control-stage input control points, as opposed to the completed
`OutputPatch`) is now modeled too, in a further follow-up:
`FemePatchConstantArgs` grows a second, independent structure-of-arrays
input block (`InputPatch`/`InputPatchLayout`), and
`SignatureElement::FromInputPatch` on a `Direction::Input` element tells
`lowerPatchConstantInputLoad` which of the two blocks a given
`feme.stage.input.load` addresses.

Landed for the domain (evaluation) stage, added in a further follow-up
(`feme::cpu::DomainWrapperPass`, DomainWrapper.h/.cpp, plus `FemeDomainArgs`/
`PreparedDomainBatch`/`CompiledStage::invokeDomain`): "evaluation
invocations are batched over generated domain coordinates and use the same
structure-of-arrays output layout as vertex waves" above, now real. The
wrapper shape is `VertexWrapperPass`'s -- one independent invocation per
tessellator-generated domain point, waves of `<W x T>` over
`FemeDomainArgs::DomainPointCount` -- and what is new is that three input
sources meet in one entry point, each `feme.stage.input.load` routed to one
of them by the signature element it names: the completed patch's control
points (`SignatureDirection::Input`, readable at *any* control-point index,
since evaluating a patch means blending its control points), the per-patch
tessellation factors and patch constants (`SignatureDirection::PatchInput`,
addressed by row/component alone -- the mirror image of the patch-constant
phase's own unbatched output store), and `SV_DomainLocation`
(`SignatureSystemValue::DomainLocation`, read from the per-invocation
`FemeDomainInvocation` record the way a vertex batch reads `SV_VertexID`
from its own). Outputs are ordinary per-vertex outputs: a domain shader's
result is a vertex. Two shapes are diagnosed rather than silently
mishandled: a dynamically indexed domain-location component (the record is a
fixed-size ABI struct) and a group-sync barrier (domain invocations are
independent; there is no groupshared cooperation model for this stage).

The geometry wrapper receives primitive records and owns a bounded stream
builder per invocation. Emission is side-effecting even when no framebuffer
write occurs, so it consumes the current side-effect mask. SIMD lanes reserve
stream ranges with checked prefix sums; deterministic mode uses lane order
(`feme::graphics::mergeGeometryStreamsInLaneOrder`, GeometryStream.h, merges
one per-lane builder into a combined one this way).

Landed, closing R34's last remaining wrapper open item
(`feme::cpu::GeometryWrapperPass`, new GeometryWrapper.h/.cpp, plus
`FemeGeometryInvocation`/`FemeGeometryArgs`/`GeometryResources`/
`PreparedGeometryBatch`/`CompiledStage::invokeGeometry`): one invocation per
assembled input primitive, batched over `FemeGeometryArgs::PrimitiveCount`
the way `VertexWrapperPass` batches vertices. `Inputs`/`InputLayout` is
structure-of-arrays over `PrimitiveCount * VerticesPerPrimitive` slots
(primitive-major), and a `feme.stage.input.load`'s vertex-in-primitive
operand may name *any* of a primitive's vertices -- unlike
`HullWrapperPass`'s control-point phase, a geometry shader legitimately reads
more than one input vertex (an adjacency triangle's "opposite" vertices, for
instance), so there is no "own index only" restriction here. `feme.stage.
output.store` still writes ordinary per-invocation scratch storage, but
`feme.stage.stream.emit`/`.cut` (`StageOpKind::StreamEmit`/`StreamCut`) are
what turn that scratch storage into the stage's real, bounded, variable-count
result: `emit` snapshots the scratch storage's current values into one
record of three flat, host-owned arrays (`FemeGeometryArgs::
EmittedVertices`/`EmittedVertexCounts`/`StripEndsAfter`) rather than calling
back into a live `GeometryStreamBuilder` object from JIT-compiled code (no
precedent in this codebase for that), and `cut` flags a strip boundary in the
same flat storage. `feme::graphics::collectGeometryStreams`
(feme/include/feme/Graphics/GeometryStreamCollection.h -- living in
`feme::graphics` rather than `feme::cpu`, since `FeMeTargetCPU` does not
depend on `FeMeGraphics`, the reverse of `FeMeGraphics`'s own dependency)
replays those flat records back into one real `GeometryStreamBuilder` per
primitive and merges them via `mergeGeometryStreamsInLaneOrder`, closing that
function's own "driving it from a real widened invocation" deferral without
the two objects ever literally sharing memory. `emit`/`cut` are properly
masked by the per-lane side-effect mask, not just the wave's entry mask:
`LinearizePass` now threads it onto masked variants of them
(`feme.cpu.masked.stage.stream.emit`/`.cut`, StageMaskCalls.h/.cpp) exactly as
it already did for `feme.stage.output.store`, and `FunctionWidener` widens
those masked variants (SIMDize.cpp) the same way. Two shapes remain
diagnosed rather than silently mishandled: more than one output stream (this
milestone's `FemeGeometryArgs` only carries storage for stream 0), and a
group-sync barrier (geometry invocations are independent, like the domain
stage's). See GeometryWrapper.cpp's file comment for the full design.

Landed, closing R34's remaining "chain the four compiled stage invocations
together per patch/primitive" open item for its tessellation stages
(`feme::graphics::runPatchPipeline`, PatchPipeline.h/.cpp): given one patch's
input control points, a `PatchPipelineLinkage`, and the three compiled stages
above, it runs `invokePatch`, `invokePatchConstant`, extracts
`TessFactorEdge`/`TessFactorInside` from the patch-constant phase's own
attached signature to feed `feme::graphics::tessellate`, and `invokeDomain`
(via `buildDomainInvocations`), returning the domain stage's per-vertex
outputs alongside the tessellator's connectivity.

The hull control-point phase, patch-constant phase, and domain stage are
three independently compiled entry points, each with its own
`EntrySignature`/`ElementID` numbering, so nothing may be assumed to line up
between them. `feme::graphics::linkStageElements`/`copyLinkedElements`
(StageLink.h/.cpp) generalize the `Location`-based matching
`feme::graphics::Executor` already did for the vertex/fragment pair into a
reusable pass over any producing/consuming signature pair: elements match by
`Location`/`Component`, or by `SignatureSystemValue` for system values, and
copying is a scalar copy between the two stages' own tightly packed
`StageStorage` blocks (`feme::graphics::StageStorage`, StageStorage.h/.cpp,
shared by the executor and the patch pipeline). `linkPatchPipeline` builds
one `PatchPipelineLinkage` from the four signatures involved -- vertex out to
hull in, hull control-point out to both the patch-constant phase's
`InputPatch` and the domain stage's per-control-point inputs, and
patch-constant out to the domain stage's patch-constant inputs -- once per
pipeline rather than once per patch.

Landed on top of that, `feme::graphics::Executor::executeDraws` runs the
chain for a real draw. A `feme::graphics::GraphicsPipeline` carrying hull,
patch-constant and domain `CompiledStage`s (`setTessellationStages`) must use
`PrimitiveTopology::PatchList`, and vice versa; such a draw runs the vertex
stage over its fetched control points exactly as an untessellated draw would,
then feeds each `VertexCount / InputControlPointCount` group of consecutive
post-vertex control points through `runPatchPipeline` and concatenates every
patch's domain output into one flat block (`StageStorage::
appendStageInvocations`, a per-scalar copy rather than a `memcpy`, since a
block's component stride is a function of its own invocation count). From
there the pipeline is unchanged: everything downstream of the vertex stage
reads whichever signature and output block belongs to the *last
pre-rasterization stage* -- the domain stage when tessellating, the vertex
stage otherwise -- so on a tessellating pipeline it is the domain stage,
not the vertex stage, whose own `SV_Position`/varying outputs (if any) the
fragment stage consumes. (Roadmap L238: writing `SV_Position` is not
actually mandatory -- the Vulkan spec leaves clip/rasterization position
merely *undefined*, not a pipeline-creation or draw-time error, whenever
the last pre-rasterization stage's interface omits it; `Executor.cpp`
resolves this by skipping rasterization entirely for such a draw.) The
rasterized primitive class comes from the
tessellator's `TessOutputPrimitive` rather than from the topology, which on a
patch-list pipeline says nothing about what reaches the rasterizer, and
primitive index lists are absolute rather than per-instance-strided, since
two instances of one patch derive their tessellation factors from their own
control points and need not emit the same vertex count.

Chaining the geometry stage on top of `runPatchPipeline`'s result remains
open (roadmap H5d), as does the rest of the Vulkan-API surface: as of
roadmap H5a, `ConvertSPIRVToLLVMPass` captures a geometry entry point's
declared shape (`feme::graphics::GeometryState`, mirroring
`TessellationState`), but `CanonicalizeStage.cpp` still reflects only
`Vertex`/`Fragment`/`Hull`/`Domain` entry points -- not yet `Geometry` --
and `vkCreateGraphicsPipelines` still rejects the geometry stage bit
(roadmap H5c/H5e). Roadmap H5b has since closed the per-vertex
dynamic-index addressing gap that blocked lifting `CanonicalizeStagePass`'s
own stage filter: `CanonicalizeStage.cpp` now recognizes a `gl_in[i]`-shaped
access -- a SPIR-V array-typed `Input`-storage-class global indexed by a
genuine, non-constant loop variable, as opposed to a matrix's own
compile-time-fixed `Row` dimension -- and threads the extracted index
through as `feme.stage.input.load`'s `Vertex` operand, with
`ValidateStagePass` diagnosing a non-constant `Vertex` operand on every
stage except `Geometry`, the one stage whose ABI (`FemeGeometryArgs`'s
primitive-major `Inputs` layout) is actually built to address one at
runtime. Roadmap H5f has since closed the *constant*-index half H5b left
open: a `gl_in[k]` access with a compile-time-constant `k` now folds into
that same `Vertex` operand too (not the older `Row`-based path), and
`SignatureElement::RowCountIsVertexArray` records, for a whole (non-block)
per-vertex-arrayed `Input` global's own signature element, that its
`RowCount` is that array's own extent rather than a real matrix's row
count -- the two are otherwise indistinguishable in the signature.
(Roadmap H9b has since wired up the consumer this flag was always meant
for: `feme/lib/Graphics/StageLink.cpp`'s `linkStageElements` now folds a
`RowCountIsVertexArray`-flagged element's `RowCount` down to its real,
single-vertex shape (1) before comparing producer/consumer shapes or
building a `LinkedStageElement`, rather than comparing the raw, folded
extent -- previously nothing read this flag at all, so any real
vertex+geometry pipeline sharing a plain per-vertex-arrayed varying
failed at `vkQueueSubmit` with a spurious "disagree on component/row
count or type".)
Roadmap H5g has since closed the last gap between all of the above and a
real `gl_in[]` builtin block: `StageIOGlobalVariablePattern` in
`SPIRVToLLVMPatterns.cpp` now recognizes an `Input` global whose pointee is
an `mlir::spirv::ArrayType` of a `StructType` (not just a bare `StructType`,
the only shape it recognized before), attaching the inner struct's own
per-member decorations either way -- exactly the shape `gl_in[]` actually
takes. Roadmap H5c has since lifted `CanonicalizeStagePass::run`'s own
stage filter to accept `ShaderStage::Geometry`, routed through the same
`SPIRVCanonicalPhase::Ordinary` path Domain already uses -- no
barrier-splitting needed, since GLSL/SPIR-V compiles a whole geometry
shader to one entry point already. A real geometry entry point now
canonicalizes end to end at the IR level; what remains is the rest of the
Vulkan-API surface (`vkCreateGraphicsPipelines` still rejects the geometry
stage bit, roadmap H5e) and chaining the compiled stage into
`Executor::executeDraws` (roadmap H5d).

Status (roadmap L24(a)): `isPerVertexArrayInputGlobal`'s constant-index
fold (the H5f paragraph above) had no restriction on which stage it
applied to, matching *any* `Input`-storage-class array-typed global
regardless of stage -- so a fragment (or vertex/compute) entry's own
plain, ordinary array-typed varying (e.g. a `float arr[4] : MY_ARRAY`
fragment input, no per-vertex/control-point dimension at all) took the
exact same IR shape `gl_in[k]` does, and had its own constant array index
wrongly folded into `Vertex` instead of `Row`. That still produced a
constant value, so `ValidateStagePass`'s non-constant-only check never
caught it; it surfaced only much later, as `feme-cpu-wrap-fragment`'s own
generic "vertex operand 0" diagnostic, for whichever array element's
misfolded index happened to be nonzero. Fixed by restricting the fold to
`Stage == Hull || Domain || Geometry` -- the only stages with a genuine
per-vertex/control-point-indexable `Input` (a hull entry's own
`InputPatch<T,N>`, a domain entry's own `OutputPatch<T,N>`, and a
geometry entry's own `gl_in[]`); every other stage's array-typed `Input`
now resolves through the ordinary `Row`/`Component` byte-offset path
instead, exactly like a real matrix's row index already does.

Status (roadmap L24(b)): a `Patch`-decorated array global (a hull entry's
own `gl_TessLevelOuter`/`gl_TessLevelInner`, always whole-patch, never
per-control-point or per-vertex) must be excluded from *both* of the
per-invocation array rules above, since neither is meant to apply to it.
On the Hull-stage `Output` side, `addElements`'s `PerInvocationOutputArray`
peeling (added for roadmap H29g's own genuine per-control-point hull
output array) matched any `AddrSpace == 8` array global on `Hull`/`Mesh`
regardless of `Patch` decoration, wrongly collapsing a tess-factor
builtin's `RowCount` down to `1` and silently discarding every row past
the first. On the Domain-stage `Input` side, `isPerVertexArrayInputGlobal`
(the H5f/L24(a) fold immediately above) has the same gap in the other
direction: it matches any array-typed `Input` on `Hull`/`Domain`/
`Geometry` regardless of `Patch` decoration, wrongly marking a tess-factor
builtin's read as `RowCountIsVertexArray`, which `StageLink.cpp`'s
`effectiveRowCount` then also folds to `RowCount == 1` for cross-stage
linking comparisons. Both rules now additionally require the global to
*not* carry a `Patch` decoration (SPIR-V decoration code 15, parsed
directly from `spirv.Decorations` metadata) before applying; a real
DXC-compiled hull shader (confirmed via `spirv-dis`) always decorates
`gl_TessLevelOuter`/`Inner` both `BuiltIn` and `Patch` together, so gating
on `Patch` alone reliably distinguishes them from any genuine
per-control-point/per-vertex array. Separately, `tessellateIsoline`
(`Tessellator.cpp`) had its own, independent bug: it wrote the
*which-line* (density) index into `DomainPoint::U` and the *along-line*
(detail) position into `V`, backwards from the real `SV_DomainLocation`
convention for the `isoline` domain (`u` = along-line, `v` = which-line),
which `buildDomainInvocations` copies straight into
`FemeDomainInvocation::DomainLocation` with no remapping.


### Amplification and mesh wrappers

These wrappers extend the compute group ABI with immutable payload input and a
bounded output builder. Groupshared memory and barriers use the same lowering
as compute. The amplification wrapper returns dispatch records; the mesh
wrapper returns one meshlet record. No partially written record becomes
visible before every wave in the workgroup completes successfully.

### Ray continuation wrappers

A compiled ray stage exports entry and resume points described by
`StageArtifactInfo`. Each receives a versioned `FemeRayInvocation` containing
ray system values, validated shader-record data, payload/attribute storage, and
a continuation-frame handle owned by the ray executor.

Suspending operations return an executor action rather than calling traversal
recursively. The executor advances traversal or another shader, then schedules
the corresponding resume point. Any-hit outcomes are explicit actions:
continue, ignore the candidate, accept and continue, or accept and terminate.
The executor validates that an action is legal for the current stage and
candidate state.

## Graphics Runtime ABI

### ABI strategy

FeMe has not shipped, so none of these structures are frozen. The rule for
this design is therefore *one definition per concept, corrected in place*,
rather than a compatibility shim: where the compute ABI is wrong for graphics,
fix the compute ABI.

That rule still does not permit reinterpreting `FemeDispatchArgs::Reserved` as
a graphics payload. The objection there is semantic rather than binary: vertex
and fragment state have different invariants from a dispatch, and a field
whose meaning depends on the stage of its caller cannot be validated,
reflected, or fuzzed. Graphics gets its own argument blocks, sharing one
resource block with compute:

```c++
struct FemeShaderResources {
  const FemeDescriptor *ResourceHeap;
  uint32_t ResourceHeapCount;
  const FemeImageDescriptor *ImageHeap;
  uint32_t ImageHeapCount;
  const FemeSamplerDescriptor *SamplerHeap;
  uint32_t SamplerHeapCount;
  const void *RootConstants;
  uint32_t RootConstantSize;
  const FemeBoundResourceRange *BoundRanges;  // graphics unbounded ranges
  uint32_t BoundRangeCount;
  const FemeRayContext *RayContext;           // inline ray queries, or null
};

struct FemeVertexArgs {
  uint32_t AbiVersion;
  const FemeShaderResources *Resources;
  const FemeStageLayout *InputLayout;
  const void *Inputs;
  const FemeStageLayout *OutputLayout;
  void *Outputs;
  const FemeVertexInvocation *Invocations;
  uint32_t InvocationCount;
};

struct FemeFragmentArgs {
  uint32_t AbiVersion;
  const FemeShaderResources *Resources;
  const FemeStageLayout *InputLayout;
  const void *Inputs;
  const FemeFragmentInvocation *Invocations;
  FemeFragmentResult *Results;
  uint32_t QuadCount;
};

struct FemeMeshArgs;
struct FemeRayInvocation;
struct FemeContinuationFrame;
```

`FemePatchArgs` has since been settled (roadmap R34's continuation) as the
control-point phase's real, C-compatible ABI struct -- see
feme/include/feme/Target/CPU/RuntimeABI.h's own comment for its final field
layout, which follows `FemeVertexArgs`'s shape closely (an
`OutputControlPointCount` in place of an explicit per-invocation record
array, since a control point's identity is its own index).
`FemePatchConstantArgs` and `FemeDomainArgs` have likewise been settled, as
the patch-constant phase's and the domain stage's own ABI structs.
`FemeMeshArgs`/`FemeRayInvocation`/`FemeContinuationFrame` remain shape
sketches, not final field layouts. The implementation milestone settles
their exact C-compatible definitions, explicit sizes, alignment, and
reserved fields after two end-to-end prototype shaders establish the data
actually required. All pointer ranges are accompanied by validated counts or
layouts; compiled code never follows API object pointers.

#### Relationship to the compute ABI

`FemeShaderResources` is the resource block for every stage, compute included.
Two of today's `FemeDispatchArgs` fields are wrong rather than merely
incomplete:

- `SamplerHeap` is typed `const FemeDescriptor *`, because it was reserved
  before sampling had any representation. It becomes
  `const FemeSamplerDescriptor *`.
- There is no image heap at all. Images do not belong in the buffer-oriented
  `ResourceHeap`, because `FemeDescriptor` cannot express dimensionality, mip
  and array ranges, sample layout, or plane layout.

`FemeDispatchArgs` should therefore be respelled to embed
`FemeShaderResources` alongside its dispatch state, rather than gaining a
second versioned spelling. Image and sampler lowering then emits identical
code in compute and graphics stages, and there is exactly one
resource-binding contract to validate, reflect, and fuzz.

This is a G2 deliverable, not a G3 one: compute shaders that sample images are
required by Vulkan V5 and Direct3D W3, both of which precede any raster stage.
Compiled artifacts produced before that change stop loading, which is
acceptable now and will not be later. The `AbiVersion` fields exist so that a
serialized AOT artifact and the runtime loading it disagree loudly rather than
silently; once FeMe ships, they become the mechanism for real compatibility
rather than a formality.

Status (roadmap R29): implemented as described above.
`feme/include/feme/Target/CPU/RuntimeABI.h` now defines
`FemeImageDescriptor` (base allocation/size, `ImageDimension`, extent, mip
and array counts, plane/sample counts, format, a dense-by-mip-level
`FemeImageSubresourceLayout` table for row/slice/sample pitches, and
sampled/storage/depth flags) and `FemeSamplerDescriptor` (min/mag/mip
filter, per-axis addressing modes, LOD bias/clamp, comparison function,
border color, anisotropy, and reduction mode). `FemeShaderResources` gained
`ImageHeap`/`ImageHeapCount` and `SamplerHeap` is now
`const FemeSamplerDescriptor *`. `FemeDispatchArgs` no longer declares its
own `ResourceHeap`/`SamplerHeap`/`RootConstants` fields; it embeds a
`FemeShaderResources Resources` member instead, so
`feme::cpu::EntryWrapperPass`/`ReferenceEntryWrapperPass` (via the new
`loadResourcesField` helper in `lib/Transforms/CPU/DispatchArgsLayout.h`) and
`feme::cpu::VertexWrapperPass`/`FragmentWrapperPass` all read the identical
resource block. `feme::cpu::PreparedDispatch`/`PreparedVertexBatch`/
`PreparedFragmentBatch` (`feme/include/feme/Target/CPU/ResourceHeap.h`) grew
matching `ImageHeap`/retyped `SamplerHeap` fields on their `*Resources`
input structs. Canonical `feme.image.*`/`feme.sampler.*` operations, the
format table, and sampling/addressing math remain R30's job: this milestone
only settles the descriptor shapes and the ABI fold-in, not how a compiled
shader uses them.

### Stage layout

`FemeStageLayout` is an immutable, bounds-checked table generated from stage
reflection and pipeline linkage. Each entry gives a stable element ID, scalar
type, component count, storage offset/stride, and interpolation information.
The stage wrapper receives only entries used by the compiled shader.

Status (roadmap R28): implemented as the plain-C-compatible `FemeStageElement`
/`FemeStageLayout` definitions in `feme/include/feme/Target/CPU/RuntimeABI.h`.
The finalized layout kept the sketch's linked-layout idea but made the storage
addressing explicit for compiled code: each entry now carries `DataOffset`,
`InvocationStride`, `ComponentStride`, and `RowStride`, with the table dense by
`ElementID` so a wrapper can index it directly without a second reflection map.
System-value/interpolation/frequency fields are retained for reflection even
when the current synthetic wrappers source those values directly from the
invocation records rather than from stage storage bytes.

Layouts use structure-of-arrays storage by default. A runtime may fetch packed
vertex formats directly into this storage, but packed API formats and buffer
strides are not exposed to compiled shaders. This keeps vertex conversion in
input assembly and prevents API format numbering from becoming ABI.

### Compiled stage API

The compute-oriented `JITEngine` should be factored into compilation ownership
shared by all stages:

```c++
namespace feme::cpu {

struct StageCompileOptions {
  ShaderStage Stage = ShaderStage::Compute;
  std::string EntryPoint;
  unsigned WaveSize = 0;
  llvm::CodeGenOptLevel OptLevel = llvm::CodeGenOptLevel::Default;
  bool EnableRobustness = true;
};

class CompiledStage {
public:
  static llvm::Expected<std::unique_ptr<CompiledStage>>
  create(Context Ctx, feme::Module M, const StageCompileOptions &Opts);

  ShaderStage getStage() const;
  const StageArtifactInfo &getArtifactInfo() const;
  llvm::Error invokeGroup(const PreparedDispatch &, std::array<uint32_t, 3>,
                          llvm::MutableArrayRef<uint8_t> GroupShared) const;
  llvm::Error invokeVertices(const PreparedVertexBatch &) const;
  llvm::Error invokeFragments(const PreparedFragmentBatch &) const;
  llvm::Error invokePatches(const PreparedPatchBatch &) const;
  llvm::Error invokeMeshGroups(const PreparedMeshBatch &) const;
  llvm::Expected<RayAction> invokeRay(const PreparedRayInvocation &) const;
  llvm::Expected<RayAction> resumeRay(const PreparedRayContinuation &) const;
};

} // namespace feme::cpu
```

`StageCompileOptions` supersedes `JITOptions` for stage compilation. It drops
`JITOptions::NumThreads`, which is a dispatch scheduling policy rather than a
compilation input and belongs on the caller's execution request; `JITEngine`
keeps it for its own convenience dispatch loop.

This type is the same object that [FeMeVulkanDesign.md](FeMeVulkanDesign.md)
proposes as `CompiledKernel` and that [FeMeWARPDesign.md](FeMeWARPDesign.md)
asks whether Direct3D can share unchanged. This design answers that question:
there is one type. `CompiledKernel` is `CompiledStage` restricted to
`ShaderStage::Compute`, and `invokeGroup` is the per-workgroup entry point
both runtimes already require, so Vulkan V1 and Direct3D W1 can build against
the final name rather than renaming it at G1. Whether the compute-only name
survives as an alias is an implementation detail; the ownership, threading,
and invocation contracts are identical.

Only the invocation matching `getStage()` is legal. The actual implementation
may expose typed stage wrappers if that prevents misuse more cleanly; artifact
ownership and compilation remain shared. Ray entry/resume interfaces are
actions consumed by the traversal executor, not public function pointers that
an API frontend chains itself.

As proposed by the Vulkan design for compute, a compiled stage owns the
`feme::Context`, LLVM context, ORC JIT, and code object required for its entire
lifetime, taking the `Context` by value or holding an ORC `ThreadSafeContext`
rather than borrowing a caller's `Context&`. Invocation is `const`; all
per-draw mutable data lives in prepared batches. Independent worker threads may
invoke one stage concurrently, and each concurrent compile uses its own
`feme::Context`.

`JITEngine` remains a compute convenience wrapper around `CompiledStage` or a
shared lower-level code object. It should not become a monolithic API-aware
graphics device.

Status (roadmap R21): `feme::cpu::CompiledStage` exists under this exact
name (`feme/include/feme/Target/CPU/CompiledStage.h`), landed first so
Vulkan V1 and Direct3D W1 can build against it without a later rename, as
intended above. `JITEngine` is now the thin wrapper described above and in
FeMeVulkanDesign.md's "CPU Runtime API Changes", holding a `CompiledStage`
and gaining a real `JITOptions::NumThreads` (a worker pool sized by
`llvm::hardware_concurrency`, or the calling thread with no pool at all when
`NumThreads == 1`).

This milestone narrows the sketch above in ways later milestones (R27, the
stage-aware follow-up) still need to close: `create` takes the existing
compute-only `JITOptions`, not `StageCompileOptions`, so there is no
`getStage()` yet and every `CompiledStage` is implicitly
`ShaderStage::Compute`; the stage-specific `invokeVertices`/`invokeFragments`/
`invokePatches`/`invokeMeshGroups`/`invokeRay`/`resumeRay` methods do not
exist yet either, since nothing before R27/R28 compiles a non-compute stage
in the first place. `invokeGroup`'s own contract is otherwise as designed
here; see FeMeVulkanDesign.md's "CPU Runtime API Changes" Status note for
the one deviation from its own sketch of `invokeGroup` (the wave loop stays
inside the compiled entry wrapper rather than moving into `invokeGroup`
itself, to keep `feme::cpu::EntryWrapperPass`'s existing barrier-splitting
machinery intact).

Status (roadmap R28): the stage-aware half is now implemented for vertex and
fragment stages. `StageCompileOptions` gained the sketch's optimization-policy
fields (`OptLevel`, `EnableRobustness`), `CompiledStage::create(Context &,
Module, const StageCompileOptions &)` compiles vertex and fragment entry
points through the ordinary CPU pipeline, `getStage()` exposes the compiled
stage, and `invokeVertices`/`invokeFragments` consume the new
`PreparedVertexBatch`/`PreparedFragmentBatch` helpers. The original
`create(Context &, Module, const JITOptions &)` / `invokeGroup` compute path is
kept unchanged as the compatibility API this section and the Vulkan design both
asked to retain.

### Artifact reflection

`ArtifactInfo` (today at `ArtifactAbiVersion = 2`) describes a compute
dispatch. Rather than leaving it in place and adding a parallel graphics
structure, generalize it into a stage-tagged `StageArtifactInfo` whose current
compute fields are one case. One structure keeps serialization, round-trip
testing, and reflection single-sourced. It contains:

- ABI version, shader stage, wave size, and entry symbol;
- input and output signatures;
- resource, sampler, and root-constant requirements;
- writes-depth, writes-coverage, uses-discard/demote, uses-derivatives, and
  uses-helper-status flags;
- early-depth eligibility and side-effect summary;
- required image operations, sampler features, and formats;
- tessellation domain/partitioning, patch size, geometry stream, and maximum
  emitted-vertex requirements;
- amplification payload and dispatch limits plus mesh topology, maximum vertex
  and primitive counts, and per-primitive output requirements;
- ray payload, attribute, callable-data and continuation-frame sizes, shader
  entry/resume symbols, hit-group membership, recursion requirements, and
  trace/query operation flags.

The serialized artifact uses fixed-width little-endian fields and checked
counted tails, following the conventions `ArtifactInfo` already establishes.
JIT reflection and serialized AOT reflection are built from the same structure
and round-trip in unit tests.

Pipeline creation uses this reflection to reject an incompatible interface or
unsupported fixed-function combination before recording a draw.

#### Status: `feme::cpu::StageArtifactInfo` (partial: R22)

Roadmap R22 lands this section's first slice: `ArtifactInfo` is renamed
`StageArtifactInfo` (`ArtifactAbiVersion` bumped to 3) and gains the `Stage`
tag, a serialized `feme::EntrySignature` `Signature` tail, and side-effect
`Flags` bits (`FEME_CPU_ARTIFACT_USES_DISCARD`/`_DEMOTE`/`_HELPER`, via the
new `feme::cpu::computeSideEffectFlags`), plus `WaveSize`/`GroupSize`/
`GroupSharedSize`/`GroupSharedAlign` -- part of the version-2 layout already,
but populated for the first time here (`feme::cpu::CompiledStage::
getArtifactInfo` for JIT reflection, `feme::Driver`'s CPU retargeting path
for AOT). Resource/sampler/root-constant requirements, depth/coverage/
derivative flags beyond the three landed here, image/sampler requirements, and
the tessellation/mesh/ray fields this section lists all remain open for their
own owning milestones (R25/R29/R30/R34/R35/R37).

Status (roadmap R28): `CompiledStage` now fills the generic stage-tagged pieces
for vertex and fragment artifacts too: `StageArtifactInfo::Stage` is the real
compiled stage, not always `Compute`, and `Signature` carries the serialized
attached `feme::EntrySignature` when one is present on the source module.
`feme::Driver`'s CPU AOT path still only goes through the compute-only pipeline
entry point today, so these new non-compute populations are currently a JIT
reflection capability rather than an AOT one.

## Images and Samplers

### Separate descriptor kinds

Images and samplers must not be squeezed into the existing buffer-oriented
`FemeDescriptor`. Introduce explicit descriptors with FeMe-owned enum values:

```text
FemeImageDescriptor
  base allocation and byte size
  dimensionality and extent
  mip and array ranges
  plane, sample count, and format
  row, slice, mip, and sample layout
  sampled/storage/depth flags

FemeSamplerDescriptor
  min/mag/mip filter
  U/V/W addressing modes
  LOD bias and min/max clamp
  comparison function
  border color
  anisotropy and reduction mode
```

Status (roadmap R29): implemented in
`feme/include/feme/Target/CPU/RuntimeABI.h` field-for-field as sketched
above, with one addition the sketch elided: `FemeImageDescriptor`'s "row,
slice, mip, and sample layout" is a dense-by-mip-level
`FemeImageSubresourceLayout` table (`Offset`/`RowPitch`/`SlicePitch`/
`SampleStride` per level), since a single stride cannot describe every mip
level of a mipped image. `ImageDimension` mirrors
`feme::dxsa::ResourceDimension` minus its buffer case.

API runtimes resolve views into these descriptors at command execution, just
as they materialize buffer descriptors. A descriptor references validated host
storage and layout metadata, never an API image object.

Combined image samplers remain two logical descriptors paired by lowering.
This matches Vulkan's separable model and Direct3D's distinct resource and
sampler heaps without forcing either frontend to synthesize opaque objects.

### Canonical image operations

Source-specific DXIL and SPIR-V operations lower to canonical calls for:

- integer-coordinate load and storage-image store;
- implicit- and explicit-LOD sample;
- bias, gradients, offsets, projection where required, and comparison sample;
- gather and component selection;
- dimensions, mip count, sample count, and residency/status results;
- format-aware storage image atomics where supported.

Each operation carries typed coordinates and operands, not packed API enums.
The CPU resource lowering pass converts it to a scalar helper with an explicit
lane mask. SIMDization either vectorizes a proven common case or scalarizes
active lanes through the helper. Correct scalar helpers come first; specialized
SIMD sampling is a later optimization.

Implicit LOD uses fragment derivatives of the coordinates. It is rejected in
stages where the source specification does not define it unless an API feature
explicitly supplies semantics. Helper invocations may sample and contribute to
LOD calculation but may not perform storage-image writes or atomics.

Status (roadmap R30): DXIL's `dx.op.sample`/`dx.op.sampleLevel`/
`dx.op.textureLoad` raise to LLVM's own `llvm.dx.resource.sample`/
`samplelevel`/`load.level` intrinsics (see Design.md's "Decision: texture
and sampler handle kinds" status note); these -- not a bespoke
`feme.image.*` MLIR dialect -- are the "canonical calls" this section
describes, since they are already target-generic in spelling across DXIL
and SPIR-V (`llvm.spv.resource.sample*` is SPIR-V's counterpart, produced
by the new `ImageSampleExplicitLodPattern`/existing
`ImageSampleImplicitLodPattern` in `feme/lib/Conversion/SPIRVToLLVM/
SPIRVToLLVMPatterns.cpp`) and LLVM's DirectX/SPIR-V backends already
lower them to real wire-format ops, exactly mirroring how a typed buffer
access was never given its own `feme.buffer.*` spelling either.
Native opcode 140 and legacy opcode 69 raw/structured stores also raise
contiguous masks 3/7/15 into packed two/three/four-component i32/FP32
`llvm.dx.resource.store.rawbuffer` calls. Existing CPU vector helpers
retain full-width bounds and 12-byte three-component writes rather than
independent scalar writes. Native SM6.6 heap and SM6.0 bound compute
tests cover exact bits, field strides/sub-offsets, divergent masks,
five lanes, guards and two repeats in normal waves 4/8, reference and
ARM64 AOT-object paths; legacy AOT uses a physical heap. Sparse/dynamic/
oversized masks, packed non-32-bit types and mixed active fields remain
unraised. This is shared CPU buffer evidence, not a new draw or owned
D3D12 result; runtime/SPIR-V implementation and ABI 8 are unchanged.

Packed raw/structured loads also reach the existing CPU vector helpers:
opcode 139 uses contiguous masks 1/3/7/15, preserving explicit widths
for partial uses; legacy opcode 68 infers width only from a complete
leading run of consumed components. Packed i32/FP32 widths two/three/four
are admitted without narrowing scalar support. Invalid masks/types,
sparse/isolated-later legacy uses and status/aggregate uses stay unraised.
Native SM6.6/SM6.0 compute tests verify exact-bit `Load2`/`Load3`/`Load4`
and structured uint4/float3 fields, last-valid and all-zero partial/
large-address reads, divergent uses, guards and two repeats in normal
waves 4/8, reference and ARM64 AOT modes. A separate tail descriptor
avoids legacy source-width coalescing; general legacy partial/coalesced-
width semantics remain unproven. This adds CPU buffer evidence, not draw,
owned-device, runtime/SPIR-V or ABI changes.

Native FP32 structured-buffer follow-up also checks float2/float3/float4
loads and stores at offset 4 with 12/16/20-byte strides in SM6.6 heap and
SM6.0 bound compute shaders across the same CPU modes. Copies preserve
negative zero, signed subnormals/infinities/quiet-NaN payloads and adjacent
values near one without arithmetic. Truncated final vectors and invalid
indices read all zero; partial/invalid writes leave inputs unchanged.
Five lanes, divergent copies, 732 guarded output bytes and two repeats
pass, including 12-byte float3 stores. This is shared native CPU copy/
bounds evidence, not draw, general FP32 arithmetic or owned-device proof;
legacy admission, runtime/SPIR-V code and ABI remain unchanged.

Native raw/structured i32 resource atomics additionally check add/and/or/
xor, signed/unsigned min/max, exchange and successful/failed compare-
exchange in SM6.6 heap and SM6.0 bound compute shaders across the same
CPU modes. Existing getpointer/atomicrmw/cmpxchg and CPU helpers preserve
stride 12 and field offsets 4/8. Independently initialized lane state
checks exact old values, high bits, UINT_MAX + 1 wraparound, divergent
increments, invalid-address zero/no-op behavior and guards twice.
This is shared CPU buffer evidence, not draw, contention, memory-order/
barrier conformance, typed/image/int64 atomic breadth or owned-device proof;
runtime/SPIR-V code, descriptor materialization and ABI are unchanged.

Native typed R32_SINT/R32_UINT atomics also check all nine binary operations
across the two formats, successful/failed compare-exchange, exact old
values, wraparound, divergent increments and element-index bounds in the
same CPU modes. Modern scalar/legacy atomic-only four-component fallback
handles preserve signedness; atomic exchange initializes independent lane
state. Guarded 28-byte state buffers/464-byte output pass twice. This is
CPU atomic evidence, not draw, contention/order/barrier, other-format/
image/int64 atomic, owned-device, runtime/SPIR-V or ABI proof.

The full-mask typed-store follow-up closes the scalar-store gap found by
that atomic probe. Mask-15 i32/FP32 payloads through narrower typed handles
remain four-channel canonical writes, preserving channels that scalar
helpers would fill 0/0/1 on wide descriptors. Native SM6.6/SM6.0 scalar
SINT/UINT/FP32 stores pass R32/RGBA32 exact-output cases across the same
CPU modes with all broadcast channels, special bits, divergent stores,
invalid indices, texel guards and two repeats. Invalid/nonmatching partial
masks, mixed types and non-32-bit promotion remain unraised. This is
shared CPU store evidence, not draw, general typed closure or owned-device
proof; runtime/SPIR-V code, loads/status, atomics and ABI are unchanged.

Native four-component typed loads also execute SDK DXC SM6.6/SM6.0
SINT/UINT/FP32 SRV/UAV shaders on nine R32/RGB32/RGBA32 formats across
the same CPU modes. Exact bits, valid R32 zero-G/B/one-alpha defaults,
RGB32's real 12-byte stride and alpha one versus all-zero incomplete/
invalid loads, valid-end accesses, divergent use, all
input/output words, guards and two repeats pass. Distinct inputs prove
SRV/UAV namespace separation; legacy AOT supplies physical heaps ordered
by space/register/namespace. This is shared CPU load/bounds evidence, not
draw, general typed or owned-device proof; admission, status, runtime/
SPIR-V code and ABI are unchanged.

Native scalar/vector-two typed loads additionally execute SDK DXC
SM6.6/SM6.0 SINT/UINT/FP32 SRV/UAV shaders on matched R32/RG32
formats and wider RGB32 descriptors at both widths across the same CPU
modes. Narrow handles/helpers preserve exact bits and RGB32's physical
12-byte stride. Incomplete RG32/RGB32 elements return zero; missing RGB32
Z invalidates the whole texel even when R/G fit. Upper/negative indices
return zero at both widths. Namespace separation,
valid-end accesses, divergence, all input/output words, guards and two
repeats pass; AOT uses explicit space/register/namespace-ordered heaps.
This is narrow shared CPU load/bounds evidence, not draw, general typed
or owned-device closure; admission, status, runtime/SPIR-V code and ABI
are unchanged.

Typed-buffer opcode-72 field-zero dimensions now raise to
`llvm.dx.resource.getdimensions.x` and lower to the existing shared CPU
typed element-count helper. Descriptor format/byte size, not shader width,
determine complete-element counts without reading texel data. Unsupported
fields, aggregate uses and meaningful mips
remain unraised. Native SDK DXC SM6.6/SM6.0 SINT/UINT/FP32 SRV/UAV
queries pass RGB32 and mixed R32/RG32/RGBA32 layouts across the same
CPU modes, including partial/too-short views, namespace separation,
divergence, guards and repeats. Runtime/SPIR-V code, ABI 8 and argument
layouts remain unchanged. This is shared CPU evidence, not draw, new
stores/advertisements or general typed/owned-device closure.

Byte-address field-zero dimensions now similarly raise/lower to the
existing raw metadata helper with stride one/prefix zero, returning bytes
instead of DWORDs or structured elements. Native SDK DXC SM6.6/SM6.0
SRV/UAV queries pass namespace separation, divergence, output query/store
coexistence, guards and repeats across the same CPU modes. Runtime units
cover odd-byte counts, metadata-only access and inactive/unbound/bounds
zeros. Buffer xy fields remain unsupported.
Runtime/SPIR-V code, ABI 8 and argument layouts are unchanged; this is
shared CPU evidence, not draw, new advertisements or owned-device closure.

Structured-buffer field-zero element counts now also raise/lower to the
raw metadata helper using the handle's declared structure size as stride,
prefix zero. DXC's constant HLSL stride result is preserved, not treated
as a second DXIL dimension field. Native SDK DXC SM6.6/SM6.0 SRV/UAV
queries pass 12/20-byte strides, partial/too-short views, namespaces,
divergence, guards and repeats across the same CPU modes. Runtime tests
confirm metadata-only complete-element counts using the declared stride.
Buffer xy fields and meaningful mips remain unsupported. Runtime/SPIR-V
code, ABI 8 and argument layouts are unchanged; this is shared CPU evidence,
not draw, new advertisements or owned-device/conformance closure.

Heap-backed plain 2D texture scalar/pair dimensions now lower to the
existing CPU metadata width/height helper in any stage, without samplers
or derivatives. FP32/i32 scalar/vector SRV/UAV declarations are admitted
by the same predicate used for early CPU admission. Native SDK DXC SM6.6
passes normal waves 4/8, reference and ARM64 AOT, including width-only,
height-only and paired results, a three-mip base extent, divergent/unbound
indices, query/load coexistence, all words, guards and repeats.
Sampled plain 2D explicit mips/counts use the separate path below.
Non-32-bit declarations, aggregate uses
and bound/static image queries remain outside this CPU path. Runtime/
SPIR-V code, ABI 8 and argument layouts remain unchanged; this is shared
CPU metadata evidence, not draw or owned-device/conformance closure.

Heap-backed 1D/array scalar/pair dimensions now also lower through
existing metadata helpers with literal mip zero. Plain 1D accepts scalar
width; array 1D accepts width or width/layer count. FP32/i32 SRV/UAV
queries share admission/lowering eligibility without samplers or
derivatives. Native SDK DXC SM6.6 passes waves 4/8, reference and ARM64
AOT with three-mip base widths, distinct fixed layer counts, divergent/
unbound indices, query/load coexistence, all words, guards and repeats.
Portable fragment tests verify layer-derived loads and idempotence;
plain 1D base-pair queries remain rejected; explicit queries use the path below. Runtime/
SPIR-V code, ABI 8 and layouts remain unchanged. This is shared CPU
metadata evidence, not draw or bound/static/owned-device closure.

Heap-backed sampled plain 2D explicit dimensions now lower the existing
`getdimensions.levels.xy` form through shared size/level metadata helpers,
without samplers or derivatives, in any stage. LLVM forward lowering and
DXIL raising preserve live mips and map DXIL field 3 to vector element 2.
Native SDK DXC SM6.6 passes waves 4/8, reference and ARM64 AOT for
three valid mip extents, fixed counts, divergent/unbound indices,
query-derived exact integer loads, all words, guards and repeats.
Count-unused native queries now also execute. Writable/unsupported-shape/
undefined-mip canonical forms reject; depth/aggregate uses stay unraised.
Shared helper clamping is unchanged and no native out-of-range-mip
semantics are claimed. Runtime/SPIR-V code, ABI 8 and layouts remain
unchanged; no draw, bound/static images or owned-device closure is added.

Sampled 1D-array explicit dimensions now share this three-component
intrinsic and CPU admission path, selecting the existing 1D-array
size-at-LOD helper for width/fixed layers and the shared total-level helper.
Native SDK DXC SM6.6 passes waves 4/8, reference and ARM64 AOT for
widths 7/3/1 with two layers/three mips and widths 5/2 with three
layers/two mips. Query-derived exact SINT loads, divergent/unbound indices,
skipped-store sentinels, all words, guards and repeats pass; count-unused
queries also execute. Writable explicit queries remain
unsupported. Only valid mips are measured; helper clamping, runtime/SPIR-V
code, ABI 8 and layouts are unchanged. This is shared CPU evidence, not
draw, bound/static image or owned-device/conformance closure.

Sampled plain 1D explicit dimensions now use `getdimensions.levels.x`
for width/total mip count. LLVM forward lowering and FeMe raising map
DXIL fields 0/3 to vector elements 0/1; heap-backed FP32/i32 CPU queries
with defined i32 mips reuse 1D size/level metadata helpers in any stage
without samplers or derivatives. Native SM6.6 covers widths 7/3/1
with three mips and widths 5/2 with two mips, exact query-derived SINT
loads, divergence/unbound zeros, skipped stores, all words, guards and
repeats in waves 4/8, reference and ARM64 AOT. Count-unused queries
execute. Writable/undefined-mip and mismatched-shape canonical forms
reject; base 1D pairs remain unsupported. Only valid native mips are
measured; helper clamping, runtime/SPIR-V code, ABI 8 and layouts remain
unchanged. This is shared CPU evidence, not draw or owned-device closure.

Heap-backed sampled plain-cube FP32/i32 dimensions now lower base scalar/
pair and explicit width/height/mip-count queries through the existing
2D size-at-LOD and total-level helpers, in any stage without samplers or
derivatives. Base queries use mip zero; explicit queries preserve the
live mip and DXIL field-3 count mapping through `getdimensions.levels.xy`.
Native SM6.6 passes waves 4/8, reference and ARM64 AOT, both without a
sampler heap and alongside query-derived explicit-LOD sampling. Base
4x4, three valid face extents, distinct counts, divergent/unbound indices,
skipped stores, every word, guards and repeats pass. Writable cubes and
undefined-mip canonical forms reject. Only valid native
mips are measured; helper clamping, runtime/SPIR-V code, ABI 8 and
layouts remain unchanged. This is shared CPU evidence, not draw or
owned-device/conformance closure.

Heap-backed FP32/i32 2D-array dimensions now accept base scalar/pair/
triple SRV/UAV queries and sampled explicit width/height/layers/mip-count
queries. New xyz/levels.xyz intrinsic forms preserve DXIL fields 0/1/2/3
through symmetric forward/reverse lowering; CPU lowering reuses existing
2D-array size/level metadata helpers in any stage without sampler or
derivatives. Layers stay fixed as mip extents shrink. Native SM6.6 passes
waves 4/8, reference and ARM64 AOT for base/explicit sampled and base
writable queries, query-derived exact SINT loads, divergence/unbound zeros,
skipped stores, all words, guards and repeats. Writable explicit, undefined-
mip and mismatched-shape canonical forms reject; MS dimensions use the
path below. Only valid native mips are measured.
Helper clamping, runtime/SPIR-V code, ABI 8 and layouts remain unchanged.
This is shared CPU evidence, not draw or owned-device/conformance closure.

Heap-backed FP32/i32 3D dimensions accept base x/xy/xyz SRV/UAV queries
and sampled `getdimensions.levels.xyz` with defined i32 mips. Symmetric
forward/reverse mapping keeps width/height/depth separate from total mip
count. Existing 3D size-at-LOD and shared level metadata helpers need no
sampler/derivatives in any stage; depth shrinks with width/height instead
of preserving array layers. Native SM6.6 passes waves 4/8, reference and
ARM64 AOT, each repeated twice, checking every word of 916 bytes,
query-derived exact SINT loads, divergence/unbound zeros, skipped stores
and guards. Writable explicit, undefined-mip and wrong result-form queries
reject. Only valid native mips are measured; runtime/SPIR-V code, helper
clamping, ABI 8 and layouts remain unchanged. This is shared CPU evidence,
not draw or owned-device/conformance closure.

Heap-backed sampled FP32/i32 cube-array dimensions accept base x/xy/xyz
and levels.xyz with defined i32 mips. Existing intrinsic forms and
cube-array size/level metadata helpers preserve face width/height, fixed
cube element count (`ArrayLayers / 6`) and total mip count, without sampler/
derivatives in any stage. Native query-only and query-derived sampling
variants pass waves 4/8, reference and ARM64 AOT, each repeated twice,
checking all 656/736 bytes, divergence/unbound zeros, skipped stores and
guards. Queried counts select the last cube and reverse two real mips.
Writable cube arrays, undefined mips and wrong result forms reject.
Only valid native mips are measured; runtime/SPIR-V code, helper clamping,
ABI 8 and layouts remain unchanged. This is shared CPU evidence, not draw
or owned-device/conformance closure.

Heap-backed sampled FP32/i32 2DMS/array dimensions use new samples.xy/xyz
forms without a mip operand, preserving width/height, optional fixed
layers and sample count through symmetric forward/reverse mapping.
DXIL field 3 is sample count, not total mip count. Count-unused queries
use x/xy/xyz. Existing 2D/array size and sample-count metadata helpers need
no sampler/derivatives in any stage. Native SM6.6 passes waves 4/8,
reference and ARM64 AOT, each repeated twice, checking every word of
332 bytes, query-derived FP32/exact SINT sample loads, divergence/unbound
zeros, skipped stores and guards. Writable/non-heap/non-32-bit, wrong
result forms, samples-on-non-MS and levels-on-MS queries reject. Runtime/
SPIR-V code, existing load/store/status/atomic policy, ABI 8 and layouts
remain unchanged. This is shared CPU evidence, not draw, resolve or
owned-device/conformance closure.

Three-component typed i32/FP32 CPU loads now reuse vector-four helpers
and select XYZ via shared texel-result narrowing, rather than calling
nonexistent `v3` helpers. Physical descriptor formats retain stride and
complete-texel bounds. Portable i32/FP32 tests and native SM6.6/SM6.0
FP32 SRV/UAV RGB32/RGBA32 cases cover XYZ order, 12-byte stride, W
discard, incomplete/invalid all-zero loads, exact bits, namespace separation,
valid-end accesses, divergence, guards and two repeats. Existing image,
raw/non-32-bit, raising, store, status, runtime/SPIR-V and ABI behavior
is unchanged. This is CPU evidence, not draw, general typed-format or
owned-device closure.

Native integer-three typed loads now execute SDK DXC SM6.6/SM6.0 `int3`/
`uint3` SRV/UAV shaders on RGB32/RGBA32 SINT/UINT across the same CPU
modes. Shared RGB32 integer decoding uses a real 12-byte stride, preserves
exact bits and supplies alpha one. Typed scalar/vector-two/vector-four reads,
complete-element dimensions, integer image loads and fixed-alpha border
expansion have runtime tests. Native XYZ order, distinct-W discard, all-zero
incomplete/invalid loads, namespace separation, divergence, guards and
repeats pass. RGB32 integer typed stores remain tested no-ops; Vulkan
advertisements, raising/lowering, SPIR-V code, ABI 8 and argument layouts
remain unchanged. This is shared native CPU evidence, not draw, general
typed-format or owned-device closure.

`feme::cpu::ResourceLoweringPass` (`lowerImageAccesses` in
ResourceLowering.cpp) is the CPU target's consumer, converting a 2D
`dx.Texture`/`dx.Sampler` handle pair's sample/load into
`feme.cpu.image.sample.2d.v4f32`/`samplecmp.2d.f32`/`load.2d.v4f32`
(`feme::cpu::ImageCalls`), implemented by `runtime/CPU/FeMeRuntimeCPU.c`'s
point/bilinear filtering, all five addressing modes, explicit-LOD mip
selection and PCF-style comparison sampling.

A follow-up pass closed R30's two self-contained remaining items:

- **CPU-side SPIR-V-sourced image lowering.**
  `feme::cpu::SPIRVResourceLoweringPass` now recognizes a bound,
  single-sampled, non-arrayed, float 2D `spirv.Image` and a
  `spirv.Sampler`, assigns them slots in the image and sampler heaps
  (numbered independently of the resource heap -- see
  `feme::cpu::BoundResourceClass`), and rewrites
  `llvm.spv.resource.sample`/`samplelevel` and an `OpImageFetch`'s
  `getpointer`+`load` pair into `feme.cpu.image.sample.2d.v4f32`/
  `load.2d.v4f32`. The `{image, sampler}` struct `OpSampledImage` lowers
  to is folded away first, since this design keeps the two descriptors
  separate throughout ("Combined image samplers remain two logical
  descriptors paired by lowering", above). This is what unblocked
  FeMeVulkanDesign.md's V5 deviation: a real Vulkan dispatch can now
  consume a descriptor-set-bound image and sampler.
- **Active-lane SIMD widening for a divergent sample.**
  `feme::cpu::SIMDize.cpp`'s `FunctionWidener` gained `widenImageCall`,
  which scalarizes a divergent `feme.cpu.image.*` call per lane the way
  `widenResourceCall` already did for buffers. It widens operands
  generically rather than positionally, since an image call's shape (two
  heaps, two descriptor indices, several coordinate operands) differs per
  call kind and does not fit `MatchedResourceCall`'s fixed shape (see
  ImageCalls.h's file comment); its `<4 x float>` result decomposes into
  one wide vector per component, exactly like a typed buffer load. A
  uniform sample -- every lane sampling the same coordinates and
  descriptor, the common compute-shader case -- worked before and still
  costs nothing.

What R30 still leaves for a later increment, each for a concrete,
documented reason rather than an oversight:

- **Implicit comparison execution, bias/gradient sampling and gather.**
  Scalar FP32 `SampleCmp` now has checked opcode-64 forward/reverse mapping
  alongside `SampleCmpLevelZero` (65). Undefined/poison wire clamps select
  the plain intrinsic; real zero/nonzero/dynamic MinLod clamps are retained.
  Six-shape LLVM roundtrips and native SDK DXC pixel-shader import pass.
  Heap-backed scalar FP32 1D/2D/cube implicit comparison, including arrays, executes in
  compiled fragment stages with real coarse spatial/direction derivatives and the optional
  shader MinLod clamp. The shared comparison runtime receives implicit LOD,
  the reference and supported offsets; sampler reflection and dead-handle
  cleanup are retained. Tests distinguish derivative-selected mip 1 from
  explicit zero and clamped mip 2, including helper-only lanes, partial waves,
  guards and repeated invocation. Compute/unannotated stages and other
  shapes still fail explicit admission; none are treated as LOD zero.
  Array layers are passed separately and never differentiated; offsets remain
  spatial. Compiled array execution verifies complementary layer depths across
  three mips, divergent layers/references, dynamic zero/two MinLod clamps,
  helper lanes, partial waves and guards. Missing-layer and compute array
  calls reject; native DXC plain/clamped array import/raising is also tested.
  1D uses scalar U and a scalar constant signed offset; 1D arrays add a
  separate layer coordinate. Only U is differentiated. Combined compiled
  1D/array execution tests X- and Y-derived mip selection, dynamic clamps,
  divergent references/layers, helpers and guarded partial waves. Native
  DXC plain/clamped 1D/array pixel shaders pass import/raising coverage.
  Cubes use six coarse derivatives of the raw three-component direction;
  the existing cube runtime projects these before selecting LOD. The fourth
  cube-array coordinate stays separate and is never differentiated. Unused
  scalar offsets accept poison/undef or zero only. Combined compiled
  cube/array execution tests all six faces, both cube elements, both screen
  derivative axes, dynamic clamps, helpers and guarded partial waves.
  Native DXC plain/clamped cube/array import is tested, not bound execution.
  Level-zero comparison now raises and executes
  on the CPU for heap-backed scalar FP32 1D/2D/cube textures, including arrays,
  with constant texel offsets through shared comparison image helpers. Other dimensions,
  dynamic/undefined offsets and half/vector results remain unsupported.
  Plain 1D uses scalar U/offset; array forms add a final FP32 layer
  coordinate and retain spatial-only offsets (one for 1D, two for 2D).
  Implicit DXIL 1D sampling outside fragment stages and non-32-bit 1D/array loading remain
  unsupported.
  Cubes use three-component direction vectors, with a fourth cube-array
  element coordinate, and no spatial offsets. Unused scalar offsets
  accept poison/undef or zero; nonzero/dynamic offsets are rejected.
  FP32 DXIL `SampleBias` now has checked opcode-61 import/raising against
  existing LLVM forward lowering for 1D/array, 2D/array, 3D and cube/array.
  Scalar and two-/three-/four-component FP32 texels use default samplers;
  coordinates/layers, bias, spatial offsets and optional real MinLod clamps
  survive. Undefined/poison clamps select the plain intrinsic; zero and
  dynamic clamps remain clamped. Status/aggregate uses and malformed calls
  stay unraised without an extra sample. Seven-shape roundtrips, idempotence
  and native DXC import pass. Heap-backed FP32 1D/2D/3D/cube biased sampling,
  including arrays, now executes in compiled fragment stages through shared
  helpers, with real coarse spatial/direction derivatives, implicit LOD, bias, supported offsets
  and optional shader MinLod clamps. Scalar/vector results up to the
  declared texel width (at most four) narrow the runtime's four-component
  result. Both derivative axes, mip/texel/component selection, divergent
  bias/clamps, helpers, partial waves and guarded repeats pass. Compute/
  unannotated stages, other shapes, non-heap handles, comparison samplers
  and dynamic/undefined spatial offsets reject explicitly; normal/reference/AOT
  compute rejection is tested. No descriptor materialization is enabled.
  Biased 2D arrays pass a separate third FP32 layer coordinate; only U/V are
  differentiated and both offsets remain spatial. Compiled array execution
  checks distinct layer/mip/texel/component values, divergent layers/bias/
  clamps, helpers and guarded partial waves. Missing-layer coordinates
  still reject; changing only the layer cannot change the mip.
  Cubes pass six raw-XYZ derivatives to the existing face-projection/LOD
  runtime, with a separate undifferentiated cube-array element. Unused scalar
  offsets accept poison/undef or zero only. All six faces, both elements,
  both derivative axes, biased/clamped mip selection and result components
  pass compiled tests with guarded partial waves. Nonzero/dynamic cube
  offsets remain unsupported.
  Biased 1D sampling uses scalar U and a constant signed scalar i32 offset.
  Arrays use (U, layer); only U is differentiated and the offset remains
  spatial. Existing 1D helpers preserve bias and optional shader MinLod
  clamps. Compiled tests check mip-0/mip-1 footprints, both derivative axes,
  layer/mip/texel/component values, divergent layers/bias/clamps and guarded
  partial waves. Malformed coordinates and dynamic/poison/undefined 1D
  offsets reject. Implicit DXIL 1D sampling outside fragment stages and 1D
  loading remain unsupported.
  Biased 3D sampling uses FP32 (U, V, W), six coarse spatial derivatives and
  three constant signed i32 offsets through the existing shared 3D helper.
  Compiled tests isolate each coordinate's LOD contribution on both screen
  axes, signed XYZ offsets, biased/clamped mips, scalar/vector results and
  guarded partial waves. Malformed coordinates/offset widths and dynamic or
  partially undefined offsets reject. Implicit DXIL 3D sampling outside
  fragment stages and non-32-bit 3D loading remain unsupported. All seven raised
  texture shapes have bounded fragment biased execution; broader sampling
  conformance remains open.
  Heap-backed FP32 cube/array `SampleLevel` now uses shared checked
  admission/lowering in any stage with default samplers, FP32 direction/
  array-element coordinates, FP32 LOD and result widths one through four
  up to the declared texel width. Cubes retain an unused scalar zero/
  undef/poison offset. Helpers receive live explicit LOD, six zero
  derivatives, zero bias, separate elements and no shader MinLod clamp.
  All `SampleLevel` calls now avoid the legacy implicit-only fallback;
  malformed coordinates/offsets, comparison samplers, non-heap handles,
  non-FP32 texels and too-wide results reject consistently. Transforms/
  admission verify placeholders, narrowing, reflection and idempotence.
  Compiled fragments check six faces, two cubes, three mips, spatial/
  components, all widths, helpers, masks, partial waves, guards and repeats.
  Native DXC cube/plain-array shaders execute two mips, exact FP32-bit
  half-mip blends and image/sampler clamps through normal waves 4/8,
  reference and AOT-object paths. Other sampling, runtime/SPIR-V lowering,
  ABI 8 and argument layouts are unchanged; no owned D3D12 execution is added.
  Heap-backed FP32 2D/array `SampleLevel` now uses shared checked
  admission/lowering in any stage with default samplers, FP32 U/V or
  U/V/layer coordinates, FP32 LOD, constant signed XY offsets and results
  up to the declared texel width (one through four). Live explicit LOD,
  zero derivatives/bias, separate layers and no shader MinLod clamp
  reach the existing helpers. Malformed shapes/offsets, comparison
  samplers, non-heap handles, non-FP32 texels and too-wide results reject,
  including through the old zero-offset fallback. Transforms/admission
  verify forwarding, narrowing, reflection, idempotence and every-stage
  invalid offsets. Compiled fragment arrays cover all widths, divergent
  mips/layers/coordinates, helpers, masks, guards and repeats. Native DXC
  plain/array shaders execute three rectangular mips, half-mip blends,
  signed/omitted offsets and sampler clamps through normal/reference/
  AOT-object paths with waves 4/8 and partial waves. Implicit 2D/cube
  sampling, runtime/SPIR-V lowering and ABI 8 are unchanged; no owned
  D3D12 execution is added.
  Heap-backed FP32 1D/array `SampleLevel` now executes in any stage with
  default samplers, scalar U or `(U,layer)` coordinates, constant signed
  scalar offsets and scalar/vector results up to the declared texel width
  (at most four). Explicit LOD reaches the existing 1D helpers with zero
  derivatives/bias and no shader MinLod clamp; sampler-owned LOD behavior
  remains unchanged. Compiled fragment and normal/reference compute tests
  verify multi-mip/layer selection, offsets, components, sampler clamps,
  helpers, partial waves, guards and repeats. Native SDK DXC bindless
  1D/array shaders execute through normal/reference/AOT paths with three
  real mips of widths 5/2/1 and two fixed layers, retaining original
  one-mip coverage. New exact FP32-bit checks cover signed/omitted
  offsets, components/layers, negative/upper LOD, half-mip blends and
  sampler clamps at mip 1, with waves 4/8, five lanes, guards and repeat 2.
  Malformed shapes, non-heap handles,
  comparison samplers and dynamic/undefined/poison offsets remain rejected.
  Other ordinary texture shapes and SPIR-V behavior are unchanged.
  This does not materialize bound/static
  descriptors or establish owned D3D12 rendering.
  Heap-backed FP32 3D `SampleLevel` now also executes in any stage with
  default samplers, three-component U/V/W coordinates, FP32 LOD, constant
  signed XYZ offsets and scalar/vector results up to the declared texel
  width (at most four). Explicit LOD reaches the existing volume helper
  with six zero derivatives, zero bias and no shader MinLod clamp.
  Compiled fragment and normal/reference compute tests verify multi-mip
  selection, offsets, components, sampler clamps, helpers, partial waves,
  guards and repeats. Native SDK DXC bindless 3D shaders execute through
  normal/reference/AOT paths with three rectangular mips of extents
  4x2x2, 2x1x1 and 1x1x1, retaining original one-mip coverage. New exact
  FP32-bit checks cover shrinking depth, signed/omitted XYZ offsets,
  components, negative/upper LOD, half-mip blends and sampler clamps
  at mip 1, with waves 4/8, five lanes, guards and repeat 2.
  Malformed shapes, non-heap handles, comparison samplers and dynamic/
  undefined/poison or partially undefined offsets remain unsupported.
  Non-fragment implicit DXIL 3D sampling, non-32-bit 3D loading, other ordinary shapes
  and SPIR-V behavior are unchanged. No bound/static descriptor materialization or
  owned-device execution is enabled.
  Heap-backed FP32 3D `Load` now executes in any stage with three-component
  i32 XYZ coordinates, an i32 mip, constant signed XYZ offsets and scalar/
  vector results up to the declared texel width (at most four). Plain i32
  adds preserve offsets; the volume-load helper receives the explicit mip,
  sample zero and no sampler/derivatives. Native DXIL's all-undefined
  omitted 3D offset raises to zero; partially undefined offsets stay rejected.
  Runtime bounds now use all three
  per-mip extents; negative/out-of-range coordinates and invalid mips read
  zero, preventing higher-mip X/Y aliasing. Compiled normal/reference
  compute tests cover mips, XYZ/components, all result widths, offsets,
  bounds, partial waves, guards and repeats; fragment tests add helper
  masks and divergent mips. Native SDK DXC bindless shaders execute through
  normal/reference/AOT paths on one mip. Malformed shapes, non-32-bit texels,
  non-heap handles and dynamic/undefined/poison offsets remain unsupported.
  Other loading/sampling, SPIR-V lowering, artifact ABI 8 and argument
  layouts are unchanged; bound/static descriptors and owned D3D12 execution
  remain open.
  Heap-backed signed/unsigned i32 3D `Load` now also executes in any stage
  with the same coordinate/mip/offset rules and widths one through four.
  Result scalar types must match the declared texel; the integer helper
  preserves exact bits without FP32 conversions. Integer runtime bounds
  now check every per-mip XYZ extent and invalid mips, returning zero for
  invalid accesses. Compiled signed/unsigned tests distinguish high-bit/
  negative values, mips, XYZ and components through normal/reference
  compute paths, all result widths, offsets, bounds, partial waves, guards
  and repeats. Fragment tests add integer outputs, divergent mips and
  helper masks. Native SDK DXC `int4`/`uint4` shaders execute through normal/
  reference/AOT paths on one mip. Mixed scalar types, non-32-bit texels,
  too-wide results, non-heap handles and dynamic/undefined/poison offsets
  remain rejected. Existing FP32 loads, sampling, other dimensions,
  SPIR-V lowering, artifact ABI 8 and argument layouts are unchanged;
  SPIR-V integer users share the runtime bounds correction. No bound/static
  descriptors or owned-device execution are added.
  Heap-backed FP32 1D/array `Load` now executes in any stage with scalar
  i32 X or paired `(X,layer)` coordinates, an i32 mip, constant signed
  scalar spatial offsets and scalar/vector FP32 results up to the texel
  width (one through four). Wrapping adds offset only X; layers stay
  separate. Existing helpers need no sampler/derivatives. Native omitted
  undefined/poison spatial offsets normalize to zero; canonical dynamic/
  undefined/poison offsets reject. Per-mip width, invalid mip and independent
  layer checks return zero for invalid accesses, preventing higher-mip
  aliasing; SPIR-V FP32 users share the runtime correction. Compiled
  normal/reference compute tests cover three mips, layers, components,
  all result widths, offsets, bounds, partial waves, guards and repeats.
  Fragment tests add divergent mips/layers and helper masks. Native SDK
  DXC shaders execute through normal/reference/AOT paths on one mip.
  Non-32-bit 1D/array loads remain unsupported. Existing 3D loads, sampling,
  SPIR-V lowering, artifact ABI 8 and argument layouts are unchanged;
  no bound/static descriptors or owned-device execution are added.
  Heap-backed signed/unsigned i32 1D/array `Load` now also executes in any
  stage with the same coordinate/mip/offset rules and widths one through
  four. Matching result/texel scalar types use integer helpers and shared
  narrowing without FP32 conversions. Per-mip width, invalid mip and
  independent layer checks now match FP32, returning zero for invalid
  accesses; SPIR-V integer users share the runtime correction. Compiled
  normal/reference compute tests distinguish exact high-bit/negative and
  adjacent non-FP32-exact components, mips, layers and X with all result
  widths, offsets, bounds, partial waves, guards and repeats. Fragment
  tests add integer outputs, divergent mips/layers and helper masks.
  Native SDK DXC plain/array `int4`/`uint4` shaders execute through normal/
  reference/AOT paths on one mip. Mixed scalar types, non-32-bit texels,
  too-wide results, non-heap handles and dynamic/undefined/poison offsets
  remain rejected. Existing FP32 loads, 3D loads, sampling, SPIR-V lowering,
  artifact ABI 8 and argument layouts are unchanged; no bound/static
  descriptors or owned-device execution are added.
  The existing heap-backed FP32 2D/array `Load` path now shares
  stage-independent admission/lowering with paired `(X,Y)` or
  three-component `(X,Y,layer)` i32 coordinates, an i32 mip, constant
  signed XY offsets and scalar/vector results up to the declared FP32
  texel width (one through four). Wrapping adds offset only X/Y; layers
  stay separate. Existing helpers receive sample zero without samplers/
  derivatives. The old zero-offset-only fallback is removed. Malformed
  coordinates, padded array offsets, integer/non-FP32 texels, too-wide
  results, non-heap handles and dynamic/undefined/poison or partial offsets
  reject. Native omitted undefined/poison XY offsets raise to zero;
  canonical offsets remain strict. Runtime checks both per-mip spatial
  extents, invalid mips and independent layer bounds, returning zero for
  invalid accesses; SPIR-V FP32 users share the correction. Compiled
  normal/reference compute tests distinguish rectangular mips, X/Y,
  layers/components, all result widths, offsets, bounds, partial waves,
  guards and repeats; fragment tests add divergent mips/layers and helper
  masks. Native SDK DXC plain/array shaders execute through normal/
  reference/AOT paths on one, two and three real mips. The 5x3/2x1/1x1
  chain retains two fixed layers and checks exact negative quarter-valued
  FP32 bits, signed/omitted offsets, first/last texels and all lower/
  upper X/Y/layer/mip bounds, with normal waves 4/8, five lanes, guards
  and repeat 2.
  Existing 1D/3D loads, sampling,
  SPIR-V lowering, artifact ABI 8 and argument layouts are unchanged;
  no bound/static descriptors or owned-device execution are added.
  Heap-backed signed/unsigned i32 2D/array `Load` now also executes in any
  stage with the same coordinate/mip/offset rules and widths one through
  four. Matching result/texel scalar types use integer helpers and shared
  narrowing without FP32 conversions. Integer per-mip X/Y, invalid mip
  and independent layer checks match FP32; invalid accesses read zero.
  SPIR-V integer users share the runtime correction. Compiled
  normal/reference compute tests verify exact high-bit/negative and
  adjacent non-FP32-exact components, rectangular mips, X/Y/layers, all
  result widths, offsets, bounds, partial waves, guards and repeats.
  Fragment array tests add integer outputs, divergent mips/layers and
  helper masks. Native SDK DXC plain/array `int4`/`uint4` shaders execute
  through normal/reference/AOT paths on one, two and three real mips.
  The 5x3/2x1/1x1 chain retains two fixed layers and checks exact integer
  bits, signed/omitted offsets, first/last texels and all lower/upper
  X/Y/layer/mip bounds, with normal waves 4/8, five lanes, guards and
  repeat 2. Mixed scalar types,
  non-32-bit texels, too-wide results, non-heap handles and dynamic/
  undefined/poison or partial offsets reject. Existing FP32 loads,
  1D/3D loads, sampling, SPIR-V lowering, artifact ABI 8 and argument
  layouts are unchanged; no bound/static descriptors or owned-device
  execution are added.
  Heap-backed FP32 `Texture2DMS::Load`/`Texture2DMSArray::Load` now execute
  in any stage. Native opcode 66 chooses `llvm.dx.resource.load.ms` for
  `dx.MSTexture`, preserving the sample index instead of treating it as a
  mip. Shared matching requires FP32 texels/results of widths one through
  four, paired/three-component i32 coordinates, an i32 sample and
  constant signed XY offsets. Existing 2D/array helpers receive mip zero,
  the live sample and a separate layer without samplers or derivatives.
  FP32 runtime sample bounds prevent invalid indices from aliasing another
  texel/row/layer; SPIR-V FP32 users share the correction. Compiled
  normal/reference compute and fragment array tests cover samples,
  components, coordinates/layers, bounds, helper masks, partial waves,
  guards and repeats. SDK DXC FP32 shaders pass import/raising and
  normal/reference/AOT execution with runner MS YAML. Integer MS
  execution is covered below.
  MS sampling and canonical dynamic/
  undefined/poison or partial offsets remain rejected. Artifact ABI 8,
  argument layouts and SPIR-V lowering are unchanged; bound/static
  descriptors and owned-device execution remain open.
  Heap-backed signed/unsigned i32 MS `Load` now also executes in any stage
  under the same coordinate/sample/offset rules. Integer helpers and
  shared narrowing preserve exact bits for matching scalar types and
  widths one through four. Runtime sample bounds now match FP32,
  preventing invalid samples from aliasing another texel/row/layer;
  SPIR-V integer users share the correction. Runtime and compiled
  normal/reference compute tests distinguish exact components, samples,
  coordinates/layers, offsets and bounds with partial waves, guards and
  repeats; fragment array tests add integer outputs, divergent samples/
  layers and helper masks. SDK DXC `int4`/`uint4` shaders pass native
  import/raising and normal/reference/AOT execution with runner MS YAML.
  Mixed scalar types, non-32-bit texels, too-wide results,
  non-heap handles and dynamic/undefined/poison or partial offsets remain
  rejected. Native raising, FP32 MS/single-sample loads, sampling, artifact
  ABI 8 and argument layouts are unchanged; bound/static descriptors and
  owned-device execution remain open.
  Runner YAML accepts `2d-ms`/`2d-ms-array` and a positive `sample-count`
  in `images`/`image-bindings`, with checked one-mip, sample-interleaved
  row/slice/layer layouts. Non-MS defaults are unchanged. Counts,
  extents/layers, overflow and host allocation limits are validated.
  Native SDK DXC FP32/SINT/UINT fixtures now execute in all three CPU
  paths with distinct samples, rows/layers/components, offsets, bounds,
  partial waves, guards and repeats. Canonical tests add counts 1/2/8,
  zero-filled samples and last-row/layer addressing. MS images keep one mip;
  D3D12 MSAA-quality/support and owned-device execution remain open.
  Runner YAML also accepts `mip-levels`, default 1, in [1, 32] for non-MS
  dimensions. Checked mip-major layouts halve/clamp spatial extents and
  3D depth, retain fixed physical array/cube layers and check cumulative
  offsets before allocation. Single-mip defaults and zero-fill remain
  unchanged. Canonical all-path fixtures cover non-power-of-two mips,
  1D/2D arrays, 3D depth, mip 31, trailing zero-fill and cube/array linear
  half-mip blending. Native SDK DXC FP32/SINT/UINT 2D/plain-array fixtures
  execute two real mips with signed offsets, layers/components, invalid
  mips, exact integer bits, partial waves, guards and repeats.
  Native FP32/SINT/UINT 1D/plain-array and 3D load fixtures also execute
  three real mips through all three CPU paths, retaining original
  one-mip checks. Widths 5/2/1 keep fixed array layers; rectangular 3D
  extents 4x2x2/2x1x1/1x1x1 shrink depth. Signed offsets, first/last
  texels/components, invalid X/layers/mips and upper XYZ bounds are
  checked with exact integer bits, waves 4/8, five lanes, guards and
  repeat 2. No compiler/runtime implementation change was needed.
  Image-binding preparation is checked without bound-image execution.
  This is CPU storage/execution, not D3D12 mip/format support or
  owned-device execution; artifact ABI 8 and argument layouts are unchanged.
  Heap-backed FP32 3D implicit `Sample` now executes in fragment stages
  with default samplers, three-component U/V/W coordinates, constant signed
  XYZ offsets and scalar/vector results up to the declared texel width (at
  most four). Six real coarse spatial derivatives drive LOD through the
  volume helper with zero shader bias and no shader MinLod clamp. Compiled
  tests isolate signed U/V/W derivatives on both screen axes for mips
  0/1/2, signed offsets, all four result widths, helpers, partial waves,
  guards and repeats. Native SDK DXC pixel shaders pass import/raising;
  real shader-clamped variants stay raw. Non-fragment calls and malformed/
  dynamic/undefined/poison offsets remain rejected, including normal/
  reference/AOT compute admission. Non-32-bit DXIL 3D loading, other sampling, SPIR-V,
  artifact ABI 8 and argument layouts are unchanged; bound/static
  descriptors and owned D3D12 execution remain open.
  Heap-backed FP32 1D/array implicit `Sample` now executes in fragment
  stages with default samplers, scalar U or `(U,layer)`, constant signed
  scalar offsets and scalar/vector results up to the declared texel width
  (at most four). Real coarse dU/dX and dU/dY select LOD through existing
  1D helpers with zero shader bias, no shader MinLod clamp and a separate,
  undifferentiated array layer. Compiled tests vary signed derivatives on
  both screen axes to select mips 0/1/2, with layers, offsets, components,
  helpers, partial waves, guards and repeats. Native SDK DXC plain/array
  pixel shaders pass import/raising; real shader-clamped variants stay raw.
  Non-fragment calls and malformed/dynamic/undefined/poison offsets remain
  rejected, including normal/reference/AOT compute admission. DXIL 1D
  loading, other ordinary shapes, explicit LOD and SPIR-V behavior are
  unchanged; no bound/static descriptor materialization or owned-device
  execution is enabled.
  FP32 DXIL `SampleGrad` now raises opcode 63 against LLVM's existing forward
  lowering for 1D/array, 2D/array, 3D and cube/array textures. Scalar/vector
  FP32 texels up to four components use default samplers. Coordinates/
  layers, dP/dX, dP/dY, signed/dynamic spatial offsets and optional real
  MinLod clamps survive; gradient width excludes array layers. Undefined/
  poison clamps select the plain intrinsic; zero/dynamic clamps remain
  clamped. Shared bias/gradient guards validate operands, complete results
  and every result use before adding a sample. Malformed calls and
  status/aggregate/out-of-width uses stay unraised without an extra read.
  Seven-shape roundtrips, raw guards, idempotence and native DXC plain/clamped
  import pass. Heap-backed FP32 1D/2D/3D/cube gradient sampling (including arrays)
  executes in any stage with default samplers, shape-matched coordinates/
  gradients and optional shader clamps. 1D/2D/3D use constant signed offsets;
  cubes require an unused zero/undef/poison scalar offset. Array elements
  remain coordinate-only, excluded from scalar U, two-component U/V or
  three-component raw-direction gradients. Scalar/vector results cannot
  exceed the declared texel width (at most four). Supplied gradients drive
  the existing projection/LOD helpers without synthesized derivatives or
  an LOD-zero approximation. Compiled fragment and normal/reference
  compute tests verify multi-mip/face/element selection; single-mip runner
  tests cover normal/reference/AOT execution. Actual SDK DXC SM6.6
  2D/plain-array and 3D gradient shaders also execute three real mips
  through normal waves 4/8, reference and ARM64 AOT-object paths. Live
  U/dX, negative V/dY and 3D W/dX distinguish mips 0/1/2; shader MinLod
  floors 0.5/1.5 check exact FP32-bit half-mip blends. Independent plain-
  gradient samples check sampler clamps at mip 1, with signed/omitted
  offsets, fixed layers, shrinking depth, components, five lanes, guards
  and repeat 2. Native 1D/plain-array and cube/plain-array gradient
  shaders also execute three real mips through the same CPU paths.
  Scalar 1D gradients/offsets and negative U/dY check mips 0/1/2 and
  RGBA components/layers. Scalar cube texels/results check all faces/
  elements and face-local tangent projection on both screen axes;
  joint direction/gradient scaling by one/two preserves LOD. Exact-bit
  shader half-mip blends and sampler clamps at mip 1 pass with five/
  thirteen lanes, guards and repeat 2. Native gradient execution
  evidence now spans all seven raised shapes. 1D gradients/offsets are scalar;
  3D coordinates, gradients and offsets have three U/V/W components.
  All seven raised gradient shapes have bounded CPU execution; malformed
  or non-heap calls remain explicitly rejected. No descriptor
  materialization or owned-device execution is enabled.
  For remaining gather forms, the DXIL import half is still blocked upstream.
  Update (roadmap L58): an ordinary, non-comparison
  `Bias` operand is now implemented on the SPIR-V import side, scoped to
  `Plain2D`/`Cube` only (matching roadmap L26's own `MinLodClamp` scope
  precedent); ordinary DXIL `Sample`/`SampleLevel` still pass zero bias to
  the CPU runtime, while heap-backed FP32 1D/2D/3D/cube `SampleBias` (including arrays) passes real
  bias in fragment stages. A `Dref`+`Bias`
  combination (depth-comparison sampling with a bias) remains entirely
  unimplemented on both frontends. Update (roadmap L59): explicit-`Grad`
  gradient sampling is likewise now implemented on the SPIR-V import
  side, scoped to `Plain2D`/`Cube`, `fixed`/`float` (non-integer) channel
  formats, `fragment`/`vertex` stages only -- reusing `createSample2D`/
  `createSampleCube`'s existing screen-space-derivative operands
  unchanged (the runtime's own implicit-LOD mip/anisotropy math is
  agnostic to whether a derivative was synthesized, zeroed, or supplied
  explicitly), so no new runtime entry point was needed.
  `Array2D`/other-shape SPIR-V gradient sampling,
  integer-channel/`compute`-stage/sparse-residency SPIR-V gradient
  sampling, and a `Dref`+`Grad` depth-comparison combination all remain
  unimplemented (see roadmap L60). Update (roadmap L60(a), partial):
  `CubeArray`'s own `Bias`/`MinLodClamp`/`Grad` sampling is now also
  implemented on the SPIR-V import side, reusing
  `createSampleCubeArray`'s existing roadmap L56 screen-space-derivative
  operands unchanged, mirroring `Cube`'s own L58/L59 precedent exactly;
  `Array2D` gradient/bias/clamp sampling remains entirely unimplemented,
  since (unlike `CubeArray`) `createSample2DArray` has no
  derivative-operand infrastructure to build on yet. Update (roadmap
  L60(a), complete): `Array2D`'s own `Bias`/`MinLodClamp`/`Grad` sampling
  is now also implemented on the SPIR-V import side, extending
  `createSample2DArray` with the same six operands `createSample2D`
  already has (real screen-space derivatives, `Bias`, `MinLodClamp`),
  deliberately without a `ConstOffset` pair (still roadmap L33 scope);
  `femeCpuImageSample2DArrayV4F32` was upgraded in the same change from
  an always-single-tap implementation to the same
  `femeRTPlanImplicitLod`-based anisotropic multi-tap implementation
  every other implicit-LOD sample entry point uses. Both `CubeArray` and
  `Array2D` now have full `Bias`/`MinLodClamp`/`Grad`-operand-lowering
  parity with `Plain2D`/`Cube`; a shared, unrelated `VulkanBuffer`
  register-bound-resource-handle gap (not this row's own scope) still
  blocks a passing real `texturegrad` CTS case for either arrayed shape,
  and `shaderResourceMinLod` remaining disabled still blocks a real
  `MinLodClamp` CTS case for any shape. Update (roadmap L52(c)): the
  separate depth-comparison (`Dref`) sample family's own `MinLod` clamp
  operand (`llvm.spv.resource.samplecmp.clamp`, distinct from the
  ordinary-sample `MinLodClamp` operand this bullet otherwise describes)
  is now also implemented on the SPIR-V import side, scoped to
  `Plain2D`/`Array2D`/`Cube`/`CubeArray` (mirroring this same bullet's
  ordinary-sample shape precedent); `Plain1D`/`Array1D` shadow sampling
  still has no `MinLod`-clamp counterpart, matching those two shapes'
  pre-existing `ConstOffset` exclusion. As with the ordinary-sample case,
  `shaderResourceMinLod` remaining disabled means no real CTS case
  measures this yet -- every real `Dref`+`MinLod`-clamp CTS case pairs
  its clamp with a `Bias` or explicit `Grad` operand this depth-
  comparison family still does not support (see the `Dref`+`Bias`/
  `Dref`+`Grad` notes above).
- **1D and 3D/cube sampling**, and on the SPIR-V side an arrayed or
  multisampled storage image, or a non-mandatory-format/format-agnostic
  storage image (roadmap H19a closed the non-arrayed, non-multisampled,
  mandatory-format-floor `Plain2D` storage-image read/write case -- see
  its own "Update" below; H19b/H19c/H19d track the remaining shapes/format
  breadth).
  The runtime helpers' addressing/format/filtering building blocks are
  dimension-agnostic (see `runtime/CPU`'s own scope note), so these are a
  mechanical, on-demand extension rather than a redesign. A SPIR-V image
  view over a nonzero base array layer is likewise unmodeled: a
  `FemeImageDescriptor`'s per-mip `Offset`s are relative to the image
  base, and the ABI has no base-layer field to add the (per-mip) layer
  offset with, so a Vulkan frontend leaves such a binding unwritten rather
  than silently addressing layer 0.
- **Texel offsets.** Both `feme::cpu::ResourceLoweringPass` and
  `feme::cpu::SPIRVResourceLoweringPass` only lower a sample/load whose
  offset operand is a compile-time-zero constant; a nonzero offset is left
  as an unraised `llvm.dx.resource.*`/`llvm.spv.resource.*` call rather
  than silently dropped.
  Update (W2(a)/W3(b)): this describes the initial zero-offset-only path.
  The bounded DXIL FP32 2D/array load path now preserves constant signed
  XY offsets as wrapping integer coordinate adds; array layers are never
  offset. Its shared matcher rejects malformed/dynamic/undefined/poison
  offsets rather than dropping them. Other bounded DXIL load/sample
  follow-ups are described above; this update makes no new SPIR-V
  lowering or external CTS claim.

**Update (roadmap E26, closed):** an integer-format image can now be
fetched. `feme::cpu::ImageCalls` gained `ImageCallKind::Load2DI32`/
`createLoad2DI32`, the canonical `feme.cpu.image.load.2d.v4i32` call --
same shape as the existing float `Load2D`, just `<4 x i32>`-returning.
`feme::cpu::SPIRVResourceLoweringPass::classifySampledImage2DHandle` now
accepts an `i32`-channel 2D sampled-image handle alongside the existing
float one (SPIR-V's `OpTypeImage` "Sampled Type" operand is always a
single scalar, never a vector, so the channel type alone decides), and
`hasOnlySupportedImageUses` narrows an integer-channel handle's uses to
`OpImageFetch` only -- SPIR-V never legalizes a filtered
`OpImageSample*` against an integer-sampled image, so a filtered-sample
`ImageCallKind` for one is deliberately not added; there is nothing for it
to mean. `FeMeRuntimeCPU.c`'s `femeRTImageFormatElementSize` (shared with
the float path -- a texel's byte size does not depend on which vector
type reads it back) and a new `femeRTUnpackImageTexelI32` decode the
mandatory-sampled `_UINT`/`_SINT` formats the Vulkan spec's own
"Mandatory Format Support" tables list (`R32G32B32A32_UINT`/`_SINT`,
`R16G16B16A16_UINT`/`_SINT`, `R8G8B8A8_UINT`/`_SINT`,
`R10G10B10A2_UINT`), and `formatFeatureFlags` (Format.cpp) now advertises
`SAMPLED_IMAGE_BIT` (never `_FILTER_LINEAR_BIT`, for the same "no filtered
integer sample" reason) for exactly that set. `SIMDize.cpp`'s
`widenImageCall` needed no change at all: it was already generic over its
scalar helper's result element type, so a divergent
`feme.cpu.image.load.2d.v4i32` call widens the same way a divergent
`v4f32` one already did.

**Update (roadmap H7i, in progress):** "Implicit LOD uses fragment derivatives
of the coordinates" above was, until now, aspirational rather than real:
every implicit-LOD sample resolved to mip level 0 unconditionally, since
no screen-space-derivative computation existed anywhere in the sampling
path. `ImageCalls.h`/`.cpp`'s `Sample2D` call shape gains four new
`DUdX`/`DUdY`/`DVdX`/`DVdY` float operands (between the `v` coordinate and
`lod`), and a new shared `feme::cpu::getOrSynthesizeSample2DDerivatives`
helper synthesizes real `feme.stage.derivative.{x,y}.coarse` calls on the
`(U, V)` operands for a Fragment-stage implicit sample -- the only stage
an implicit `texture()`/`Sample()` is ever legal from -- returning zero
constants otherwise (unchanged prior behavior). Both
`ResourceLowering.cpp` (DXIL) and `SPIRVResourceLowering.cpp` (SPIR-V)
call this helper symmetrically for their `Plain2D` sample case. Since
resource lowering runs before `LinearizePass`/`SIMDizePass`/
`WaveLoweringPass` in the CPU pipeline (`Pipeline.cpp`), these synthesized
derivative calls flow through the rest of the pipeline exactly like a
user-authored `dFdx`/`dFdy` call, reusing `WaveLoweringPass`'s existing
quad-lane derivative machinery with no changes needed there.
`runtime/CPU/FeMeRuntimeCPU.c`'s new `femeRTPlanImplicitLod` consumes
those real derivatives, implementing the standard "scale factor and level
of detail" formula (texel-space footprint extents along each screen axis,
the major/minor extents' ratio) to produce a genuine per-sample mip
level, and -- when `FEME_SAMPLER_ANISOTROPY_ENABLE` is set -- a tap count
bounded by the sampler's own `MaxAnisotropy`, with per-tap UV offsets
spread symmetrically along the footprint's major axis;
`femeCpuImageSample2DV4F32` averages these taps at the one derived mip
level. `SIMDize.cpp`'s `widenImageCall` needed no change, since it widens
`feme.cpu.image.*` calls generically by argument count rather than named
fields. This is scoped to the plain `Sample2D` shape only -- the one the
real `dEQP-VK.texture.filtering.2d.*anisotropy*` CTS cases exercise --
`Sample2DArray`/`SampleCube`/`SampleCubeArray` implicit samples are
unchanged, still always resolving to mip level 0, a known, pre-existing,
unrelated limitation left for a later increment (`SampleCube`/
`SampleCubeArray`'s own share of this limitation was later closed by
roadmap L56, below; `Sample2DArray`'s remains open). A real
`dEQP-VK.texture.filtering_anisotropy.*` CTS re-run, however, found this
filter kernel is never actually reached: every graphics-pipeline case in
that group (0/128), and in the broader, unrelated
`dEQP-VK.texture.filtering.2d.*` group (0/1698), fails
`vkCreateGraphicsPipelines` on a pre-existing, generic
`SPIRVResourceLoweringPass` gap -- it does not recognize a single combined
`OpTypeSampledImage`-style `handlefrombinding` call, the shape glslang
emits for an ordinary GLSL `uniform sampler2D` declaration, as opposed to
the separately-declared-then-composed image+sampler pattern its
classification logic expects. Tracked as roadmap H13d, since closed, along
with four further sampling-correctness gaps its own closure exposed
(roadmap H14 through H18: all-zero resource reads, a missing LOD clamp,
mag/min filter selection swapped, no trilinear blend, and an off-by-one
bit shift in one packed texture format's own decoder, respectively) --
`dEQP-VK.texture.filtering.2d.*` is now fully clean (0 `Fail`), and a real
re-run of `dEQP-VK.texture.filtering_anisotropy.*` confirms this filter
kernel is genuinely reached and passes (64/64 real graphics-pipeline
cases, the other 64 honestly `NotSupported` for an unrelated
compute-format gap). `PhysicalDeviceInfo.cpp` now advertises
`samplerAnisotropy` (`maxSamplerAnisotropy` raised to `16.0f`, the value
real GPU drivers typically report).

**Update (roadmap L56, closed):** `SampleCube`/`SampleCubeArray`'s own
share of the "still always resolving to mip level 0" limitation noted
just above is now closed too. Since cube face selection
(`femeRTSelectCubeFace`) is itself a runtime decision -- depending on
concrete direction-vector values, not known at IR-lowering time --
face-local UV derivatives can't be synthesized at the IR level the way
`Plain2D`'s screen-space derivatives are. Instead, a new
`getOrSynthesizeSampleCubeDerivatives` helper differentiates the raw
direction vector (`DirX`/`DirY`/`DirZ`) at the IR level (via the same
`feme.stage.derivative.*` machinery, Fragment-stage-gated identically to
the `Plain2D` helper), threading 6 new derivatives through
`createSampleCube`/`createSampleCubeArray`'s new operands into the
runtime. There, once `femeRTSelectCubeFace` has resolved which face's
`RawU`/`RawV`/`RawMajor` triple applies, a new
`femeRTComputeCubeUVDerivatives` helper applies the quotient rule
(`d(N/M)/dp = (dN/dp*M - N*dM/dp)/M^2`) to produce ordinary face-local
`dU/dp`/`dV/dp` derivatives, which a new `femeRTComputeCubeClampedLod`
helper feeds into the already-existing, unmodified
`femeRTPlanImplicitLod`. `Sample2DArray`'s own share of this limitation
remains open.

**Update (roadmap H19a, closed):** a storage image (`Sampled == 2`) can now
be read *and* written, for the plain, non-arrayed, non-multisampled 2D
shape and exactly the Vulkan spec's mandatory storage-image format floor
(`R32_{SFLOAT,UINT,SINT}`, `R32G32B32A32_{SFLOAT,UINT,SINT}`) --
previously `SPIRVResourceLoweringPass::classifySampledImage2DHandle`
explicitly rejected any storage image outright, and no
`feme.cpu.image.store.*` runtime entry point existed at all.
`ImageCalls.h`/`.cpp` gained `ImageCallKind::Store2D`/`Store2DI32`
(`feme.cpu.image.store.2d.v4f32`/`v4i32`), a `(heap, heap_count, index, x,
y, texel, mask) -> void` call shape annotated with a writing
`MemoryEffects::argMemOnly(ModRefInfo::Mod)` (every other `feme.cpu.image.*`
call only reads, `ModRefInfo::Ref`). A new `HandleKind::StorageImage2D` in
`SPIRVResourceLoweringPass` classifies a storage-image handle
(`classifyStorageImage2DHandle`, mirroring the existing sampled-image
classifier but requiring `Sampled == 2`, `Dim == 2D`, non-arrayed,
non-multisampled, `Plain2D` only) and `hasOnlySupportedStorageImageUses`
accepts a `getpointer` call used by a `LoadInst`, a `StoreInst`, or both on
the same binding (the CTS's own `load_store` idiom reads and writes
through the same descriptor). `femeCpuImageStore2DV4F32`/`V4I32`
(`FeMeRuntimeCPU.c`) mirror the existing bounds-checked fetch helpers'
shape for a bounds-checked, format-encoding write, closing a pre-existing,
narrower gap along the way: `R32_UINT`/`R32_SINT`'s unpack side had never
been added for a *storage* image (roadmap E26 only closed it for
*sampled*-image mandatory formats). `Format.cpp` now advertises
`VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT` for exactly the 6-format floor.

A real CTS re-run surfaced two further, genuinely separate compiler-phase
gaps this shape's own real shader reached for the first time -- neither
storage-image-specific, both real, general prerequisites this row's own
verification exposed rather than caused: `feme-cpu-simdize`'s
`widenImageCall` had only ever widened read-only `feme.cpu.image.*`
calls, so it looked its new `Store2D`/`Store2DI32` calls' vector-typed
`Texel` operand up in the scalar `Widened` map instead of
`WidenedVectorComponents` (where a divergent vector value is actually
decomposed, exactly like `widenResourceCall`'s own vector `StoredValue`),
used the wrong lane mask (`Env.EntryMask`, a read's mask, rather than
`Env.SideEffectMask`, a write's), and never accounted for a void-returning
call's `Result`-vector construction at all; and a
`dEQP-VK.image.load_store.with_format.2d.r32_sfloat` reduction found this
shape's own `gl_GlobalInvocationID.xy` coordinate computation spills
through a vector-typed `alloca` accessed one element at a time via
`getelementptr` -- the common SPIR-V `Function`-storage-class local
variable lowering -- which `PreparePass`'s existing `PromotePass`
(`mem2reg`) alone refuses to promote at all (`isAllocaPromotable`'s
documented precondition excludes any `getelementptr` use), so
`PreparePass` now runs `SROAPass` first, splitting such an `alloca` into
per-element scalars `mem2reg` can then promote away entirely into pure SSA
`insertelement`/`extractelement`. A real re-run of
`dEQP-VK.image.load_store.with_format.2d.*` (the non-arrayed subset, 78
cases) confirms the fix: the 12 mandatory-format cases now all Pass (down
from 12 `Fail`), the remaining 66 honestly `NotSupported`. This is scoped
to the `Plain2D` shape only -- an arrayed, 1D/3D, cube/cube-array, or
non-mandatory-format/format-agnostic/multisampled storage image is still
unimplemented, tracked as roadmap H19b/H19c/H19d.

**Update (roadmap L76(a), closed):** a storage image's own
`OpImageWrite`/`OpImageRead`-via-`getpointer` Texel operand can now be
*any* width from 1 to 4 components, not only the full `<4 x float>`/
`<4 x i32>` every shape above assumed. The roadmap's own framing of this
row as an `Array2D`-specific ("`RWTexture2DArray` is entirely rejected")
gap turned out to be too narrow: real `dxc -spirv` compiles confirmed the
same rejection for a *plain, non-arrayed* `RWTexture2D<float>` and for a
2-component `RWTexture2D<float2>` too -- `classifyStorageImage2DHandle`'s
`Array2D`-shape/coordinate-width handling was already entirely correct
and needed no change at all; the real bug was `hasOnlySupportedStorageImageUses`
and the Store/Load lowering sites both hardcoding the Texel *value*'s own
width to exactly 4, orthogonal to the `ImageShape` coordinate enum. This
asymmetry -- unlike a sampled image's `OpImageRead`/`OpImageFetch`, which
`dxc` always emits at the full 4-wide return width regardless of the
underlying format, `OpImageWrite`'s own Texel operand (and, per this fix,
a storage image's own `Load`) is emitted by `dxc` at *exactly* the
shader's declared `RWTexture*<T>` element width -- is the crux of the
bug, and is real only for HLSL-sourced shaders: GLSL's `imageStore`/
`imageLoad` built-ins always operate on a full `vec4` regardless of the
bound format, which is why no existing `dEQP-VK.image.load_store.*` CTS
case (all GLSL-sourced) had ever exercised this path, and why this fix
required its own new HLSL-shaped manual repros rather than a CTS-driven
discovery. `storageImageTexelWidth`/`isIntegerStorageTexelType` (new,
`SPIRVResourceLowering.cpp`) generalize the old `isV4I32`/`isV4F32`-only
width check to accept a scalar or 2/3/4-wide vector of the right element
type; `widenStorageImageTexel` (Store side) zero-pads a narrower Texel up
to the runtime's fixed 4-wide calling convention via `InsertElement`
before the unchanged per-shape `createStoreXX` dispatch, and
`narrowStorageImageTexel` (Load side) shuffles/extracts the runtime's
always-4-wide result back down to the shader's own declared width after
the unchanged per-shape `createLoadXX` dispatch -- both are no-ops when
the Texel is already exactly 4-wide, so every prior full-4-wide test case
is unaffected. No runtime (`FeMeRuntimeCPU.c`) change was needed:
`femeRTPackImageTexel`/`femeRTStoreTexel2D` already only read/write the
bound image's own real channel count, silently ignoring unused padding
lanes in the always-4-wide argument -- confirmed via direct inspection
before this fix was scoped, keeping the whole change confined to the
IR-lowering layer. Verified against all three of this row's own real
repro shapes (a plain scalar `RWTexture2D<float>`, a plain 2-component
`RWTexture2D<float2>`, and the exact named `RWTexture2DArray<float>`
repro `Feature/Textures/Array.UnalignedRowPitch.test`): all three now
clear pipeline creation and produce byte-exact expected output. A real
CTS re-run of the closest analogous group,
`dEQP-VK.image.load_store.{with,without}_format.2d*.r32*sfloat*` (the
mandatory-format single/dual-channel formats), is unaffected as expected
(GLSL-sourced, doesn't exercise the narrow-Texel path either way) but
confirms **30/30 Pass, 0 Fail**, and the full `load-store.txt` mustpass
regression caselist (3446 cases) confirms **2346/3446 Pass, 0 Fail** --
no regressions.

### Texture layout and formats

The API-neutral image descriptor supports linear and FeMe-private tiled
layouts. API-visible copy footprints remain frontend responsibilities; the
runtime converts to or from the internal layout as required.

One central format table describes:

- storage size, block dimensions, component encoding, and planes;
- typed load/store conversion;
- filterability and comparison support;
- render-target, blend, depth/stencil, and multisample support;
- sRGB decode on sampling and encode on attachment stores.

Vulkan and Direct3D format maps target this table. A frontend may expose a
format capability only when every operation required by that capability is
implemented. Format aliases with identical storage still retain view
compatibility rules in the API runtime.

All image address arithmetic uses checked operations before forming a host
pointer. Out-of-range shader accesses return the source API's required robust
value or suppress writes; they never access unrelated process memory.

Status (roadmap R30): `runtime/CPU/FeMeRuntimeCPU.c`'s `femeRTImageFormatElementSize`/
`femeRTUnpackImageTexel` implement this table's "initial" slice --
`R32G32B32A32_FLOAT` (the identity format) and `R8G8B8A8_UNORM`/
`R8G8B8A8_UNORM_SRGB` (packed, with sRGB-to-linear decode on sampling for
the latter, per the bullet list above) -- covering typed load/store
conversion and the sRGB bullet concretely; render-target/blend/depth-
stencil/multisample support and encode-on-attachment-store are graphics-
executor (G3+) concerns this milestone does not reach. Every other
`feme::cpu::ResourceFormat` is a mechanical repeat of the same
format-to-decoder switch, added on demand -- the same "Additional formats
extend one helper implementation rather than every access site" pattern
`FeMeCPUDesign.md`'s "Descriptor formats" already establishes for buffers.
All image address arithmetic is checked before forming a host pointer via
the per-mip `FemeImageSubresourceLayout`'s own `SizeInBytes` bound (see
`femeRTFetchTexel2D`), matching the buffer-access bounds-checking rule
this section's own paragraph above requires.

## Software Graphics Executor

### Normalized pipeline

The executor consumes an immutable `GraphicsPipeline` containing:

- the compiled raster stages selected by the pipeline, including either the
  vertex/tessellation/geometry path or amplification/mesh path, plus fragment;
- a linked `StageInterfaceMap`;
- primitive topology and restart behavior;
- rasterization, viewport, scissor, culling, and provoking-vertex state;
- sample count and sample locations;
- depth/stencil and blend state;
- attachment format classes and shader reflection affecting execution.

Dynamic API state is supplied in a `PreparedDraw`. The frontend validates and
normalizes it before execution. Pipeline cache keys include shader bytes,
stage ABI, all normalized state affecting generated code, LLVM version, target
triple, CPU feature policy, wave size, image-helper ABI, and compiler version.
This is the same identity the Vulkan design requires of its pipeline cache
UUID, so a graphics cache key must never be narrower than the compute one.

Status (roadmap R31, "FeMeGraphics skeleton"): `feme::graphics::
GraphicsPipeline`/`PreparedDraw` (`feme/include/feme/Graphics/{Pipeline,
PreparedDraw}.h`, new `FeMeGraphics` library) implement these as plain
description types -- `GraphicsPipeline` owns the compiled vertex/fragment
`cpu::CompiledStage`s plus primitive topology, raster/depth/blend state and
attachment formats; `PreparedDraw` holds one draw's attachments, viewport/
scissor, vertex buffers, resource heap and draw commands. Deviations from
the sketch above: no `StageInterfaceMap`, sample locations, restart
behavior, or provoking-vertex field exists yet (nothing yet consumes
them), and only the conventional vertex+fragment path is described
(tessellation/geometry/mesh, G5-G6, have their own signature shapes and
are out of scope here). Roadmap R32 ("Basic triangle pipeline") adds the
executor that walks a `GraphicsPipeline`/`PreparedDraw` pair -- see "Draw
flow" below -- and grew `PreparedDraw`'s `VertexBufferBinding` an
`Attributes` list and added `IndexBufferBinding`/`DrawCommand::Indexed`
for indexed draws. `feme-render`
(`feme/tools/feme-render/feme-render.cpp`, see docs/CommandGuide/
feme-render.md) is the testing tool this section's design and "Testing
Tools" in feme/docs/Design.md specify: it parses a scene YAML
(`feme::graphics::parseScene`), builds and clears every attachment,
compiles `pipeline.vertex`/`pipeline.fragment` into a real
`GraphicsPipeline` when a scene has one, and (roadmap R32) executes a
non-empty `draws` list against it, encoding the scene's `vertex-buffers`/
`index-buffer` data into the executor's byte layouts. The heap YAML image
resource class this row also adds (§2.6.1 of feme/docs/Roadmap.md) lives
in `feme-run` itself (`ImageEntry` in feme-run.cpp): a new `images` list
builds `FemeImageDescriptor`s into the ABI's separate image heap,
alongside `resource-heap`/`bindings`, initially covering a single mip level
and (for a non-array dimension) a single array layer. The runner now accepts
2D MS/array dimensions with a positive `sample-count`, checked
sample-interleaved one-mip layouts and native CPU execution tests.
Non-MS dimensions also accept `mip-levels` with checked mip-major layouts,
shrinking spatial extents/3D depth and fixed array/cube layers; canonical
mip/LOD fixtures and native FP32/SINT/UINT 2D/plain-array three-mip
loads execute through normal/reference/AOT-object paths. The latter
retain one/two-mip regressions and check 5x3/2x1/1x1 extents, fixed
layers, exact negative/fractional FP32 and integer bits, signed/omitted
offsets, first/last texels/components, all lower/upper X/Y/layer/mip
bounds, normal waves 4/8, five lanes, guards and repeat 2.
The textual image
fixture (`feme::graphics::ImageFixture`) and scene
(`feme::graphics::Scene`) formats "Textual scene and image fixtures" in
Design.md specifies are implemented in the same `FeMeGraphics` library,
shared by `feme-render` and `unittests/Graphics/` as that section requires;
fixture format coverage matches what `runtime/CPU`'s image helpers already
implement (`R8G8B8A8_*` and the `R32*_FLOAT/UINT/SINT` family) and grows
mechanically, matching FeMeCPUDesign.md's "Descriptor formats" precedent.

### Draw flow

The initial indexed and non-indexed triangle path is:

```text
validate draw and materialize descriptors
  -> assemble vertex invocation keys
  -> fetch/convert attributes
  -> run vertex waves, with optional post-transform cache
  -> assemble primitives
  -> clip in homogeneous coordinates
  -> divide, viewport transform, cull, and set up edges/planes
  -> bin primitives into tiles
  -> generate covered 2x2 quads with helpers
  -> interpolate linked inputs
  -> run fragment waves
  -> perform required late tests and output merge
```

The first implementation may perform all vertex work before tile work. Later
streaming and pipelining are scheduling optimizations that must not change
observable ordering.

Status (roadmap R32, "Basic triangle pipeline"): `feme::graphics::
executeDraws` (`feme/include/feme/Graphics/Executor.h`, new `Executor.cpp`)
implements this flow for one `TriangleList`/`TriangleStrip` draw against one
color attachment, no depth/stencil, no multisampling, and `BlendMode::
Replace` -- every other pipeline/draw combination is a rejected `Error`
rather than a silent approximation. No post-transform cache exists yet
(every (instance, vertex-or-index) pair re-runs the vertex stage, exactly
the deferral the paragraph above permits); primitives are still binned into
fixed-size tiles, each batching its own quads into one `invokeFragments`
call and performing output merge in submission order once that call
returns -- painter's algorithm, since depth testing is roadmap R33's.
Clipping is Sutherland-Hodgman against all 6 homogeneous half-spaces (plus
a `w > 0` guard), fan-triangulating the result; a non-`Float` varying
survives clipping from the first vertex of the rasterized (possibly
clipped) triangle rather than the original mesh's provoking vertex, since
no provoking-vertex convention is modelled yet (see "Normalized pipeline"'s
own deviation note). Vertex/fragment stage elements are 32-bit scalars
only, per component; a matrix/array-typed vertex-output/fragment-input
varying (`RowCount > 1`, roadmap C8) is supported end to end -- linked,
clip-interpolated, and stored/read one row at a time (`StageStorage::
readRaw`/`writeRaw`'s `Row` parameter, `LinkedVarying::RowCount`) -- but a
matrix *vertex attribute* (bound from a vertex buffer, which needs one
`VkVertexInputAttributeDescription` per column at consecutive locations)
remains a mechanical, on-demand addition, same as 16-/64-bit varyings.
(Roadmap H6m deviation note) A SPIR-V `bool` (`OpTypeBool`/LLVM `i1`)
stage-IO scalar -- e.g. a mesh entry's own `gl_CullPrimitiveEXT` -- never
reaches `StageStorage` at its true 1-bit width: `CanonicalizeStage.cpp`
canonicalizes it to an ordinary 32-bit element (`SignatureComponentType::
Bool`, `BitWidth == 32`) at the SPIR-V-to-`feme.stage.*` boundary instead,
mirroring a real GPU driver's own in-memory representation of a
shader-visible `bool`, so this restriction stays genuinely "32-bit
scalars only" rather than gaining a 1-bit exception.
Vertex-output/fragment-input varyings link by `Location`, the same
Vulkan-style convention "Normalized pipeline" notes in place of a
`StageInterfaceMap`. `unittests/Graphics/ExecutorTest.cpp`
and `test/Tools/feme-render/draw-{triangle,vertex-buffer,indexed}.test`
cover this row; see Roadmap.md's own R32 entry for the full status note.

Status (roadmap R33, "Depth, stencil, blending, and multisampling"): depth
(`D16_UNORM`/`D32_FLOAT`)/stencil (`S8_UINT`) testing and writes, full
blend-factor/op combinations, per-channel write masks, logic ops
(`R8G8B8A8_*` only), multiple render targets, 1/2/4/8-sample multisampling
(8 added by roadmap C4b: originally an "N-rooks" 8-sample table in
Executor.cpp, replaced by roadmap L414a with the Vulkan spec's own
"Standard Sample Locations" table -- the 1/4-sample patterns already
matched it exactly, so only the 2/8-sample tables' values changed) with
coverage/resolve, and a deterministic parallel tile
schedule (a `WorkerCount` worker pool over disjoint tiles, wiring up
`feme-render`'s previously-inert `--workers`) are all now implemented,
replacing the "no depth/stencil, no multisampling, `BlendMode::Replace`"
scope the paragraph above still describes for R32's original shape. Output
merge is no longer unconditionally painter's-order: depth/stencil tests --
scheduled early (before the fragment stage runs) or late (after it returns)
from the fragment stage's own `SV_Depth`/`SV_StencilRef`/discard
reflection, per "Early and late tests" below -- now gate whether a
fragment's color reaches an attachment at all. See Roadmap.md's own R33
entry for the full status note and deferred scope.

Status (roadmap C4b, culling): `feme::graphics::CullMode` gained
`FrontAndBack` (`VK_CULL_MODE_FRONT_AND_BACK`), which discards every
primitive regardless of winding -- one more comparison in `executeDraws`'
existing cull test, not new rasterizer machinery, unlike this section's
(now closed, see roadmap C4d/C4e below) topology and dual-source-blend
gaps.

Status (roadmap C4e, dual-source blending): `VK_BLEND_FACTOR_SRC1_*`
reads a fragment stage's second color output -- `SV_Target0`'s `Index=1`
companion -- which needed the one piece of plumbing this section's
original note called out as missing: `SignatureElement` gained an
`Index` field (`feme/include/feme/Core/Signature.h`, bumping the
serialized signature's ABI version to 3), and `CanonicalizeStage.cpp`'s
SPIR-V decoration parser (`parseSPIRVDecorations`) now reflects the
`Index` decoration into it instead of silently dropping it -- the
decoration itself already survived `spirv` -> `llvm` conversion
unmodified (`feme::spirv::attachStageIODecorations`'s own comment already
named `Index` as one of the decorations it threads through), so this was
a narrower gap than "nothing... yet threads through" originally
suggested. `executeDraws` looks up an `Index=1` element at `Location=0`
only when a pipeline's attachment-0 blend state actually uses a
`Src1Color`/`OneMinusSrc1Color`/`Src1Alpha`/`OneMinusSrc1Alpha` factor
(Vulkan requires exactly one color attachment for a pipeline using a
dual-source factor, so no other attachment index is ever consulted), and
rejects pipeline creation if the fragment stage has no such output.
`dualSrcBlend` is now an advertised `VkPhysicalDeviceFeatures` bit
(`PhysicalDeviceInfo.cpp`), honest since `maxFragmentDualSrcAttachments
== 1` was already set and the executor path now backs it. See
`unittests/Graphics/ExecutorTest.cpp`'s
`DualSourceBlendReadsTheSecondFragmentOutput` (a hand-built
`EntrySignature`) and `unittests/Vulkan/DrawTest.cpp`'s
`RendersWithDualSourceBlending` (real SPIR-V, exercising the `Index`
decoration end to end) for coverage. This closes roadmap C4's last open
item.

Status (roadmap C4d, correcting this section's own "materially larger
unit of work" framing for point/line/fan topologies): point, line,
line-strip, and triangle-fan topologies are all now implemented, and that
framing held for exactly one of the four. `TriangleFan` needed no new
rasterizer primitive at all -- it is the same clip/rasterize path as
`TriangleList`/`TriangleStrip`, just a different per-primitive
vertex-index assembly (`emitFanSegment` in `feme/lib/Graphics/
Executor.cpp`: every triangle shares the fan's first fetched vertex as
its pivot, and an indexed fan honors primitive restart the same way an
indexed strip does). Points and lines *do* need a new primitive shape,
but `executeDraws` gets one by expanding each into a two-triangle
screen-space quad and feeding it through the exact same clip (a
whole-primitive near-plane `W`-reject rather than a full
Sutherland-Hodgman clip; see the deviation note below)/rasterize/
fragment-invocation/output-merge path every other primitive already
uses, rather than writing a second rasterizer. `lineWidthRange`/
`pointSizeRange` (`PhysicalDeviceInfo.cpp`) now extend up to `64.0`
(roadmap H7e): `wideLines`/`largePoints` are advertised device features,
and the executor's line quad expansion reads a real, pipeline-set
`LineWidth` (roadmap F5) while the point quad expansion reads a real,
per-vertex `gl_PointSize` when one is written (`RasterVertex::PointSize`,
clamped to `[1.0, RasterState::MaxPointSize]` in `emitPointQuad`) rather
than hardcoding a fixed 0.5-pixel half-extent. The one deviation from a
"real" point/line rasterizer: a point or line gets no Sutherland-Hodgman
near/far/side-
plane clip, only a whole-primitive reject when a vertex's clip-space `W`
is at or below `clipTriangle`'s own `ClipEpsilon` guard (a point/line
that would need side-plane clipping is instead scissor/viewport-bound-
clamped by the existing tile-binning pass, which is sufficient for every
CTS case this milestone's own Vulkan CTS run exercises, but is a
narrower guarantee than a triangle gets). `mapTopology`
(`feme/lib/Vulkan/GraphicsPipeline.cpp`) and `vkCmdSetPrimitiveTopologyEXT`'s
own translation (`toDynamicTopology` in `CommandBuffer.cpp`) both accept
every one of these topologies now; `executeDraws`' primitive-restart
condition also grew to cover `LineStrip`/`TriangleFan` alongside
`TriangleStrip` (Vulkan applies restart to every strip/fan topology, not
only `TriangleStrip`), closing a latent gap the original triangle-only
scope never had reason to notice. Only the two remaining `*WithAdjacency`
list topologies and the two `*StripWithAdjacency` topologies (roadmap
R34, needing a geometry stage) are still rejected by
`executeDraws`/`mapTopology`. See `unittests/Graphics/ExecutorTest.cpp`'s
`RendersATriangleFan`/`HonorsPrimitiveRestartOnIndexedTriangleFan`/
`RendersAPointList`/`RendersAHorizontalLineList`/
`HonorsPrimitiveRestartOnIndexedLineStrip` and
`unittests/Vulkan/GraphicsPipelineTest.cpp`'s
`AcceptsEveryImplementedTopology`.

Status (roadmap C4c, dynamic state -- correcting roadmap C4's own
framing): C4's roadmap row grouped "`mapDynamicState` beyond its six
states" with the topology/dual-source-blend gaps above under one blanket
"needs new rasterizer primitives" verdict. That turned out not to hold for
`VK_EXT_extended_dynamic_state`'s 12 dynamic states: cull mode, front
face, depth test/write/compare-op, and stencil test-enable/op *all*
already had a complete static path before this milestone (`RasterState`,
`DepthState`, `StencilState`), so making each dynamic is the same "read
from the per-draw `DynamicGraphicsState` snapshot instead of the
pipeline's own creation-time value" pattern the pre-existing six dynamic
states (viewport, scissor, blend constants, the three stencil-mask states)
already used -- not a new rasterizer feature. `VIEWPORT_WITH_COUNT`/
`SCISSOR_WITH_COUNT` are the same states as `VIEWPORT`/`SCISSOR` under a
count-taking spelling (this ICD's `maxViewports == 1` means "with count"
carries no more information than the fixed-count commands). `PRIMITIVE_
TOPOLOGY` is dynamic only within the triangle class Vulkan itself requires
a pipeline's static topology to keep fixed, which `mapTopology`'s
triangle-only support already satisfied with no changes to topology
translation at all when this note was first written; roadmap C4d above
extended both `mapTopology` and this dynamic-state translation to every
point/line/triangle-class topology together, so that remains true of
whichever class the pipeline's static topology falls into, not just the
triangle class specifically. `VERTEX_INPUT_BINDING_STRIDE` (set through
`vkCmdBindVertexBuffers2EXT`'s `pStrides`, the one state with no
`vkCmdSet*` counterpart) reuses the vertex-fetch stride the static path
already reads per binding. `DEPTH_BOUNDS_TEST_ENABLE` was, when this note
was first written, accepted but inert: `depthBounds` was then an
unadvertised `VkPhysicalDeviceFeatures` bit, so a conformant caller could
never legally set it `VK_TRUE`, and the depth bounds test itself remained
unimplemented. Roadmap H7d closed both gaps together: `depthBounds` (and
`depthClamp`/`depthBiasClamp` alongside it) now advertises `VK_TRUE`, and
`Executor.cpp`'s `testDepthStencil` implements a real depth bounds test,
so `DEPTH_BOUNDS_TEST_ENABLE`'s own dynamic toggle is genuinely consumed
now, not merely accepted. All 12 are
implemented in `feme/lib/Vulkan/{GraphicsPipeline,CommandBuffer}.{h,cpp}`,
and the extension is advertised (`PhysicalDeviceInfo.cpp`'s
`getSupportedDeviceExtensions`, `EntryPoints.cpp`'s feature-struct
handling, `vk_gen_entrypoints.py`'s `SUPPORTED_EXTENSIONS`). This closes
roadmap C4's "mapDynamicState beyond its six states" item outright; only
the dual-source-blend gap above remains open, exactly as this section
already described before C4c (topology is now closed too, per C4d above).

Status (roadmap F5, line rasterization -- generalizing C4d's own "fixed
1-pixel point size/half-width" note): `feme::graphics::RasterState` gained
`LineRasterizationMode` (`Rectangular`/`Bresenham`/`RectangularSmooth`,
matching `VkLineRasterizationModeKHR`), `LineWidth`, and
`StippledLineEnable`/`StippleFactor`/`StipplePattern`. `executeDraws`'
line-topology quad expansion (`feme/lib/Graphics/Executor.cpp`) still
shares the triangle rasterizer C4d's own note describes, but each mode
now builds a different synthetic quad rather than one fixed 1-pixel-wide
rectangle: `Rectangular` builds it at `LineWidth` pixels wide (the same
shape as before, generalized); `RectangularSmooth` additionally feathers
the quad 1 pixel past its nominal width, carrying each corner's signed
perpendicular distance from the centerline (`ScreenTriangle::
EdgeDistance`) through the same per-pixel barycentric interpolation
`Depth` already uses, turning it into a 0..1 antialiasing coverage that
multiplies into the written alpha; `Bresenham` walks the integer pixel
grid directly with Bresenham's own algorithm rather than building one
quad spanning the whole segment, but -- since roadmap L312 corrected an
earlier, spec-stale assumption here -- it does honor `LineWidth`: a
width-1 line emits a single 1x1 axis-aligned quad per covered pixel,
shaded at the line parameter nearest that pixel's center, while a width
`w > 1` line (per the spec's own "Bresenham Line Segment Rasterization"
rule) offsets that same 1-pixel walk by `-(w-1)/2` pixels in the line's
minor direction and emits a `w`-fragment column (x-major) or row
(y-major) of quads at each walked step, all sharing the one set of
interpolated attributes computed for that step. Every mode also carries
each corner's distance along
the line's length (`ScreenTriangle::ArcLength`, accumulating across a
`LineStrip`'s connected segments per Vulkan's "continuously stippled"
rule, resetting at a `LineList` segment boundary or a strip's own
restart) so a stippled line can reject a covered sample whose position
falls in one of `StipplePattern`'s "off" bits -- tested per sample
alongside the ordinary triangle coverage test, at the same granularity a
real stipple test operates at.

On the Vulkan side, `GraphicsPipeline.cpp`'s `translateRasterState` reads
`VkPipelineRasterizationLineStateCreateInfoKHR` from the rasterization
state's `pNext` chain (absent entirely, a pipeline keeps `RasterState`'s
own `Rectangular`/unstippled default, matching
`VK_LINE_RASTERIZATION_MODE_DEFAULT_KHR`'s documented behavior) and the
static `lineWidth` field. `VK_DYNAMIC_STATE_LINE_WIDTH` (core 1.0,
previously a `vkCmdSetLineWidth` no-op stub) and `VK_DYNAMIC_STATE_LINE_
STIPPLE_KHR` (new, via `vkCmdSetLineStippleKHR`) both flow through
`DynamicGraphicsState`/`buildExecutorPipeline` exactly like every other
dynamic state C4c's own note describes. `rectangularLines`/
`bresenhamLines`/`smoothLines` and their three `stippled*` variants are
advertised `VK_TRUE` (the aggregate `VkPhysicalDeviceVulkan14Features`
struct and the dedicated `VkPhysicalDeviceLineRasterizationFeaturesKHR`
struct), and `lineSubPixelPrecisionBits` is a real `8` (roadmap `L414b` raised it
from `4`; CTS's `std_sample_locations.verify_location.samples_8_
invariable` probe triangle needs sub-1/16-pixel fixed-point resolution
to survive quantization non-degenerate) in both the
aggregate `VkPhysicalDeviceVulkan14Properties` struct and the dedicated
`VkPhysicalDeviceLineRasterizationPropertiesKHR` struct -- the same
conservative floor `subPixelPrecisionBits`/`subTexelPrecisionBits`
(`PhysicalDeviceInfo.cpp`) already use, honest since this software
rasterizer's line positions are full `float` screen-space coordinates
with no separate fixed-point snapping grid of their own to report a
tighter bound for.

One deliberate scope boundary at the time, since closed: `wideLines`/
`largePoints`/`lineWidthRange`/`pointSizeRange` stayed at their
degenerate fixed values here -- claiming those was roadmap H7's row, not
this one's, even though the line rasterizer above already genuinely
honored whatever `LineWidth` it was given (a conformant caller just could
not legally request anything other than `1.0` yet). Roadmap H7e has
since claimed both (see "Builtins and system values"'s own "Status
(roadmap H7e)" note, and the primitive-topology paragraph above, both in
this file). See `unittests/Graphics/ExecutorTest.cpp`'s
`RendersAWideRectangularLine`/`RendersABresenhamDiagonalLine`/
`RendersAWideBresenhamHorizontalLine`/`RendersAStippledLine`/
`RectangularSmoothLineAntialiasesItsEdge` (direct
`RasterState` coverage) and `unittests/Vulkan/GraphicsPipelineTest.cpp`'s
`TranslatesLineRasterizationState`/
`DynamicLineWidthAndStippleOverrideStaticState` plus
`unittests/Vulkan/DrawTest.cpp`'s `DynamicLineWidthWidensTheLine` (real
SPIR-V pipeline, end to end) for coverage.

Status (roadmap H7c, `fillModeNonSolid` -- reusing the line rasterizer
above rather than inventing a second one): `RasterState` gained a
`PolygonMode` field (`Fill`/`Line`/`Point`, matching `VkPolygonMode`),
translated by `GraphicsPipeline.cpp`'s `translateRasterState` from
`VkPipelineRasterizationStateCreateInfo::polygonMode` (previously
rejected outright unless `VK_POLYGON_MODE_FILL`). `executeDraws`'
solid-triangle assembly loop (`feme/lib/Graphics/Executor.cpp`) now
branches on it, after the existing cull-mode rejection (`VkCullModeFlags`
only ever applies to "a polygon" per the spec, so the *original*
triangle is culled by its own real winding before any decomposition) and
before the CW/CCW winding-fix swap: a `Line`-mode triangle decomposes
into its own 3 edges, each fed through the same `LineWidth`/`LineMode`/
stipple-aware quad expansion above (per `VK_KHR_line_rasterization`'s own
spec text, which extends those fields to "any line segment ... drawn ...
when polygonMode is VK_POLYGON_MODE_LINE"), each edge starting stipple
continuity at arc length 0 (a triangle's own 3 edges have no
Vulkan-defined "connected strip" concept, unlike a real line strip's
segments -- a deliberate scope choice, not a spec requirement, since the
spec does not define stipple continuity across a filled triangle's own
edges); a `Point`-mode triangle emits its own 3 vertices through the
existing fixed-size point quad expansion instead. `PhysicalDeviceInfo.cpp`
now advertises `fillModeNonSolid = VK_TRUE`. See
`unittests/Graphics/ExecutorTest.cpp`'s
`PolygonModeLineRastersOnlyTheTrianglesThreeEdges`/
`PolygonModePointRastersOnlyTheTrianglesThreeVertices` and
`unittests/Vulkan/GraphicsPipelineTest.cpp`'s
`TranslatesNonFillPolygonModes` for coverage.

The conventional tessellation path inserts patch control, fixed tessellation,
domain evaluation, and optional geometry execution between vertex shading and
primitive assembly. The mesh path replaces input assembly and conventional
pre-raster stages with amplification dispatch and meshlet production; emitted
meshlets join the same clipping, rasterization, and fragment path. This shared
primitive-stream boundary is the reason neither path needs a second
rasterizer.

Status (roadmap L79): "fetch/convert attributes" above caps each decoded
vertex-attribute component by the *bound attribute format's own* real
channel count, not only by the shader's declared component count and the
remaining buffer bytes. `Executor.cpp`'s `attributeFetchLayout` reports a
`ChannelCount` per `cpu::ResourceFormat` (e.g. 2 for `R32G32_FLOAT`, 4 for
`R32G32B32A32_FLOAT`), and the fetch loop computes `FormatComponents =
min(Elt.ComponentCount, ChannelCount)` before the pre-existing
buffer-bounds cap -- so a shader declaring a wider input (e.g. `float4`)
than its bound attribute supplies (e.g. `Float32x2`) no longer reads past
the attribute's own real data into the next vertex's bytes. Any
shader-declared component beyond the format's own channel count defaults
per the standard HLSL/Vulkan convention: 0 for a missing X/Y/Z, 1 for a
missing W (as a float or integer bit pattern, matching the element's own
`SignatureComponentType`). This is distinct from, and layered underneath,
the pre-existing buffer-bounds robustness zero-fill (roadmap F10): that
one remains all-zero and applies only when the *actual bound buffer*
runs out of bytes mid-fetch, a genuinely dynamic condition, whereas this
fix's defaulting applies whenever the *format itself* structurally lacks
a channel, a static, pipeline-creation-time-known property. See
`unittests/Graphics/ExecutorTest.cpp`'s
`VertexAttributeDefaultsComponentsBeyondFormatChannelCount`/
`VertexAttributeDefaultsOnlyMissingAlphaComponent` for coverage.

### Acceleration structures and ray execution

The ray-tracing library defines a canonical CPU acceleration structure with
checked headers, nodes, instances, geometry records, and references to vertex,
index, transform, and procedural data. Frontends implement their API's build,
update, compaction, serialization, device-address, and synchronization rules,
then call shared builders or import a validated canonical structure. An API
object or arbitrary device address is never treated as a canonical node
pointer without validation.

The correctness implementation uses a BVH with deterministic build and
traversal modes. Triangle intersection follows the source API's watertightness,
culling, transform, and precision requirements; procedural leaves invoke the
intersection stage, whose reported candidates may invoke any-hit before the
closest committed hit is selected. Instance traversal maintains a bounded
transform/instance stack and exposes the required world/object ray system
values.

A normalized `RayPipeline` contains compiled ray stages, hit-group mappings,
shader-record layouts, recursion and frame limits, and resource reflection.
A `PreparedTrace` snapshots descriptor heaps, root/push data, shader tables,
acceleration structures, dimensions, and dynamic state. Shader-table records
are validated and translated to FeMe record IDs and local argument bytes before
worker execution.

Ray generation invocations may run in parallel. Within one invocation, an
executor-owned work queue advances traversal and continuation actions. A
wavefront scheduler may later regroup compatible continuation points into SIMD
packets, but scalar scheduling is the reference semantics. Observable shader
side effects follow API memory and invocation-order rules; deterministic mode
does not serialize races into defined behavior.

Status (RT-D1): the API-neutral engine half exists as `FeMeRayTracing`
(`feme/include/feme/RayTracing`, `feme/lib/RayTracing`). No Vulkan or D3D12
frontend uses it yet.

- **Blob format.** `AccelerationStructure.h` documents the canonical
  structure. It is a position-independent, versioned blob with:
  - a 128-byte header (magic `FMAS`, version, kind, primitive type, build
    flags, counts, offsets, root bounds, depth, used size, and an FNV-1a
    header check);
  - 16-byte geometry records;
  - 32-byte index-based BVH nodes (children are always deeper in the array,
    and depth is at most 64);
  - for a BLAS, 48-byte primitive records holding post-transform float32
    triangle vertices, which are also the position-fetch values, or AABBs,
    plus the geometry index, primitive index and flags;
  - for a TLAS, 160-byte instance records holding the 3x4 transform and its
    inverse, the 24-bit ID, 8-bit mask, 24-bit SBT offset, instance flags,
    the BLAS address and the input index.
- **Validation.** Header validation is O(1) and runs on every traversal
  entry; every record access is also bounds checked. Full validation is
  O(n) and runs on update sources, copies and deserialization; it checks the
  tree shape, shared children, depth, exact record coverage, the instance
  index permutation, and flags/padding.
- **Builder** (`BuildInput.h`, `Builder.h`):
  - decodes all 13 vertex formats either API allows, with none/u16/u32
    indices, optional geometry transforms, AABB inputs, and array or
    array-of-pointers instance descriptors;
  - skips inactive (NaN) primitives and treats out-of-span reads as inactive
    primitives rather than errors;
  - uses a deterministic binned SAH;
  - returns prebuild sizes that are a conservative upper bound the build
    never exceeds;
  - refits in place, keeping the topology;
  - supports clone, compaction (a checked copy of the used size), and
    serialize/deserialize of the payload plus the BLAS pointer table.
    Frontends write their own D3D or Vulkan serialization headers.
  - A 1M-triangle build takes under a second, single-threaded.
- **Traversal** (`Traversal.h`):
  - `RayQuery` is a re-entrant `proceed`/commit/abort state machine for
    D3D `RayQuery` and `SPV_KHR_ray_query`;
  - `traceRay` drives any-hit and intersection callbacks for pipelines,
    including `ReportHit`, any-hit only for non-opaque candidates, and
    accept-and-end;
  - the triangle test is a watertight Woop-style sheared test with a
    top-left edge-ownership tie rule, so shared edges and vertices are hit
    exactly once;
  - supports every ray flag, instance and geometry flag of both APIs, and
    the cull mask;
  - exposes every committed and candidate query value;
  - BLAS lookups go through a frontend `AddressResolver`. An unresolvable,
    invalid or zero BLAS address leaves the instance inactive.
- **Tests.** `FeMeRayTracingTests` (40 tests) and `feme-rt-blob-fuzzer`
  cover the work. The tests include:
  - vertex-format decoding;
  - a randomized check that the prebuild bound is never exceeded;
  - watertightness grids;
  - flag/mask matrices;
  - two-level transforms;
  - procedural and any-hit paths;
  - refit-versus-rebuild comparisons;
  - copy/serialization round trips;
  - 35 named blob corruptions plus random corruption;
  - brute-force reference comparisons.
- **Not done.** The engine uses host heap memory instead of the API scratch
  buffer. Visualization/tool decodes and the API-level features (Vulkan
  J4-J8, D3D DXR) are not implemented.
- **Shader side (RT-D2).** One API-neutral contract covers every
  ray-tracing operation: the canonical `feme.ray.*` calls in
  `feme/include/feme/Transforms/CPU/RayCalls.h`.
  - `feme::cpu::RayLoweringPass` lowers inline queries in compute and ray
    stages to per-lane state and per-lane calls through the
    `FemeRayContext` table. `FemeDispatchArgs::RayContext` supplies the
    table.
  - The pass wraps the six ray stages as width-1
    `feme_cpu_entry_<name>(FemeRayStageArgs *)` functions.
  - FeMeCPUDesign.md's "Ray tracing" covers the calls, the ABI and the
    DXIL and SPIR-V mapping tables.
- **Ray executor.** `feme/include/feme/RayTracing/Executor.h` provides the
  API-neutral pieces both frontends use:
  - `RayQueryContext`, a query-only `FemeRayContext` over an
    `AddressResolver`;
  - `RayPipeline`, the compiled `RayShaderGroup`s plus `RayPipelineLimits`;
  - `PreparedTrace`, the four shader-table regions with strides, the record
    data offset, a `ShaderRecordResolver`, the address resolver, the
    resources and the launch size;
  - `dispatchRays`, which runs raygen across the worker pool.

  It enforces the recursion depth, the callable depth and the stack budget,
  and it rejects out-of-range records.
- **Shader-side tests.** `RayTracingStageTest.cpp` (13 tests) covers inline
  queries at W=4/8/16 with divergent rays, and a full ray pipeline:
  - closest-hit and miss;
  - any-hit ignore and accept-and-end;
  - intersection;
  - callables;
  - recursion;
  - SBT record data and system values;
  - limit errors.
- **Not done (RT-D2).** DXIL and SPIR-V raising into the contract, and the
  D3D and Vulkan API objects (pipelines, shader tables, dispatch).

#### Opacity micromaps

Status (DX-C): the engine implements DXR 1.2 opacity micromaps (OMMs), using
the same data model as `VK_EXT_opacity_micromap`. Only the D3D12 frontend
uses them so far.

- **OMM array blob.** `OpacityMicromap.h` defines it. It is a versioned,
  position-independent blob:
  - a 64-byte header (magic `FMOM`, version, count, used size, section
    offsets and an FNV-1a header check);
  - 8-byte descriptor records (byte offset, subdivision level, format);
  - the packed OC1 2-state or 4-state bits in bird-curve order.

  A build stores the invalid format 0 for any unusable input descriptor:
  unreadable, an unknown format or level, bits outside the input buffer, or
  more than the histogram budget. A triangle that references such an entry
  keeps its geometry opacity. The API leaves these inputs undefined, so this
  is a FeMe choice. All sizes use checked arithmetic. Prebuild, build, clone,
  compaction and pointer-free serialization are supported.
- **OMM-linked BLAS (blob version 2).** A triangle geometry may link an OMM
  array. The BLAS then gains an OMM section holding:
  - the array address of each geometry;
  - one resolved OMM index per primitive record, from 8-, 16- or 32-bit
    index buffers plus `BaseLocation`, or a special index (fully
    transparent, opaque, unknown-transparent or unknown-opaque).

  Builds, refits and serialization carry this section. Serialization records
  OMM-array pointers next to BLAS pointers, so a frontend can write the
  matching D3D `HEADER_0110` blocks.
- **Traversal.** OMMs are evaluated only behind an explicit allow switch:
  the D3D pipeline flag, or the ray-query flag `ALLOW_OPACITY_MICROMAPS`.
  When they apply (an OMM geometry in an instance without `DISABLE_OMMS`):
  - the geometry `OPAQUE` flag is ignored;
  - the state at the hit barycentrics decides the opacity;
  - with the ray or instance `FORCE_OMM_2_STATE` flag, only the state's low
    bit is used;
  - transparent produces no candidate, opaque is opaque, and unknown is
    non-opaque;
  - the force-opacity flags and opacity culls then apply in spec order.

  Stock WARP applies the OMM test after its opacity culls. The observable
  difference is limited to the cull flags combined with OMMs.
  `Traversal.h` documents the exact rules.
- **Tests.** `OpacityMicromapTest.cpp` covers:
  - builds;
  - validation corruptions;
  - every state and special index;
  - 2-state and 4-state reduction;
  - instance and ray flags;
  - the allow switch;
  - refit and serialization round trips.

  The fuzzer `feme-rt-blob-fuzzer` has OMM-array and OMM-linked build modes.

### Tiling and scheduling

Tiles are fixed-size implementation units chosen by benchmark after the
correctness prototype. Each tile task owns disjoint attachment regions unless
the draw uses an explicitly ordered feature. This allows parallel tiles
without locks in the common case.

Draws on one queue remain ordered. Within a draw, vertex batches and tiles may
run concurrently only when resource side effects and API ordering permit it.
The conservative implementation completes vertex work, joins, then processes
tiles. Barriers and draws with unordered shader writes use the same coarse join
model proposed by the Vulkan and Direct3D designs.

Rasterizer-ordered views, fragment shader interlocks, and ordered blending are
scheduler constraints. The existing `FEME_DESCRIPTOR_ROV` bit may participate
in reflection, but setting it does not by itself implement ordering.

Status (roadmap R33): `feme::graphics::executeDraws` takes a `WorkerCount`
parameter; vertex work for a draw command completes and joins before any
tile runs (unchanged from R32), and tiles then run on a small thread pool
pulling the next unprocessed flat tile index from a shared atomic cursor,
exactly the "parallel tiles without locks in the common case" this section
describes. Rasterizer-ordered views/interlocks/ordered blending remain
unimplemented scheduler constraints, as this section already anticipates.

### Rasterization correctness

The rasterizer needs focused tests for:

- homogeneous clipping and guard-band boundaries;
- viewport transform, depth range, origin, and winding conventions;
- top-left fill, zero-area primitives, culling, and provoking vertex;
- perspective, no-perspective, flat, centroid, and sample interpolation;
- fixed and programmable sample locations and coverage;
- helper quads at primitive, scissor, and framebuffer edges;
- early/late depth and stencil interactions with discard and shader depth;
- multisample coverage and resolve;
- blend factors, dual-source blending, logic operations, write masks, sRGB,
  integer targets, NaNs, infinities, and signed zero.

API differences are explicit normalized state or frontend choices. They must
not be hidden in conditionals on an API tag inside the rasterizer.

Status (roadmap L24): `projectVertex`'s viewport transform (`Executor.cpp`)
maps NDC to window coordinates with the Vulkan spec's own affine formula on
both axes (`Viewport.{X,Y} + (Ndc*0.5+0.5)*Viewport.{Width,Height}`, no
extra "1 - Ndc" flip) -- a previous version of the Y formula had one,
erroneously matching D3D's opposite-signed NDC convention instead, visible
as a top/bottom row swap for any content asymmetric enough to notice.
`CanonicalizeStage.cpp` no longer negates a SPIR-V shader's `SV_POSITION`/
`gl_Position`-store Y component either: a former `negateSystemValuePositionY`
pass used to compensate for that same erroneous flip one level upstream, but
only for single-element position stores (e.g. a domain shader's
`o.position = lerp(...)`), not whole-`gl_PerVertex`-block stores (e.g. a
plain vertex shader's `return o;`) -- an inherent inconsistency, now moot
since nothing needs compensating once `projectVertex`'s own formula is
correct. Front-facing classification (`IsCCW = SArea > 0.0f`, the directed-
edge sign on window coordinates) needed no change: it already matches the
Vulkan spec's own front-facing formula ("Basic Polygon Rasterization")
exactly, confirmed via a real `dEQP-VK.rasterization.culling.*` CTS re-run
(42/43 Pass, unchanged by this fix, the sole failure a pre-existing,
unrelated `gl_PrimitiveID` gap) as well as this project's own
`GraphicsSystemValues.test` (`SV_IsFrontFace`, a negative-`Height` viewport)
and `gs_selective_output.test`/`QuadDomainTessellation.test` (positive-
`Height` viewports) -- all three, plus every one of L24's other named
`feme-vk` cases, pass together for the first time with this fix.

### Early and late tests

`StageArtifactInfo` identifies whether the fragment stage discards, writes
depth or coverage, uses storage side effects, or requires ordering. The
frontend combines that reflection with pipeline state to choose a legal test
schedule.

An early depth pass may reject side-effect invocations before fragment
execution only when the source API permits it. Helper lanes may still be
required for neighboring surviving fragments. When tests must be late, the
fragment stage returns masks and outputs to output merge, which performs depth,
stencil, blend, and attachment writes in specification order.

Status (roadmap R33): `feme::graphics::executeDraws` chooses early vs. late
scheduling from `SignatureSystemValue::Depth`/`StencilRef` fragment outputs
and `FEME_CPU_ARTIFACT_USES_DISCARD`/`_DEMOTE` (`cpu::StageArtifactInfo::
Flags`) -- exactly the reflection this section already specified, already
populated by the compute track's existing discard/demote lowering and the
graphics signature model, so no new reflection pass was needed. An early
test runs per sample (per the rasterizer's own fixed sample positions)
during quad generation, narrowing `FemeFragmentInvocation::Coverage`'s
per-lane bitmask before the fragment stage runs; a late test runs per
sample after the fragment stage returns, honoring a shader-written
`SV_Depth`/`SV_StencilRef` and gating output merge's color write exactly as
this section specifies.

Status (roadmap L329): the early/late choice also forces the late path
whenever the fragment stage has its own independent memory side effects
(`FEME_CPU_ARTIFACT_USES_MEMORY_SIDE_EFFECTS`, a storage-buffer/image write or
atomic reachable from a non-`alloca` pointer) -- the Vulkan "Early Fragment
Tests" rule only permits skipping shader invocation for a test-rejected
fragment when doing so cannot change any API-guaranteed observable effect,
which excludes such writes.

Status (roadmap L330): the early/late choice additionally forces the late
path whenever the fragment stage reads one of the draw's own depth/stencil
attachments back as a subpass input attachment
(`HasSelfReferencingDepthStencilInput`, detected by comparing the subpass
input heap's backing pointers against the draw's depth/stencil attachment
pointers -- always safe because attachment views are never byte copies, only
direct views into the backing image). This is required by
`VK_EXT_rasterization_order_attachment_access`'s ordering guarantee: a
fragment's own `subpassLoad` of its own subpass's depth/stencil attachment
must observe only strictly-earlier-ordered fragments' writes, never its own
fragment's write, which an early test (applied before the fragment stage
runs) would otherwise violate.

## Determinism and Reference Execution

The graphics library should provide a deterministic mode that fixes:

- vertex-cache policy or disables the cache;
- tile size, bin order, tile traversal, and worker count;
- wave size and quad packing;
- reduction and blend operation order where the API leaves an implementation
  choice;
- floating-point contraction and reassociation policy;
- initialization of padding, helper inputs, and temporary storage;
- tessellation coordinate order, geometry/mesh emission order, BVH build
  choices, traversal tie breaking, and ray continuation queue order.

Deterministic mode cannot define shader races or API-undefined results. Its
purpose is reproducible tests for behavior the specification defines.

The reference path extends `feme-run --reference` with scalar vertex execution
and one-quad-at-a-time fragment execution. Derivatives require four live scalar
records evaluated in lockstep; a truly single-invocation fragment interpreter
cannot be the reference for them. Reference output merge uses direct scalar
format operations and no tiled fast paths. Tessellation and mesh reference
execution runs one patch or workgroup at a time. Ray reference execution uses
scalar traversal and explicit continuation frames with a deterministic queue.

## Error Handling and Security

Graphics adds untrusted signature metadata, image dimensions and layouts,
vertex/index data, pipeline state, draw counts, mesh output declarations,
acceleration-structure inputs, shader records, recursion depths, and payload
sizes. Implementations must:

- use checked arithmetic for every signature table, vertex fetch, primitive
  count, image footprint, mip offset, tile allocation, and draw product;
- cap shader outputs, varyings, attachments, view dimensions, mip levels,
  samples, viewports, scissors, and generated geometry to reported limits;
- cap tessellation expansion, amplification fanout, meshlet storage, BVH depth,
  ray recursion, continuation bytes, and pending executor actions;
- validate every stage operation before native code generation;
- bounds-check vertex, index, descriptor, image, and attachment access;
- suppress helper-lane side effects even after divergent control flow;
- avoid process symbol lookup from generated code;
- make JIT and helper failures explicit queue/device errors rather than
  continuing with a partial pipeline;
- fuzz signature import, interface linking, stage canonicalization, image
  layout, sampler state, clipping, raster setup, tessellation factors, mesh
  counts, acceleration-structure builds, shader tables, and continuation
  transitions.

A malformed shader or pipeline may fail compilation. It must not produce an
entry point whose argument interpretation disagrees with its reflection.

## Threading and Lifetime Rules

- Each concurrent stage compilation owns an independent `feme::Context`.
- A `CompiledStage` owns all code and context state required by invocation.
- Compiled stages and normalized pipelines are immutable after creation.
- Prepared draws own descriptor snapshots, root data, stage storage, image
  views, and dynamic state until all tile tasks finish.
- Prepared traces own translated shader records, acceleration structures,
  continuation frames, and resource snapshots until every ray action finishes.
- Worker tasks hold strong references to pipeline and attachment storage.
- Tile tasks do not call API frontend code while executor locks are held.
- Pipeline cache entries contain validated descriptions or exact-identity
  native code; untrusted native cache bytes are not loaded initially.
- Destruction joins or cancels all work before releasing JIT code or mapped
  resources.
- Amplification, mesh, and ray queues have explicit count and byte budgets;
  workers never wait while holding a queue lock needed by a child action.

## Implementation Milestones

### Sequencing against the API runtime designs

This document's milestones are prerequisites for milestones in
[FeMeVulkanDesign.md](FeMeVulkanDesign.md) and
[FeMeWARPDesign.md](FeMeWARPDesign.md), not a parallel track. The dependency
graph is:

| Graphics milestone | Unblocks in Vulkan | Unblocks in Direct3D |
|---|---|---|
| G0 core reflection | — | — |
| G1 stage-aware compilation | shared `CompiledStage` for V1 | shared `CompiledStage` for W1 |
| G2 images, samplers, formats | V5 images and sampling | W3 textures and sampling |
| G3 basic triangle pipeline | V6 graphics queue and pipelines | W4 basic graphics |
| G4 depth, stencil, blend, MSAA | V6 | W4 completion |
| G5 tessellation and geometry | V7 | W5 graphics completeness |
| G6 amplification and mesh | V8 | W6 mesh-shader evaluation |
| G7–G8 ray query and pipelines | V8 | W6 ray-tracing evaluation |

Two consequences follow, and both are load-bearing for planning:

- **G1 is not optional for compute.** `CompiledStage` is the compute
  `CompiledKernel` that Vulkan V1 and Direct3D W1 already require. Landing it
  as a stage-parameterized type from the start avoids compiling the compute
  runtime against a name that G1 would then replace.
- **The Vulkan design's compute-only device stops at V5 (images and
  sampling).** Its V6–V8 milestones — the graphics queue family,
  `VkRenderPass`/dynamic rendering, graphics pipeline state, mesh and
  ray-tracing exposure, and the WSI decision — are owned by that document and
  are written there, in its "Graphics, Presentation, and Window-System
  Integration" section. This design supplies only their FeMe-side content.
  The Direct3D design already schedules W4–W6, so it needs no new milestones,
  only the dependency on G2–G8 recorded above.

Neither runtime may advertise a graphics-capable queue, a
`VK_QUEUE_GRAPHICS_BIT` queue family, or a Direct3D feature level implying
raster support until the corresponding G milestone's completion test passes
for every format and state combination it reports. Truthful capability
reporting is a stated requirement of both runtime designs, and partial
graphics support is more damaging than none.

### G0: Core reflection and canonical graphics IR

- Add `feme::ShaderStage`, signature structures, serialization, and verifier.
- Preserve DXIL vertex/fragment signatures during metadata raising.
- Convert SPIR-V graphics interface variables and decorations.
- Canonicalize source input/output operations into `feme.stage.*` calls.
- Round-trip equivalent vertex and fragment interfaces from DXIL and SPIR-V
  into matching core reflection.

Completion test: import one vertex and one fragment shader from each source
format, print canonical signatures and operations, and match the same logical
interface with `FileCheck`.

### G1: Stage-aware CPU compilation

- Generalize entry selection and `runPipeline` with `StageCompileOptions`.
- Introduce `CompiledStage` ownership and `StageArtifactInfo`.
- Add vertex and fragment wrappers with in-memory synthetic stage layouts.
- Extend linearization and side-effect lowering to live/side-effect masks.
- Lower derivatives and quad reads for wave sizes 4 and 8.

Completion test: execute a vertex shader over synthetic attributes and a
fragment shader over synthetic quads, checking outputs, discard, helper-lane
write suppression, and derivatives without a rasterizer.

This is the discriminating milestone for the design's central claim. If either
shader cannot pass through the existing uniformity, linearization, SIMDization,
and wave-lowering phases with localized extensions, revise the shared
middle-end boundary before building fixed function.

### G2: Images, samplers, and format core

- Define the image and sampler descriptors, and fold `FemeShaderResources`
  into `FemeDispatchArgs` so compute and graphics share one resource block.
- Canonicalize the first load/store/sample/query operations from DXIL and
  SPIR-V.
- Implement robust 1D/2D image addressing, mip layout, point and linear
  filtering, explicit/implicit LOD, addressing modes, and comparison sampling.
- Implement the initial color format table and sRGB conversions.
- Add scalar reference helpers and active-lane SIMD lowering.

Completion test: run matched DXIL/SPIR-V fragment shaders over textual image
fixtures and compare sampling at texel centers, edges, mip boundaries,
out-of-range coordinates, and helper lanes.

### G3: Basic triangle pipeline

- Implement normalized pipeline and prepared-draw descriptions.
- Add vertex/index fetch, triangle assembly, clipping, viewport transform,
  culling, tile binning, top-left coverage, and interpolation.
- Run vertex and fragment stages through the graphics executor.
- Support one color attachment, one viewport/scissor, no multisampling, and
  replacement color stores.

Completion test: render off-screen triangles with analytic expected coverage
and interpolants, then compare supported cases against Mesa's lavapipe and
Microsoft's WARP without requiring presentation.

Status: roadmap R31 ("FeMeGraphics skeleton") and R32 ("Basic triangle
pipeline") implement every bullet above -- see "Normalized pipeline" and
"Draw flow" earlier in this document, and their own Roadmap.md entries, for
the full status notes and deferred scope (no post-transform vertex cache,
32-bit-scalar-only stage elements, `Location`-based varying linkage in
place of a `StageInterfaceMap`). The lavapipe/WARP differential half of the
completion test above is not yet automated; today's coverage is
`unittests/Graphics/ExecutorTest.cpp`'s analytic-coverage/interpolation
checks and `test/Tools/feme-render/draw-*.test`.

### G4: Depth, stencil, blending, and multisampling

- Add depth/stencil attachments and legal early/late scheduling.
- Add blend/write-mask/logic-op coverage and multiple render targets.
- Add multisample coverage, sample interpolation/shading, and resolves.
- Expand formats and texture operations required by the first advertised API
  graphics profile.
- Add deterministic and parallel tiled schedules.
- Begin capability-scoped raster conformance runs in both API runtimes.

Completion test: pass focused raster and output-merge suites plus the Vulkan
and Direct3D frontend tests for every advertised format/state combination.

Status: roadmap R33 ("Depth, stencil, blending, and multisampling")
implements every bullet above except the API-runtime conformance-run bullet,
which has no runtime to run against yet (V1/W1 land the Vulkan/Direct3D
object models first) -- see "Software Graphics Executor" and "Early and
late tests" earlier in this document, and Roadmap.md's own R33 entry, for
the full status note and deferred scope (per-sample shading/interpolation,
depth/stencil resolve, and 8+ sample counts are each a mechanical,
on-demand addition to the same shape; combined `D24_UNORM_S8_UINT` support
was added by roadmap C1 -- `packDepthClear`/`packStencilClear` and the
executor's `readDepth`/`writeDepth`/`readStencil`/`writeStencil` are
read-modify-writes of their own half of the shared word, so testing/
writing one never corrupts the other; `D32_FLOAT_S8X24_UINT` remains a
mechanical, on-demand addition to the same shape). Today's coverage is
`unittests/Graphics/ExecutorTest.cpp`'s depth/stencil/blend/write-mask/
logic-op/MRT/multisample/determinism checks,
`unittests/Graphics/ImageFixtureTest.cpp`'s depth/stencil pack/unpack
checks (including the combined format), and
`test/Tools/feme-render/draw-depth.test`.

### G5: Tessellation and geometry

Prerequisite: the compute barrier restrictions listed under [Prerequisites
from the compute CPU target](#prerequisites-from-the-compute-cpu-target) must
be lifted first. A tessellation-control stage that cannot synchronize inside
control flow cannot express the source model.

- Add geometry, hull, and domain stage signatures and wrappers.
- Implement patch storage, control-stage barriers, normalized tessellator
  state, domain-coordinate generation, and domain/evaluation execution.
- Implement bounded geometry streams, stream output, adjacency, and layered
  rendering.
- Add ordered fragment features only with explicit scheduler enforcement.

Completion test: render isolines, triangles, and quads across partitioning,
winding, point-mode, patch-size, adjacency, and multi-stream cases, comparing
generated coordinates and primitives with analytic references before image
comparison.

Status: roadmap R34 implements this milestone's reusable, host-side core,
each piece unit tested standalone against the completion test's own
"analytic references" language, but stops short of compiling a real hull/
domain/geometry entry point and wiring it into `executeDraws` -- so no
image-comparison test exists yet, and the milestone is not complete. Done:
the signature/stage-op model (`SignatureSystemValue::TessFactorEdge/
TessFactorInside/DomainLocation/OutputControlPointID`,
`StageOpKind::StreamEmit/StreamCut` -- patch input/output access reuses the
existing `InputLoad`/`OutputStore` ops rather than a new family);
`feme::graphics::tessellate` (Tessellator.h), the fixed-function tessellator
generating domain coordinates/connectivity for isoline/triangle/quad domains
across every partitioning/output-primitive combination, including
crack-free non-uniform per-edge tessellation for the triangle/quad
domains: each edge's own factor places that edge's own boundary vertices
(so two adjacent patches agreeing on a shared edge's factor produce
identical vertices along it, regardless of their other edges' or their
interior's factors), bridged to a uniformly-subdivided interior core --
strictly inset from the boundary, hence never itself a cross-patch
cracking concern -- via a concentric-ring triangulation that walks
corresponding boundary/core edges by proportional arc length
(`bridgeRingsByEdge` in Tessellator.cpp); `feme::graphics::PatchRecord`
(Patch.h), bounded
per-patch control-point/patch-constant/tess-factor storage (control-stage
barriers need no new code: `feme::cpu`'s groupshared/barrier lowering is
already stage-agnostic); the four adjacency `PrimitiveTopology` variants
plus list- and strip-topology adjacency splitting (Pipeline.h's
`splitListPrimitiveAdjacency`/`splitStripPrimitiveAdjacency`, the latter
added after R34's initial landing to close its own "documented follow-up");
`feme::graphics::GeometryStreamBuilder`
(GeometryStream.h), bounded per-invocation multi-stream emit/cut storage
retaining strip boundaries and emission order for both rasterization and
stream-output capture to share, plus `mergeGeometryStreamsInLaneOrder`
(added after R34's initial landing to close its own "documented
follow-up"): SIMD-lane stream-range reservation via a checked prefix sum,
merging one per-lane builder into a combined one in deterministic lane
order, rejecting a lane's whole reservation (and every later lane's, for
that stream) rather than overflowing the combined builder's declared
capacity, and forcing a strip boundary at every lane edge even when a
lane's own trailing strip was left open; and `feme::graphics::
resolveRenderTargetArrayLayer`/`AttachmentView::ArrayLayers`
(LayeredRendering.h/PreparedDraw.h), layer selection that discards (rather
than clamps) an out-of-range index; and, added after R34's initial landing to
begin closing its largest deferred item, `feme::cpu::HullWrapperPass`
(HullWrapper.h/.cpp) plus `FemePatchArgs`/`PreparedPatchBatch`/
`CompiledStage::invokePatch`: the control-point phase of a real hull entry
point compiled through the CPU lowering pipeline into an invokable batch, for
the common per-control-point-independent shape (each control point reads
only its own input control point's attributes, addressed by
`StageLayoutSystemValue::OutputControlPointID`). This phase alone needs none
of `EntryWrapperPass`'s barrier-region-splitting machinery: the
patch-constant function is a separate compiled entry receiving the
*completed* `OutputPatch` this phase produces, so the phase boundary itself
-- a plain sequential call from `CompiledStage::invokePatch` -- is the only
synchronization a hull shader whose control points are otherwise independent
needs. Two shapes remain diagnosed rather than silently mishandled: a control
point indexing a sibling control point's input (this milestone's wrapper
always addresses stage storage using the invoking lane's own flat invocation
index, exactly like `VertexWrapperPass`'s single-vertex-per-invocation
model), and a group-sync barrier within the phase (needed only by a control
point that must read a sibling's *output*, which requires generalizing
`EntryWrapperPass`'s barrier-splitting machinery to this batch ABI -- not yet
done). The patch-constant phase (`PatchConstantWrapperPass`, including its
`InputPatch` parameter) and the domain stage (`DomainWrapperPass` plus
`FemeDomainArgs`/`CompiledStage::invokeDomain`, see "Patch and geometry
wrappers" above) have since landed in follow-up sessions. And, added in a
further follow-up session to close that deferred list's last remaining
"wrapper" item, `feme::cpu::GeometryWrapperPass` (new GeometryWrapper.h/.cpp)
plus `FemeGeometryInvocation`/`FemeGeometryArgs`/`GeometryResources`/
`PreparedGeometryBatch`/`CompiledStage::invokeGeometry`: one invocation per
assembled input primitive, batched over `FemeGeometryArgs::PrimitiveCount`
the way `VertexWrapperPass` batches vertices, reading a structure-of-arrays
input block addressed `primitive * VerticesPerPrimitive + vertexInPrimitive`
(any vertex in the primitive, not just the invocation's own -- an adjacency
triangle's "opposite" vertices, for instance). `feme.stage.stream.emit`/
`.cut` (`StageOpKind::StreamEmit`/`StreamCut`) turn ordinary per-invocation
output-store scratch storage into the stage's real, bounded, variable-count
result: `emit` snapshots that scratch storage into one record of three flat,
host-owned arrays rather than calling back into a live
`GeometryStreamBuilder` object from JIT-compiled code (no precedent in this
codebase for that), and `feme::graphics::collectGeometryStreams` (new
feme/include/feme/Graphics/GeometryStreamCollection.h/feme/lib/Graphics/
GeometryStreamCollection.cpp -- living in `feme::graphics` since
`FeMeTargetCPU` does not depend on `FeMeGraphics`, the reverse of
`FeMeGraphics`'s own dependency) replays those flat records back into one
real `GeometryStreamBuilder` per primitive and merges them via
`mergeGeometryStreamsInLaneOrder`, finally closing *that* function's own
"driving it from a real widened invocation" deferral. This also closed a
latent gap `mergeGeometryStreamsInLaneOrder`'s own landing had not yet
exposed: `feme.stage.stream.emit`/`.cut` needed the same per-lane
side-effect-mask threading `feme.stage.output.store` already had
(`LinearizePass` now creates masked variants of them,
`feme.cpu.masked.stage.stream.emit`/`.cut` in StageMaskCalls.h/.cpp, and
`FunctionWidener` widens those variants in SIMDize.cpp) -- without it, SIMDize
left a `feme.stage.stream.emit`/`.cut` call with a uniform (constant) operand
completely unwidened, so it fired once per *wave* rather than once per
active *lane*. Two shapes remain diagnosed rather than silently mishandled:
more than one output stream (this milestone's `FemeGeometryArgs` only
carries storage for stream 0), and a group-sync barrier (geometry
invocations are independent, like the domain stage's). Deferred, documented
in GeometryWrapper.cpp's own file comment: generalizing
`EntryWrapperPass`'s barrier-region-splitting machinery to the control-point
batch ABI for a hull shader that needs it, and wiring any of this into
`executeDraws`/`feme-render`. (Crack-free non-uniform per-edge
tessellation, previously deferred here, was added after R34's initial
landing -- see the tessellator's own comment above.) `unittests/Graphics/
{Tessellator,Patch,GeometryStream,GeometryStreamCollection,LayeredRendering}Test.cpp`,
`unittests/Transforms/CPU/{HullWrapper,PatchConstantWrapper,DomainWrapper,GeometryWrapper}Test.cpp`,
`unittests/Target/CPU/CompiledStageTest.cpp`'s
`InvokePatch{,Constant}RunsStageAwarePath`,
`InvokeDomainRunsStageAwarePath` and `InvokeGeometryRunsStageAwarePath`
cases, and `PipelineTest.cpp`'s adjacency cases (including the new
strip-splitting cases) cover today's scope; `ninja check-feme`
(assertions-enabled, ccache build) passes in full before and after -- G5 is
not yet complete, since no image-comparison completion test exists (that
still needs the host-side glue "What's still open" in agent_thoughts.md's
most recent R34 session describes: wiring the compiled hull/domain/geometry
stages into `executeDraws`/`feme-render`).

Status (roadmap L82): `Tessellator.cpp`'s `tessellateQuad` interior core
lattice division count (`Nu`/`Nv`) is now `max(1, computeSegmentCount(Inside)
- 1)`, not `computeSegmentCount(Inside)` directly. The core lattice is
always inset strictly *within* the boundary ring (never touching it, per
this section's own "strictly inset from the boundary" language above), so
its own division count is the number of strictly *interior* lattice lines
an inside factor of `N` implies -- one fewer than the whole-axis segment
count used for the boundary ring's own per-edge vertices. The pre-fix
formula generated a spurious extra interior ring for the common
`Inside == Edges` case, landing core lattice points on non-dyadic domain
fractions (e.g. `1/6` for `Inside == 2`) that cannot be represented
exactly in `float32`, producing an unrecoverable 1-ULP error once fed
through a domain shader's own interpolation (see `VulkanCTSReport.md`'s
L82 entry for the full real-ICD repro/root-cause narrative). See
`unittests/Graphics/TessellatorTest.cpp`'s
`QuadMatchingEdgeAndInsideFactorsGiveDyadicCoreCoords` for the regression
coverage.

#### Status (roadmap L340 item 2 / L348 / L349 / L350 / L352): `fill_overlap_*` -- both quad and triangle domains fixed

**Correction (L350):** this section's own prior conclusion ("a literal
port is required, no smaller fix exists") was reached by comparing the
reference tessellator's own algorithm against FeMe's in isolation,
*without first re-confirming what the CTS test itself actually checks*
-- a methodology gap. `fill_overlap_*`/`fill_cover_*` are plain
golden-image `tcu::fuzzyCompare`s (threshold 0.002) of a
`gl_TessCoord`-derived phase-banded color shader, not a topology-exact
comparison against the reference tessellator's own point ordering: any
correct, gap-free, non-overlapping tessellation with accurate
`gl_TessCoord` values should pass regardless of its internal
diagonal/ring-vs-grid choice. Re-running
`fill_overlap_quads_equal_spacing_draw` with
`--deqp-log-images=enable` and diffing the Result/Reference/ErrorMask
PNGs directly (the diagnostic step this section's own prior analysis
should have done before concluding a port was needed) showed the real
mismatch was a small, symmetric "staircase" of error pixels along the
domain's own anti-diagonal (`u == 1 - v`), not a wholesale
topology/coverage difference -- `tessellateQuad`'s interior grid always
split every cell along the same `A-C` diagonal, which interpolates
`fill_overlap_*`'s phase-banding function smoothly along `u == v` but
cuts across its discontinuity along `u == 1 - v`. Fixed by mirroring
each cell's own split diagonal to stay parallel to whichever of the
domain's two corner-to-corner diagonals passes nearest it (see
`Tessellator.cpp`'s own inline comment and roadmap `L350` for the full
analysis) -- **no port was needed for the quad domain after all.** All
6 `fill_overlap_quads_*` cases now pass.

**The triangle domain (`fill_overlap_triangles_*`, 4 of the original 5
cases -- `fractional_odd_spacing` already passed) remains open.** It is
a distinct algorithm (FeMe's `appendTriangleRingBoundary` uses its own
ring-based point ordering, unrelated to the quad grid `tessellateQuad`
fixed above), so this same diagonal-mirroring technique does not
directly transfer; it needs its own independent root-cause pass.

**Update (`L351`): the "diagonal/ordering mismatch at the innermost
rings" hypothesis this subsection ended on has been tested directly
and ruled out.** `bridgeRingsByEdge`/`bridgeEdge`'s own proportional-
arc-length annulus triangulation *is* measurably asymmetric for a
constant `Mo == Mi + 2` ring-to-ring edge (every bridge in
`tessellateTriangle`'s own ring recursion except the first,
boundary-to-first-ring one): it fans nearly the entire edge toward the
inner ring's own *leading* corner, only reaching the trailing corner
via one final transition triangle. Mesa's reference `CHWTessellator`
(`StitchRegular`'s `DIAGONALS_MIRRORED` mode, traced by hand against
its actual source, including resolving an initially-confusing
point-count convention difference -- Mesa's own
`numPointsForOutsideEdge`/`numPointsForInsideEdge` include the shared
trailing corner as an implicit `+1`, unlike FeMe's own `RingEdges`,
which excludes it and threads the corner separately as
`OuterNextCorner`/`InnerNextCorner`) instead splits allegiance evenly:
a leading trapezoid cap, a first half of diagonals toward the leading
corner, a mirrored second half toward the trailing corner, a trailing
trapezoid cap. Implementing this exact pattern as a new
`bridgeEdgeMirrored`/`bridgeRingsByEdgeMirrored` pair and wiring it
into every ring-to-ring bridge (keeping the general `bridgeEdge` only
for the first, boundary-to-first-ring bridge, whose 3 edges can have
unrelated factors of their own, matching Mesa's own
`StitchTransition`-vs-`StitchRegular` split) was structurally
correct -- re-confirmed via the same Euler-formula triangle-count and
no-triangle-spans-more-than-one-ring-step checks a standalone dump
tool already used to validate the un-mirrored baseline -- but **did
not improve the actual CTS result**: still 4/6 failing, and the
diagnostic's own flagged-pixel count was unchanged or slightly larger
(956px vs. the prior session's ~770px). More tellingly, the defect's
own *character* changed: instead of a red/green blend-*ratio*
mismatch (both sides summing to the same `R+G`), the mismatch became
an exact green/blue *channel swap* at identical magnitude (e.g.
`Result=(9,0,246)` vs. `Reference=(9,246,0)`) -- the shared, exactly-
matching red channel rules out a sub-pixel interpolation-*position*
difference (which would perturb the magnitude, not just the channel)
and instead points to the *phase bucket* itself
(`int(d * numConcentricTriangles) % 3`, the TES's own channel
selector) flipping between adjacent values for pixels whose
interpolated `d` sits almost exactly on a phase-band boundary
(`d == k / 5` for this test's tess levels, vs. FeMe's own ring
boundaries at `d == k * 2/9` -- different, only-coincidentally-close
numbers, see this subsection's own earlier note on this). That is a
**floating-point boundary-tie issue at a ring-seam boundary, not a
diagonal/topology choice**: the mirrored rewrite changed *which*
specific triangles straddle such a boundary pixel without eliminating
the class of boundary itself. This is the same *class* of bug as the
long-open `L265` ASTC alpha-decode tie-break (a near-exact-boundary
floating-point rounding disagreement with the reference, not a
coverage/topology defect), not a smaller variant of the quad domain's
own `L350` fix. The speculative `bridgeEdgeMirrored` code was
reverted (no net improvement, and a small regression in this specific
diagnostic's own pixel count) -- **no code change landed from this
investigation.** The next session should start from the "floating-
point boundary tie" angle directly (e.g. instrumenting the exact
interpolated `d` value and the two candidate phase buckets at a few
known-mismatching pixels, the same `--deqp-log-images=enable` +
pixel-sampling methodology already established, to confirm which
specific floating-point step -- the ring `CumulativeScale` product,
the barycentric interpolation itself, or the TES's own `int(d * 5)`
cast -- actually produces the disagreement) rather than the ring-
spiral/table-driven port plan below, which this update's own negative
result suggests is very unlikely to be the real fix either (a literal
port would reproduce Mesa's own topology exactly, but the boundary-tie
hypothesis predicts the mismatch is about *numerical* agreement at a
shared boundary value, not which triangles meet there).

The
rest of this section's analysis of Mesa's reference `CHWTessellator`
(fetched via `curl` from `gitlab.freedesktop.org/mesa/mesa`, a close
derivative of Microsoft's D3D reference tessellator) is retained below
for background on the alternative ring-spiral algorithm, in case the
triangle-domain root cause turns out to genuinely require matching its
topology rather than a smaller fix:

- **Quad domain** (`QuadGeneratePoints`/`QuadGenerateConnectivity`): the
  reference generates interior points as **concentric rings spiraling
  inward from the boundary**, not a rectangular `(N-1)x(M-1)` grid like
  FeMe's `tessellateQuad`. Degenerate axis-parity mismatches between
  adjacent rings are special-cased as a final middle row/strip.
  Connectivity between rings (and across edges with differing point
  counts) is built by `StitchRegular`/`StitchTransition`, the latter
  driven by a 33-entry `finalPointPositionTable` "ruler function vertex
  split ordering" lookup table with no simple closed-form equivalent.
- **The reference's diagonal-split direction is itself
  position-dependent**: `StitchRegular`'s `DIAGONALS_MIRRORED` mode
  splits the first half of a ring-trapezoid strip one way and the second
  half the opposite way, not a single global convention. This explains
  why `L348`'s own `(I+J)%2` parity-alternation experiment on FeMe's
  existing rectangular grid failed to meaningfully reduce the
  reference-image diff: there is no diagonal convention expressible
  within FeMe's current grid topology that can replicate the reference's
  output, because the reference doesn't even tile the domain into the
  same cells FeMe does -- the mismatch is in which edges/cells exist, not
  merely how a shared cell is split.
- **Triangle domain** (`TriGeneratePoints`) is also ring-spiral-based, but
  with its own distinct fixed-point barycentric math (`FXP_TWO_THIRDS`
  scaling, per-edge perpendicular-offset derivation) -- a second,
  independently complex algorithm, not a simple variant of the quad path.
  FeMe's own triangle tessellator (`appendTriangleRingBoundary`) already
  uses a conceptually similar ring-based approach, but with different
  point-ordering/diagonal conventions, so `fill_overlap_triangles_*`'s 5
  cases need their own careful point-ordering alignment work, independent
  of the quad path's 5.

**Conclusion (superseded for the quad domain by `L350`, retained for the
triangle domain):** a literal port of the reference's ring-spiral
interior-point generation, its fixed-point arithmetic, and the
table-driven `StitchTransition` logic would be multi-session-scale work
-- but `L350` found the quad domain never actually needed one: the
real defect was a much smaller, localized triangulation-diagonal choice,
found only by first confirming (via `--deqp-log-images=enable`) that the
test tolerates any correct topology rather than assuming a literal port
was the only path forward. `L350`'s own diagnostic step has now been
repeated for the triangle domain too (`fill_overlap_triangles_equal_
spacing_draw`, `--deqp-log-images=enable`): the ErrorMask is a small,
compact, centroid-centered blob, not a large-scale topology mismatch --
so a literal port is **not** expected to be needed here either. That
audit has since happened (`L351`, see the Status subsection above): a
mirrored-topology rewrite matching the reference's own
`StitchRegular`/`DIAGONALS_MIRRORED` connectivity did not improve the
actual CTS result, redirecting the leading hypothesis to a floating-
point boundary-tie issue (same class as `L265`) rather than a
diagonal/topology choice -- a literal port of this section's own
ring-spiral/table-driven plan remains unlikely to be the fix for the
same reason.

**Resolved (`L352`): `fill_overlap_triangles_*` (4 cases) -- the degenerate
center point's exact `(1/3, 1/3, 1/3)` barycentric coordinate overflowed
the TES's own `int(3.0 * min(u,v,w) * numConcentricTriangles)` phase-
bucket formula by exactly one bucket at that single vertex.** `L351`'s
own closing hypothesis ("floating-point boundary tie at a ring-seam
boundary") was the right class of bug, but the wrong specific location:
a standalone software re-implementation of `Tessellator.cpp`'s own
point/triangle generation plus the TES's exact color formula (bypassing
the whole SPIR-V/Vulkan pipeline entirely) reproduced FeMe's actual GPU
output almost bit-for-bit (2/65536 px difference, pure rounding),
*proving* the defect lives in `Tessellator.cpp`'s own domain-point
generation, not in any later shader/rasterizer stage. Re-running the
*correct* failing case (this session discovered that two prior
sessions' own diagnostic dumps had accidentally analyzed tess-level
case 0, `inner={9},outer={9,9,9}`, which actually **passes** -- the
real failing case is tess-level case 1, `inner={8},outer={13,15,18}`,
logged with `Reference`/`ErrorMask` images precisely because it's the
one that fails) through that same software re-implementation isolated
the defect to the 6 triangles fanning the exact domain centroid: in
IEEE754 float, `1.0f / 3.0f` (the nearest float to `1/3`) multiplied by
`3.0f` rounds to *exactly* `1.0f`, so the TES's own
`int(d * numConcentricTriangles)` (`d == 3.0 * min(u,v,w)`) evaluates
to `numConcentricTriangles` itself at that one vertex (a phantom
"bucket 5" for this test's `numConcentricTriangles == 5`) instead of
the intended terminal bucket (`numConcentricTriangles - 1 == 4`),
flipping that vertex's color from green (`phase 1`) to blue
(`phase 2`) and visibly truncating the adjacent red ring's own
blend-toward-green near the centroid. **Fix:** `Tessellator.cpp` now
uses a shared `CentroidThird` constant (one float ULP below
`1.0f / 3.0f`) everywhere the triangle domain's centroid barycentric
coordinate is constructed (`appendTriangleRingBoundary`'s per-ring
homothety base point and `tessellateTriangle`'s own degenerate-center
push), keeping `3.0f * CentroidThird` strictly below `1.0f` while
moving the centroid's own screen position by an unobservable
sub-pixel (~1e-7 relative) amount. All 6 `fill_overlap_triangles_*`
cases now pass (0 regressions in a full `tessellation.*` CTS re-run);
see `VulkanCTSReport.md`'s own `L352` entry for the full investigation,
including the software-rasterizer cross-check methodology, which is
now the recommended first move for any future "does this defect live
in the tessellator or somewhere later in the pipeline" question.

### G6: Amplification and mesh shading

- Import and canonicalize DXIL amplification/mesh and SPIR-V task/mesh stages.
- Reuse compute workgroup, groupshared, barrier, and wave lowering with bounded
  payload and mesh-output builders.
- Implement checked amplification dispatch queues, meshlet assembly,
  per-vertex/per-primitive outputs, culling, and topology validation.
- Feed meshlets into the shared clipping and rasterization path.

Completion test: execute amplification fanout and mesh workgroups at several
wave sizes, verify every emitted meshlet structurally, and render equivalent
mesh and conventional pipelines to identical defined output.

Status: roadmap H6a begins this milestone's SPIR-V import half, mirroring
G5's own H5a first step for geometry: `feme::graphics::MeshState`
(Mesh.h/.cpp) and `ConvertSPIRVToLLVMPass`'s new capture of a mesh entry
point's output topology (`OutputPoints`/`OutputLinesEXT`/
`OutputTrianglesEXT`), maximum emitted vertex count (`OutputVertices`) and
maximum emitted primitive count (`OutputPrimitivesEXT`) into `feme.mesh.*`
passthrough attributes, disambiguating the enumerant values mesh shares
with geometry/tessellation (`OutputPoints`, `OutputVertices`) by the
declaring entry point's own stage. H6b canonicalizes a mesh entry's bounded
per-vertex/per-primitive output writes (non-constant `Output`-array indices
route through `feme.stage.output.store`'s `Vertex` operand, mirroring H5b's
own per-vertex input work for geometry); it explicitly left a task entry's
bounded payload write out of scope after finding `TaskPayloadWorkgroupEXT`
has no address-space mapping at all in LLVM's own SPIR-V backend (roadmap
H6h), and that `CanonicalizeStagePass::run`'s stage filter itself is not yet
lifted to accept `ShaderStage::Mesh`/`Amplification` (roadmap H6i). H6c
reuses the compute workgroup/groupshared/barrier lowering for mesh and task
entries: `feme::cpu::EntryWrapperPass`, the same wrapper compute already
uses, runs completely unmodified on a mesh- or task-tagged module because
`FemeMeshArgs`/`FemeTaskArgs` (mirroring `FemeGeometryArgs`) deliberately
share `FemeDispatchArgs`'s leading field layout; new bounded
`feme::graphics::MeshOutputBuilder`/`TaskPayloadBuilder` (mirroring
`GeometryStreamBuilder`, but structure-of-arrays rather than
stream-ordered) and `CompiledStage::invokeMesh`/`invokeTask` (mirroring
`invokeGeometry`) round out the ABI plumbing, but are not yet wired to any
real `feme.stage.*` mesh-output-store/task-payload-store operation (tracked
as roadmap H6c-a, split into H6c-a-a/H6c-a-b). H6h closed one half of that
blocker, giving `TaskPayloadWorkgroupEXT` an address-space convention
(address space 14) and a `TaskPayloadGlobalVariablePattern` global-variable
import pattern, mirroring `WorkgroupGlobalVariablePattern`/
`PushConstantGlobalVariablePattern`. H6i closes the other half:
`CanonicalizeStagePass::run`'s stage filter now accepts
`ShaderStage::Mesh`/`Amplification` too, routing both through
`canonicalizeSPIRVStage` (mirroring how H5c flipped geometry's own filter),
and a new `TaskPayloadStore` `feme.stage.*` op
(`feme.stage.task.payload.store(offset, value)`, StageOps.h/.cpp)
canonicalizes a task entry's bounded payload write by its resolved byte
offset -- carrying no `SignatureElement` of its own, since the payload is
raw task-defined memory rather than a piece of the vertex/fragment-style
signature. `MeshOutputBuilder`/`TaskPayloadBuilder` still have no real
caller: wiring them into a real dispatched meshlet/payload (H6c-a-a/
H6c-a-b) needs H6d's own checked dispatch queue to give them somewhere
real to read from/write into. No amplification dispatch queue or meshlet
assembly exists yet (roadmap H6d); the executor has no mesh-chaining path
(roadmap H6e); and `vkCreateGraphicsPipelines`/`PhysicalDeviceInfo.cpp`
accept and advertise nothing mesh-shader-related (roadmap H6f). Roadmap
H6j has since found and closed a gap H6b's own signature reflection left
unlike H5f's equivalent `Input`-side treatment: a mesh entry's own plain
(non-block) per-vertex/per-primitive `Output` global was reflected with its
outer per-vertex/per-primitive array dimension folded into `RowCount`
(mirroring H5f's `Input`-side `RowCountIsVertexArray`-flagged treatment
verbatim), which is wrong for this direction specifically -- unlike
`Input`, this element's `RowCount` is linked, by `Location`, against the
fragment stage's own unarrayed input (`GraphicsPipeline.cpp`'s
`validateStageInterfaces`/`feme::graphics::executeDraws`'s varying-linking
loop), neither of which consult the flag. `CanonicalizeStage.cpp` now
peels that dimension off a mesh entry's own plain `Output` global before
building its `SignatureElement`, the same way a builtin interface block's
per-member element already has it peeled, rather than folding it in and
flagging it. Roadmap H29g has since extended that same peel to a *hull*
entry's own plain per-control-point `Output` global (e.g.
`layout(location=0) out vec4 vtxColor[];` against `layout(vertices = N)
out;`), which is the identical shape for the identical reason: the outer
array dimension is the output patch's own control point count rather than
a matrix row count, and the domain stage links against the element by
`Location` expecting the single control point each of its own inputs
describes. Roadmap H6k has since found and closed a related gap one
level down, in `CanonicalizeStage.cpp`'s constant-vertex-index fold
itself rather than its `RowCount` reflection: a real mesh entry's
per-vertex output stores are compile-time-unrolled by glslang into
constant-indexed stores, and the fold that routes a constant per-vertex
index into `Vertex` (rather than a real per-stage matrix's `Row`) needs
to cover a per-vertex *builtin interface block* (e.g. `gl_MeshVerticesEXT`
wrapping `gl_Position`), not just a plain array -- `resolveOffsetWithinElement`
already resolves a struct-shaped element's own per-member `ElementID`
generically, whether one member or several, so the fold needed no new
block-specific handling once the index itself folds identically either
way. Roadmap H6l has since found and closed a further, narrower gap in
that same constant-vertex-index fold: `VertexSize` -- the stride the
fold divides a constant byte offset by to recover `VertexIdx`/`Residual`
-- was computed as `DataLayout::getTypeAllocSize(ElemTy)`, the
ABI-alignment-padded allocation size of the per-vertex/per-primitive
array's own element type, which need not agree with the *tightly
packed* stride the SPIR-V-to-LLVM conversion actually bakes into the
constant offsets it embeds (a full four-member `gl_PerVertex`-shaped
block ends at byte 28 but allocates to 32, driven by its own leading
`vec4` member's 16-byte alignment; a `uvec3` per-primitive element is
addressed 12 bytes apart but allocates to 16, LLVM's own 4-wide SIMD
vector padding). A new `getPackedMeshElementSize` helper now computes
the tightly packed size directly instead, used only for this one fold's
own `VertexSize` -- `resolveRowComponent`'s separate row/component
peeling needs no equivalent fix, since a single stage-IO member's own
row shape is never one of the two shapes this padding gap affects.
Roadmap H6m has since found and closed a narrower, generic gap H6l's own
fix newly exposed: `StageStorage::buildStageStorage`'s "32-bit scalars
only" scope limit (below), previously unreachable in the stage-IO path,
rejects `gl_CullPrimitiveEXT`'s SPIR-V `OpTypeBool`/LLVM `i1` element
outright. Rather than widening `StageStorage`'s own per-element layout to
a genuine 1-bit scalar -- a real redesign of its byte-oriented
`InvocationStride`/`ComponentStride`/`RowStride` addressing this
milestone does not need -- `CanonicalizeStage.cpp`'s own
`getComponentType`/`loadStageIOValue`/`storeStageIOValue` canonicalize a
`bool` stage-IO scalar to an ordinary 32-bit element at the SPIR-V-to-
`feme.stage.*` boundary instead (mirroring a real GPU driver's own
in-memory representation of a shader-visible `bool`), so `StageStorage`
itself needed no change at all. See
Roadmap.md's H6a-H6m rows for the full remaining breakdown.

Roadmap L30 has since found and closed a gap on the *load* side of that
same payload plumbing, symmetric to H6i's own store-side canonicalization
above: `CanonicalizeStage.cpp`'s `LoadInst` branch had no fallback for an
unresolved address-space-14 (task payload) global read, so a mesh entry's
own task-payload load survived canonicalization as a bare, never-defined
global load, unresolved at JIT time (`"Symbols not found: [ in.var.payload
]"`). A new `TaskPayloadLoad` `feme.stage.*` op
(`feme.stage.task.payload.load(offset)`, mirroring `TaskPayloadStore`'s own
shape, overloaded on its result type since a load's "value" is not an
operand) closes the load side the same way `TaskPayloadStore` closed the
store side. Unlike an ordinary stage-IO value, a task payload is
workgroup-shared data rather than per-lane-divergent, so
`MeshOutputWrapper.cpp`'s new `lowerMeshTaskPayloadLoad` reads it once per
wave (a single scalar `GEP`+`Load` off a real payload pointer, newly
threaded in from `EntryWrapper.cpp`'s wave-body call as a trailing
`mesh_payload` parameter) and broadcasts that one value to every active
lane, rather than reading a genuinely different value per lane the way
`lowerMeshInputLoad` does for real per-vertex/per-primitive input data. See
Roadmap.md's L30 row (and its L39/L40 follow-ons) for the full breakdown.

Roadmap L39 has since found and closed a gap in how that same task-payload
fallback (both the H6i store side and the L30 load side above) handles an
*aggregate*-typed access: it previously wrapped whatever struct/array/
vector type the raw SPIR-V-derived load/store instruction already had
verbatim into a single `feme.stage.task.payload.load`/`.store` call,
unlike every ordinary stage-IO access, which `loadStageIOValue`/
`storeStageIOValue`'s own recursion always pre-decomposes to a scalar leaf
first. A real `float3`/`float4`-shaped `groupshared` payload member (or a
DXC-emitted whole-struct self-copy of a payload variable, the shape
`DispatchMesh`'s own payload argument lowers to) reaching
`feme::cpu::SIMDizePass` with that aggregate type intact tripped
`FunctionWidener::getWidened`'s own assert against a vector-typed operand,
since every other `feme.stage.*` call's operands/results are scalar by
construction. New `loadTaskPayloadValue`/`storeTaskPayloadValue`
(`CanonicalizeStage.cpp`) mirror `loadStageIOValue`/`storeStageIOValue`'s
own struct/array/vector recursion, but addressed by a plain byte offset
(via `DataLayout`) rather than (ElementID, Row, Component), since a task
payload carries no signature element of its own -- keeping every
`feme.stage.*` call's own operand/result scalar-only, the invariant
`SIMDize.cpp`'s widening is designed around, rather than teaching that
pass to special-case a vector-typed payload operand. This in turn surfaced
a genuine `TaskPayloadLoad` in the *task/amplification* stage for the
first time (a payload self-copy decomposes into per-component loads
there too, not just in the mesh stage L30 above already handled), which
`TaskPayloadWrapper.cpp` gained its own `lowerTaskPayloadLoad` for,
mirroring `MeshOutputWrapper.cpp`'s `lowerMeshTaskPayloadLoad` exactly.
See Roadmap.md's L39 row (and its L41 follow-on, an unrelated pre-existing
JIT-link crash found incidentally while validating this fix) for the full
breakdown.

### G7: Ray-query and traversal foundations

- Define canonical acceleration structures, deterministic builders, and
  triangle/instance traversal with robust bounds validation.
- Import and canonicalize inline ray-query operations from DXIL and SPIR-V.
- Define ray, payload, attribute, callable-data, shader-record, and continuation
  reflection layouts.
- Execute inline ray queries from compute and fragment shaders using scalar
  traversal, including procedural candidate state where exposed.

Completion test: compare committed/candidate hits for generated triangle and
instance scenes against a brute-force intersector, including malformed builds,
transforms, culling flags, masks, and equal-distance candidates.

### G8: Ray-tracing pipelines

- Compile ray generation, intersection, any-hit, closest-hit, miss, and
  callable stages plus hit-group linkage.
- Implement the continuation transform, entry/resume wrappers, bounded frame
  allocation, shader-record translation, and recursion enforcement.
- Execute procedural intersections, any-hit decisions, nested traces,
  callables, and miss/closest-hit selection through `RayPipeline`.
- Add wavefront packetization only after scalar continuation execution is the
  differential reference.
- Extend the capability-scoped conformance runs begun in G4 to mesh and
  ray-tracing coverage in both API runtimes.

Completion test: trace textual scenes exercising every stage transition and
compare payloads, hit attributes, side effects, and images with brute-force
references and established software implementations where behavior is defined.

Work graphs remain a subsequent design. Their persistent, dynamically composed
node graph and backing-memory model is not equivalent to amplification fanout
or the bounded ray continuation queues defined here.

## Testing Strategy

Testing is layered so shader compilation failures can be separated from
rasterization and API frontend failures.

1. **Core import tests** compare DXIL and SPIR-V canonical signatures,
   operations, interpolation, patch/mesh declarations, ray layouts, and system
   values.
2. **CPU pass tests** run raster, patch, mesh, and ray continuation regions
  through each applicable pass at wave sizes 4, 8, and one native-wide size,
  checking mask, quad, barrier, output-bound, and spill/reload invariants.
3. **Runtime helper tests** exhaust image coordinates, formats, sampling,
   robustness, and helper-lane side effects.
4. **Graphics unit tests** use no shader frontend for clipping, edge rules,
   interpolation, depth/stencil, blending, tessellation, meshlet validation,
   BVH build/traversal, intersection, and layout calculations.
5. **End-to-end executor tests** render textual scenes to textual image
   fixtures through `feme-run` or a new `feme-render` tool. Both require
   extending `feme-run`'s heap YAML schema with an image resource class
   carrying dimensionality, extent, mip and array ranges, format, and layout,
   and adding the new tool to the tool list in [Design.md](Design.md).
6. **Frontend tests** create real Vulkan and Direct3D raster, mesh, and ray
  pipelines and compare defined output with analytic references and
  established software devices.

Required metamorphic tests include:

- identical wave-size-independent output across wave sizes;
- identical deterministic output across worker counts and tile traversal;
- identical linked varyings after irrelevant signature elements are added;
- identical sampling through storage-compatible API format aliases;
- no resource or attachment changes from helper-only quads;
- the same canonical shader behavior from equivalent DXIL and SPIR-V inputs;
- identical primitive streams from equivalent conventional and mesh pipelines;
- identical ray hits between BVH traversal and brute-force intersection;
- identical scalar and packetized ray continuation results.

Image comparisons alone are insufficient for edge rules. Tests inspect exact
coverage masks, barycentrics, interpolated values, depth/stencil transitions,
and packed attachment bytes.

Sanitizer configurations include ASan/UBSan for import and raster code, TSan
for prepared-draw and tile scheduling, forced allocation/JIT failures, and fuzz
targets for every serialized or size-bearing input. Stress configurations cap
tessellation, mesh queues, continuation memory, and ray recursion at small
values to exercise every resource-exhaustion path.

## Alternatives Considered

### Put all graphics code in each API runtime

This preserves a very strict frontend/backend boundary but duplicates image
sampling, formats, clipping, rasterization, interpolation, and output merge.
Those algorithms are not inherently Vulkan or Direct3D behavior once state is
normalized. Keep API validation and semantic differences in the frontends and
share the executor.

### Translate both APIs through an existing graphics IR

NIR or another established renderer IR would bring mature graphics lowering,
but it would make FeMe's DXIL/SPIR-V pipeline depend on another compiler stack
and bypass the raised LLVM IR and CPU SIMD work this project exists to reuse.
Such implementations remain valuable differential references.

### Model every graphics stage as compute

Dispatching fabricated thread groups is superficially convenient but cannot
correctly represent stage interfaces, helper lanes, interpolation, derivatives,
variable primitive production, ray suspension/resumption, or output merge.
Tessellation-control and mesh stages genuinely share workgroup machinery, but
their patch/payload/output contracts remain explicit. Reuse the middle end,
not the compute wrapper or dispatch ABI.

### Implement ray tracing with native host recursion

Status: RT-D2 adopted this alternative for the first implementation. The
executor enforces the recursion depth and a checked stack budget, which bounds
the host stack a trace can use. The objections below still apply to a later
wavefront executor.

Direct calls from one JIT shader into traversal and another shader are simple
for a prototype, but make recursion and stack bytes host-dependent, obstruct
wavefront SIMD scheduling, and turn shader-controlled depth into host stack
exhaustion. Explicit continuation frames and executor actions cost more up
front but provide enforceable limits, AOT reflection, deterministic testing,
and a scalar-to-packet optimization path.

### JIT the entire raster pipeline per graphics pipeline

Specializing fixed function can improve performance, but making it the only
execution model greatly expands compile time and cache identity before
correctness exists. Begin with compiled programmable stages and a generic
normalized executor. Add measured specialization for hot format, blend, and
raster paths later.

### Use array-of-structures stage storage

It resembles API vertex buffers and is convenient for scalar code, but creates
gather/scatter traffic for widened stage execution and couples the ABI to
packed input formats. Fetch and convert once into structure-of-arrays storage;
retain scalar reference adapters for tests.

## Open Questions

1. Should canonical `feme.stage.*` operations become LLVM intrinsics, operand
   bundles, or remain verified named calls until their semantics stabilize?
2. Which signature data belongs in function metadata versus a module-level
   table shared by entry points from a shader library?
3. Can live and side-effect masks be added to `LinearizePass` without changing
   compute output, or should the pass expose a stage-selected mask policy?
4. What exact vertex and fragment C ABI minimizes repacking while remaining
   stable for AOT artifacts?
5. Should `CompiledStage` expose typed subclasses, a variant, or one checked
   invocation interface?
6. Which internal image layout gives acceptable sampling and attachment-store
   behavior on x86-64 and AArch64 while keeping copy conversion manageable?
7. Which tile size and vertex-batch size should be defaults, and which belong
   in deterministic pipeline identity?
8. How much fixed-function specialization belongs in generated code before
   pipeline creation latency becomes unsuitable for the API runtimes?
9. Which minimum format, blend, depth/stencil, and multisample matrix is enough
   to advertise the first truthful Vulkan and Direct3D graphics capabilities?
10. Which source-language differences in discard/demote, interpolation,
    derivatives, NaNs, and helper invocations require frontend normalization
    rather than one shared operation?
11. Can DXIL hull phases and SPIR-V tessellation-control execution use one
  patch wrapper without introducing source-specific synchronization paths?
12. Which normalized tessellation rules can be shared exactly, and which API
  differences must remain frontend-selected policies?
13. Should amplification dispatch and mesh output use callbacks, executor-owned
  builders, or a fixed C ABI with caller-provided bounded storage?
14. Where should continuation splitting occur relative to linearization and
  SIMDization, and what state must be spilled for a divergent `trace` call?
15. Which canonical acceleration-structure representation and builder provide
  the required Vulkan and Direct3D traversal guarantees without exposing an
  API's serialized format?
16. Is scalar-per-ray execution sufficient for the first truthful capability,
  or does an advertised profile impose practical packetization requirements?
17. Should `feme::ShaderStage` become the single source of stage truth,
  superseding the `hlsl.shader` attribute and the triple environment, or must
  all three coexist for retargeting?
18. At what point do the runtime ABI and artifact versions stop being
  advisory? They may change freely before FeMe's first release; after it,
  every change in this document's ABI section is a compatibility event.

Questions 1 through 5 are answered by G0 and G1. Question 6 is answered by G2,
which settles the image descriptor layout, and questions 7 and 8 by the
off-screen triangle prototype in G3. Question 9 is answered by working backward
from mandatory capability tables before either runtime advertises graphics.
Question 10 remains covered by paired source-format tests through every
milestone. Questions 11 and 12 are answered by G5, question 13 by G6, and
questions 14 through 16 by the scalar ray-query and continuation prototypes in
G7 and G8. Question 17 is answered by G0. Question 18 is a release-planning
decision rather than a milestone deliverable, and should be settled before the
first runtime advertises any capability to an application.
