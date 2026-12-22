# FeMe Roadmap

This is the current status and remaining-work overview, audited on
2026-12-06. Completed implementation groups are summarized rather than
repeating their session-by-session repair history. The design documents own
architecture; [VulkanCTSReport.md](VulkanCTSReport.md) and
[WARPImplementationLog.md](WARPImplementationLog.md) retain detailed evidence.
Earlier versions of this roadmap remain available in Git.

**Current verified state**

| Area | Status |
|---|---|
| FeMe regression suite | Latest macOS assertion-enabled, cached, no-PCH run: 4,567 Pass / 29 Unsupported, no failures or retries. Windows-only tests are not established by this run. |
| Vulkan core/promoted features | 114/150 inventoried fields supported: 40/55 in 1.0, 9/12 in 1.1, 31/47 in 1.2, 13/15 in 1.3, and 21/21 in 1.4. Unsupported optional fields are not automatically conformance failures. |
| Vulkan diagnostics | Mandatory-feature aggregate passes. Conformance-version diagnostic intentionally fails while the development ICD reports no Khronos qualification. |
| Shader execution | Compute, conventional graphics, tessellation, geometry, task/mesh, image/sampler and transform-feedback implementations exist within their tested scopes. They are not greenfield milestones. |
| WARP-compatible UMD | Application-local W0/W1 complete; W2 has substantial, bounded resource/binding/image execution. W2 closure and W3-W7 remain. |
| Full-suite evidence | Historical full CTS reports precede subsequent targeted repairs. No fresh full post-repair CTS aggregate or certification is claimed. |

## Follow-up from the run-evlf9zif CTS report

**Completed group:** the original report now has passing targeted evidence
for 23/24 problem cases. This includes 17 shader repairs, default-policy
infinite-compute recovery, the mandatory-feature repair, and four finite
workloads that require explicitly larger budgets.

Image robustness, core descriptor-array dynamic indexing, narrow integer and
buffer storage, ordinary Vulkan memory-model/device-scope support,
float-controls2, ordinary buffer addresses and mandatory YCbCr sampling are
implemented and verified. Their detailed lowering/query substeps no longer
need separate completed roadmap rows.

The YCbCr verification plus retained controls covers 89,641 distinct cases:
9,583 Pass / 80,057 independently NotSupported / one certification diagnostic
Fail. This is a targeted union, **not a new full CTS run**.

| Remaining item | Acceptance |
|---|---|
| CTS-DeviceLoss-Coverage | Prove broader stage, finite-kernel, cross-queue cancellation and lifetime behavior without regressing legitimate workloads. The repaired compute case is not a universal watchdog. |
| CTS-MemoryModel-VolatileImages | Lower and verify `VolatileTexel` image operands; ordinary volatile memory and atomic coverage do not establish volatile texel semantics. |
| V9: qualification | Keep truthful conformance reporting; complete the independently required validation and qualification process rather than changing the version field to evade the diagnostic. |

## Remaining work from the run-aoxjq2lj CTS repair

The original targeted repairs and later CFG/barrier fixes are completed
history, not current failure totals. Retain the broader acceptance scopes:

| Remaining group | Work still needed |
|---|---|
| CTS-CFG, ResourceDiamonds/ResourcePrefixes/ClosedPrefixes | Generalize proven nested/divergent regions, shared entries, resource-dependent exits, invocation-mask-changing children and live-out restoration. Preserve the already implemented mask/capture/child-boundary rules. |
| ChildExits/ExitProofs/SharedArms/ExitChains/MemoryGuards | Support broader multi-exit, effectful and shared-region shapes beyond the current closed-region and dominance proofs. |
| TinyCompute/UpperBounds and general barriers | Support larger or unknown bounds and more general barrier/control-flow shapes without depending on small-loop unrolling. |
| EntryMasks and other archived reduced probes | Revalidate unresolved reduced reproducers against the current compiler before calling them current failures or designing another fix. |

Specific historical case counts and diagnoses belong in the CTS report.
Passing the original failures does not close general CFG correctness.

## What this document is

[Design.md](Design.md), [FeMeCPUDesign.md](FeMeCPUDesign.md),
[FeMeGraphicsDesign.md](FeMeGraphicsDesign.md),
[FeMeVulkanDesign.md](FeMeVulkanDesign.md) and
[FeMeWARPDesign.md](FeMeWARPDesign.md) define the implementation contracts.
This roadmap identifies remaining work and dependencies, not a second design
or a running investigation log.

Priorities are relative, not dates:

- **P0:** blocks correctness, a current claim, or reliable validation.
- **P1:** required for the selected project scope or a remaining milestone.
- **P2:** later breadth, performance or optional capability work.

An implementation can be complete within a documented subset while its wider
parent milestone remains open. Conversely, an old unstruck row or historical
failure count is not evidence that a later repair is unfinished.

### Current-container priorities

| Priority | Next work |
|---|---|
| P0 | Complete missing mandatory query entrypoints, address legal unsupported shader shapes within advertised scope, and refresh full CTS/offload evidence after the accumulated repairs. |
| P1 | General CFG/barrier correctness, remaining resource/retargeting breadth, shader/runtime capability consistency and continuous regression integration. |
| P1 | Scheduled optional graphics, sparse/protected-memory work and ray tracing, with features exposed only after behavioral verification. |
| P1 | Close the remaining W2 resource/binding/image contract before treating the application-local UMD as a general graphics adapter. |
| P2 | Native-backend breadth, performance tuning and explicitly deferred capabilities. |

Old ENV5-ENV7 setup/triage rows are folded into these groups and the CTS
follow-up above. Their pre-repair counts are not a current backlog.

### The two tracks

The **compiler/retargeting track** covers import, canonical IR, export and
CPU/native-target execution. The **graphics/API track** consumes that shared
machinery through stage compilation, software graphics, Vulkan and the
application-local WARP-compatible UMD.

Keep shared engine work single-tracked. Vulkan and Direct3D need independent
API-semantic and conformance evidence; neither substitutes for the other.

### Completed milestone groups

| Group | Implemented foundation; detailed history is no longer repeated here |
|---|---|
| R1-R12 scoped compiler/tooling work | Driver diagnostics/format registry, importer/exporter wiring, optimization, CPU/resource preparation, CLI fixtures and fuzz target wiring. Residual backend/CPU breadth remains below. |
| R13/R14 scoped wiring | Existing retargeting and execution paths, including CPU/AArch64 and tested DXIL/optimization combinations. Native GPU breadth and resourceful SPIR-V round-trip execution remain separate. |
| R23/R24 and CPU repairs | Divergent groupshared addressing, aggregate/vector handling, mask/capture fixes and supported barrier continuations. General CFGs and branch-arm spill shapes remain open. |
| G0-G4, R25-R33 scoped graphics foundations | Reflection/linkage, canonical stage operations, stage wrappers, shared images/resources, renderer/fixtures and software rasterization. |
| R34/R35 and completed H-series repairs | Working tessellation, geometry, mesh/task and transform-feedback paths, plus verified format, interpolation, pipeline and draw/query repairs. Remaining capability breadth is listed below. |
| C/D/E/F scoped Vulkan work | Runtime objects, synchronization, copies, queries, pipelines and implemented promoted features. Mandatory query omissions and qualification remain distinct. |
| J1(a), K7(a)/K8 and recent CTS feature work | Ordinary bound-buffer addresses, mandatory nearest 8-bit 4:2:0 YCbCr, narrow buffer storage/arithmetic, image robustness, memory-model/device scope and float-controls2. |
| L/ENV repair and setup history | Completed import, arithmetic, resource, CFG, offload setup and CTS triage substeps. Current residuals are grouped by capability rather than session number. |
| W0/W1 | Owned stock-runtime device, compiler-backed compute/buffer execution, kernel-ordered submissions, fences, replay and retained lifetime/teardown. |

## Part 1: Gap inventory

### 1.1 Core library plumbing

Diagnostics, format registry/export interfaces and the implemented driver
thread-safety work are complete foundations. Remaining work is eager MLIR
dialect registration and the planned C API (R15). Do not reschedule the old
missing-`Context`-diagnostics work.

### 1.2 SPIR-V

The CPU path handles real Vulkan modules, buffer layouts, stage IO,
image/sampler operations and many previously missing instructions.
Uniform buffers, structured fields, gradient/depth-comparison sampling and
gather are not universally unimplemented.

Remaining work is broader legal instruction/type/resource coverage and
resourceful retargeting, with current restrictions rather than old importer
failure stories as the starting point. CubeArray comparison gather (L95)
and volatile image operands are explicit residuals.

### 1.3 DXIL

Implemented raising includes samplers, SampleBias/Grad/Cmp, raw loads/stores,
buffer atomics/counters and mip/sample-count queries.

Broaden normalized/packed resource element types, gather, and unsupported
status/aggregate/sparse access shapes. Preserve supported metadata and
resource contracts through export and non-CPU retargeting (R13/R30).

### 1.4 DXBC / `dxsa`

Native FXC containers execute through the CPU path; thread dimensions and
groupshared translation have end-to-end coverage.

Complete translator and BinaryWriter breadth for remaining declarations,
control flow, resources, queries, atomics/counters, doubles and subroutines.
An import-only fixture does not establish translation or execution.
This does not schedule DXIL-to-DXBC or SPIR-V-to-DXBC retargeting.

### 1.5 Retargeting

| Remaining work | Scope |
|---|---|
| R13: SPIR-V-to-DXIL breadth | Move beyond flat buffer accesses and the supported index builtins; handle resource element-field and richer resource/semantic shapes. |
| R13: native targets | Usable end-to-end PTX emission and broader AMDGPU/NVPTX resource/intrinsic lowering, with execution evidence where a target is available. |
| R38: execute after SPIR-V round trip | Add resourceful execute-after-export/import coverage. Revalidate any failure first: opcode 83 is `OpCopyObject`, already implemented and tested, not an outstanding `OpAccessChain` importer blocker. |

### 1.6 CPU target

Divergent aggregates, vector-condition selects, nested groupshared GEPs and
supported merge-PHI barrier continuations are implemented.

| Remaining work | Acceptance |
|---|---|
| CTS-CFG / R15 / L116 | Broader nested/divergent CFG, reconvergence, discard and resource-dependent loop support with independent normal/reference results. |
| Aggregate and barrier breadth | Support currently rejected aggregate producers and branch-arm barrier spills; broaden continuation storage beyond fixed private allocations where required. |
| R15 / L91: performance | Bound SIMD code-generation growth, measure wide-wave/large-kernel compile and execution cost, and specialize gather/scatter where beneficial. |
| Memory-scope policy | Refine Device/All scope handling where useful; stronger current synchronization is not itself a missing memory-model feature. |
| Public interface | Finish the planned C API and remaining resource/performance contracts without reopening implemented dispatch pooling or driver safety. |

### 1.7 Robustness

Importer/CFG/pipeline-cache fuzz wiring and seed gates exist. Remaining work
is sustained parser-specific fuzzing, sanitizer execution/automation,
allocation/exhaustion and malformed-input coverage. Wiring a fuzzer does not
prove sanitizer cleanliness or complete failure-path coverage.

### 1.8 Graphics core and the CPU stage ABI

These components exist. Remaining work extends supported shapes and API
semantics rather than building the graphics engine from scratch.

#### 1.8.1 Compute-track prerequisites the graphics design depends on

Resource binding, root constants, dispatch ownership/pooling and stage
artifact metadata are implemented prerequisites. Continue the CPU/CFG and
resource breadth in §§1.2-1.7; do not duplicate them as graphics tasks.

#### 1.8.2 Core reflection and canonical graphics IR (G0)

Signature reflection, canonical stage operations and location-based
cross-stage linkage are implemented. Broader interface/type consistency,
especially optional wide stage IO and retargeting, remains coverage work.

#### 1.8.3 CPU stage compilation (G1)

Stage wrappers, quad/derivative machinery and execution/store-mask separation
exist. Extend unsupported shapes through the shared CPU milestones.
Optional float64 stage IO (L98(b)) and broader stage-specific subgroup
coverage must not be inferred from narrower working paths.

#### 1.8.4 Images, samplers, and formats (G2)

Shared resource/image/sampler machinery, mip/layer views, format decoding and
mandatory planar YCbCr sampling are implemented.

Remaining breadth includes ASTC HDR consumption, additional YCbCr formats
and filters/binding shapes, CubeArray comparison gather, and independently
verified format/view/sample combinations. Distinguish an existing decoder
from a complete copy/view/sampling path.

#### 1.8.5 Software graphics and ray executors (G3–G8)

Rasterization, output merge/MSAA, tessellation, geometry, mesh/task and
transform-feedback execution have scoped implementation and tests.
Preserve those completions while extending remaining profile breadth.

The shared acceleration-structure and traversal engine (`FeMeRayTracing`,
RT-D1) backs both the D3D12 ray path and the Vulkan ray extensions (J3-J8),
both exposed by default.

### 1.9 Vulkan runtime

The ICD has real object ownership, memory/resources, recording/submission,
synchronization, queries, compute/graphics pipelines and supported WSI.
Feature state is recorded in
[Vulkan14FeatureInventory.md](Vulkan14FeatureInventory.md); extension
status/rough implementation sizes are in
[VulkanExtensionInventory.md](VulkanExtensionInventory.md). Extension size
estimates are not a schedule for every optional extension.

#### 1.9.1 The road to Vulkan conformance

| Remaining group | Priority |
|---|---|
| Mandatory entrypoints and truthful query results (K1/K2) | P0 |
| Legal unsupported shader/CFG/resource shapes and failure paths | P0 |
| Capability consistency, allocation/exhaustion, lifetime and LLVM/loader coexistence breadth (C-series) | P1 |
| Fresh complete supported-corpus evidence and qualification (V9) | P0 for a conformance claim |

Existing loader/coexistence clients and tests are implemented; broader
platform/consumer coverage remains. Historical crashes and failure totals
must be revalidated, not repeated as current measurements.

#### 1.9.2 The road to Vulkan 1.4 conformance

The scoped modern command/feature work in D/E/F is implemented; all 21
inventoried Vulkan 1.4 fields are true. That does not prove every inherited
mandatory entrypoint, every supported execution path or full conformance.
The remaining cross-version/API/validation work is listed in C/H/J/K/V9.

#### 1.9.3 Framing decision this breakdown does not get to skip

The project target includes Vulkan 1.4 graphics and ray tracing. Optional
features may legally remain false; scheduled optional groups are explicit
project scope, not automatically mandatory for every Vulkan 1.4 submission.

Keep the development ICD's truthful zero conformance version until
qualification. Missing functionality, optional unsupported capabilities and
certification evidence are three different states.

#### 1.9.4 Closing the Vulkan 1.3 mandatory floor (E-series)

**Completed group:** supported synchronization/dynamic rendering,
image robustness and other scoped E-series implementation/query work.
The inventory records 14/15 supported 1.3 fields.

The one optional false field is `textureCompressionASTC_HDR`. Retain its
implementation/verification follow-up; do not describe the implemented
inline-uniform-block base (including update-after-bind, advertised with
descriptor indexing under J2/K5) or robust image access as missing.

#### 1.9.5 Closing the Vulkan 1.4 mandatory floor (F-series)

**Completed group:** the inventoried F-series feature work, including
float-controls2 and its numerical/resource-lowering repairs. All 21
inventoried 1.4 fields advertise support. Earlier "not advertised" handoffs
are superseded; general validation and qualification remain open elsewhere.

#### 1.9.6 Cross-cutting tasks, not gated on any single E/F/H/J row

G2/G2(b) continuous CTS integration remains open even though the runner and
baselines exist. G3/G5 targeted before/after measurement and evidence refresh
are ongoing validation discipline, not unfinished feature engines.

Every capability change needs reachable-family coverage, retained controls,
correct ICD identity and separately recorded unsupported outcomes.
Never derive a new full-run result by subtracting targeted repairs.

#### 1.9.7 Closing the graphics conformance surface (H-series)

**Completed group:** the numerous scoped H-series pipeline, format,
interpolation, draw/query and stage repairs. H36's dynamic-topology
restart rejection and H50's synthesized-layout omission are fixed.
H58-H60 storage-format substeps are complete. H37's old transform-feedback
failure count is superseded by passing complete reachable non-fuzz coverage
and separate fuzz repairs.

| Remaining item | Work |
|---|---|
| H33: profile breadth | Independently cover additional format/view/sample and graphics-profile combinations; keep advertised format capabilities consistent with execution. |
| Pipeline-library follow-up | Preserve rendering extension chains during linking and validate broader linkage/state combinations; the completed H50 layout fix is not this separate obligation. |
| H41: shader objects | Implement the shader-object API/compiler/runtime contract, not just pipeline equivalents. |
| H42: fragment shading rate | Implement and verify the scheduled shading-rate semantics. |
| H43: fragment interlock | Implement and prove interlock ordering and side-effect behavior. |
| H44: fragment barycentrics | Implement the scheduled barycentric shader interface and execution. |
| H45: conditional rendering | Implement and verify conditional command execution/lifetime. |
| H46: sparse resources | Residency/binding model, accesses, copies, queue integration and independent sparse correctness evidence. |
| H47: protected memory | Establish a meaningful CPU protection/queue/memory boundary and prove its semantics before exposing support. |
| H173(e): point size | Optional tessellation/geometry point-size support remains false; `_ptsz` skips are expected, not reopened stream-output defects. |

Subgroups currently advertise compute and fragment support, not vertex.
Do not treat vertex subgroup breadth as already exposed.
H61 is an unresolved historical calling-convention reproducer to revalidate,
not evidence of a current whole-group abort.

#### 1.9.8 Ray tracing (J-series)

Ordinary bound-buffer addresses are complete under J1(a). Capture/replay and
multi-device address support remain false. Graphics pipeline libraries exist;
ray-linked libraries are a different remaining contract.

**Completed:** J2/K5 descriptor indexing. `VK_EXT_descriptor_indexing`, every
descriptor-indexing feature bit (including the optional input-attachment
non-uniform and uniform-buffer update-after-bind bits) and Vulkan 1.2
`descriptorIndexing` are advertised; non-uniform indices are lowered per lane
by `WaveUniformity`/`SIMDize` without needing `NonUniform` decoration support.
Only the `*NonUniformIndexingNative`/`quadDivergentImplicitLod` properties stay
false (emulated, not native).

| Remaining item | Work |
|---|---|
| J1(b) | Ray build-input/device-address contract done: a per-device registry resolves addresses only inside live, bound, addressable buffers and validated acceleration structures (FeMeVulkanDesign.md "Device addresses"). The shader binding table and indirect trace arguments resolve through the same registry. Remaining: address stability for future sparse rebinding. |
| J3 | Complete and advertised by default (FeMeVulkanDesign.md "Deferred host operations"); deferred ray-pipeline creation uses it. |
| J4 / R36 | Shared-engine half done (RT-D1: `FeMeRayTracing` provides the canonical blob, prebuild/build/refit/clone/compact/serialize and ray-query/trace traversal; see FeMeGraphicsDesign.md "Acceleration structures and ray execution"). Vulkan API half complete and advertised by default: objects, device/indirect/host build and update, copy/compact/serialize/deserialize with the specification's serialization header, all four property queries, compatibility, acceleration-structure descriptors, vertex-format feature bits and a fuzzer over build inputs (FeMeVulkanDesign.md "Acceleration structures"). J5/J6 consume the structures and the shader-visible CTS groups pass (VulkanCTSReport.md "Ray tracing"). Not implemented (features left false): capture/replay and sparse-backed structures. |
| J5 | Complete, advertised by default: SPIR-V ray queries in compute, every graphics stage and the ray stages; `dEQP-VK.ray_query.*` has no Fail/crash/timeout (FeMeVulkanDesign.md "Ray queries and ray tracing stages"). Not implemented: opacity micromaps (separate extension). |
| J6 / R37 | Complete, advertised by default: every ray stage and group type, pipelines, SBT resolution, direct/indirect traces, recursion limits; `dEQP-VK.ray_tracing_pipeline.*` has no Fail/crash/timeout (FeMeVulkanDesign.md "Ray tracing pipelines"). Not implemented (left false or separate extensions): shader-group-handle capture/replay, invocation reorder. |
| J7 | Complete, advertised by default: `VK_KHR_pipeline_library` ray libraries (handles stay valid across linking), deferred creation and `VK_KHR_ray_tracing_maintenance1` (indirect2 traces, query types, cull mask). Not implemented: `VK_KHR_pipeline_library_group_handles` (separate extension). |
| J8 | Position fetch complete and advertised by default (`VK_KHR_ray_tracing_position_fetch`, ray queries and hit stages). Out of J8 scope: dependent ray-extension breadth (opacity micromaps, linear swept spheres, device-address commands). |

Completed ray schema/test infrastructure is not completion of these APIs.

#### 1.9.9 What "full Vulkan 1.4 conformance" is done against

Run the applicable current CTS revision against the actual FeMe ICD and
publish complete per-case outcomes. Passing targeted repairs, native tests
or the mandatory-feature diagnostic is not qualification.

Keep unsupported optional cases separate from failures, retain timeout/
device-loss evidence, and verify default-policy infinite recovery separately
from explicitly budgeted finite workloads. V9 remains open until the
independent qualification requirements are satisfied.

#### 1.9.10 The 1.1/1.2 floor this ICD skipped (K-series)

**Completed group:** ordinary narrow buffer storage, Float16/Int8 arithmetic,
buffer addresses, ordinary memory-model/device scope, image-format-properties2
and mandatory YCbCr commands/sampling. Device-group enumeration and peer-memory
queries also exist; do not reschedule them as missing.

| Remaining item | Work |
|---|---|
| K1/K2: mandatory queries | `vkGetPhysicalDeviceSparseImageFormatProperties2`, `vkGetPhysicalDeviceExternalBufferProperties`, `vkGetPhysicalDeviceExternalFenceProperties` and `vkGetPhysicalDeviceExternalSemaphoreProperties`, including truthful unsupported results and chain handling. |
| K4: optional widths | Narrow push constants, int64 atomics and remaining int64/float64 shader coverage, including wide stage IO; do not reopen implemented Float16/Int8 or 8-/16-bit ordinary buffer storage. |
| K7(b) | Additional YCbCr formats, filtering/chroma locations, disjoint/array and other binding/view shapes. Mandatory nearest two-/three-plane 8-bit 4:2:0 is complete under K7(a). |
| K9 | Optional availability/visibility chains; `VolatileTexel` is separately tracked by CTS-MemoryModel-VolatileImages. Protected memory is owned by H47. |

These mandatory core query obligations do not schedule multi-device
execution, external-handle import/export or cross-driver sharing.

### 1.10 Direct3D software adapter

[WARPRoadmap.md](WARPRoadmap.md) owns the current W-series status;
[FeMeWARPDesign.md](FeMeWARPDesign.md) owns the product contract.

**W0/W1 are complete.** The application-local UMD uses stock D3D12/DXGI,
Microsoft's WARP identity and existing unmodified kernel services. It has
compiler-backed compute/buffer execution, ordered submissions, fences,
replay and retained teardown. Shared compiler/graphics machinery and a
bounded native runtime exist; "no Direct3D frontend exists" is obsolete.

| Remaining group | Scope |
|---|---|
| W2 | Finish general resource/root-signature/descriptor/image/sampler coverage and closure evidence beyond the implemented finite heaps, views, formats, aliases and copies. |
| W3 | Conventional graphics and its independent Direct3D raster/output-merge/MSAA/stream-output/tessellation/geometry semantics. |
| W4 | Mesh/amplification and remaining Feature Level 12_2 raster/resource/binding requirements. |
| W5 | DXR 1.1 state objects, shader tables, queries/continuations and remaining FL 12_2 closure over the shared ray engine. |
| W6 | Presentation/interoperability, enhanced barriers and D3D11-on-12 evaluation; later capabilities need their own scope decisions. |
| W7 | Exact-profile runtime/conformance and applicable HLK/qualification evidence. Source availability or stock-WARP results do not establish FeMe qualification. |

Keep the shared extraction/regression gates under WS0-WS3 and the feature
engines under G/H/J; do not create duplicate engine roadmaps.

#### 1.10.1 The equivalent conformance scope

Full Feature Level 12_2 is the goal, not the current advertised blanket
capability. Validate Direct3D independently. Vulkan remains a regression
consumer during bring-up but does not replace runtime or HLK evidence.
Application-local headless bring-up is distinct from installed-adapter,
signing/kernel/display deployment.

### 1.11 HLSL conformance via offload-test-suite

**Completed group:** the large L-series setup, import/arithmetic/resource/CFG
repair and measurement histories. Do not perpetuate old unexpected-failure
counts, disabled traversal experiments or completed Modf/call/gather fixes.

Latest retained independent baselines, not rerun for this documentation audit:

| Suite | Pass | XFAIL | Unsupported | Unexpected failures |
|---|---:|---:|---:|---:|
| DXC HLSL | 505 | 27 | 275 | 0 |
| Clang HLSL | 392 | 136 | 271 | 0 |

Expected failures and skips remain coverage debt, not implemented
functionality. [Development.md](Development.md) and
[the harness patches](../offload-test-suite-patches/README.md) describe setup.

| Remaining work | Owner |
|---|---|
| General CFG and bounded wide-wave code generation | CTS-CFG / L116 / L91 / R15 |
| CubeArray comparison gather; optional float64 stage IO | L95 / L98(b) |
| Remaining instruction/resource/retargeting shapes | §§1.2-1.5 |
| Upstream external harness patches and refresh independent suite/expected-failure evidence after changes | Offload upkeep |
| Revalidate archived unconfirmed failures before designing fixes | CTS/offload evidence refresh, not historical counts |

## Part 2: End-to-end testing roadmap

### 2.1 What exists today

Unit/lit tests, CLI translation, hand-written IR and real HLSL CPU execution,
normal/reference/AOT comparisons, native FXC execution, graphics fixtures,
Vulkan loader/coexistence clients and configured lavapipe differential tests
exist. Fuzz targets and seed gates exist. These are implemented foundations,
not pending infrastructure prerequisites.

### 2.2 The axes not yet covered

Broaden the matrix instead of claiming an entire existing axis is untested:
frontend/retarget combinations, resource kinds/layouts, wave widths,
structured and unstructured CFG, JIT/AOT/reference, graphics stages, formats
and API consumers.

Structured 12-/16-/20-byte records and dynamic/short CBVs already execute;
DXBC execution already exists. Unstructured seeds are still reference-only
in the differential harness, so general normal/reference comparison remains.

### 2.3 The interesting cases to add

| Remaining corpus work | Acceptance |
|---|---|
| Nested-divergence/control-flow workloads | Independent normal/reference results for broader legal loops, exits, reconvergence and barrier shapes. |
| Wave-dependent expectations | Correct expected results across supported wave configurations, not a fixed-width oracle. |
| Real multi-bucket histogram/tree reduction | Multiple buckets/tree levels and meaningful contention; the existing one-counter histogram is not this workload. |
| Tiled matrix workloads | Resource, groupshared, synchronization and numeric checks across layouts and sizes. |
| Resourceful SPIR-V round-trip execution | Execute exported/reimported modules; preserve resource/semantic information and classify actual failures before fixing them. |

### 2.4 Test infrastructure prerequisites

Maintain reproducible compiler/CTS/harness revisions, correct ICD selection,
independent suite execution, stable normal/reference/AOT comparison and
expected-failure accounting. Integrate existing runners into continuous
regression/CI; expand backend/platform configurations rather than merely
adding syntax-only tests.

### 2.5 Corpus discipline

Prefer small textual/reducible fixtures and independent expected values.
Separate legal unsupported features from regressions, crashes, hangs and
unexpected passes. Keep original logs distinct from retries and update
dated baseline evidence instead of accumulating stale roadmap counts.

### 2.6 Testing the graphics and API runtime track

#### 2.6.1 Infrastructure prerequisites

**Completed group:** `feme-render`, textual scene/image fixtures, actual
draw tests, Vulkan loader/coexistence clients, and differential configurations.

Remaining infrastructure includes real tile-order/scalar-reference rendering
comparisons: `feme-render`'s tile-order/reference controls remain placeholders.
Worker-count determinism already has byte-identical 1/8/64-worker coverage;
do not describe it as wholly untested.

#### 2.6.2 Layers

Keep independent frontend/conversion, CPU pass/runtime helper,
fixed-function executor and API-client tests. Broaden their format,
stage, resource/lifetime and failure-path coverage. A passing API smoke test
does not replace lower-layer semantic tests.

#### 2.6.3 Metamorphic properties

Extend scalar/normal, JIT/AOT, tile order, worker count, equivalent
formats/layouts and API-consumer comparisons where semantics permit.
Preserve existing worker determinism checks and add genuinely independent
oracles rather than comparing two paths sharing the same bug.

#### 2.6.4 Fuzzing and sanitizers

Expand parser-specific, CFG, resource/layout and pipeline-cache campaigns;
run sanitizer and exhaustion/lifetime configurations with bounded,
reproducible inputs. Existing fuzzer wiring/seed passes do not close these
campaigns or establish malformed-input safety.

## Part 3: Suggested sequencing

### 3.1 Compute and retargeting track

R1-R12 and the scoped R13/R14 foundations are summarized above.
Continue R13 native/resourceful retargeting and R15 CPU/resource/C API work,
with current unsupported shapes and differential corpus gaps as the inputs.
Do not start from obsolete NumThreads, groupshared, sampler or opcode-83
blockers.

### 3.2 Graphics core and CPU stage track

R25-R35 scoped reflection, wrappers, resource, renderer and conventional/
tessellation/geometry/mesh foundations exist. R40's SPIR-V Component,
Centroid, Sample and PerPrimitiveEXT deserialization is complete.

Prioritize remaining legal graphics/resource correctness and supported
profile coverage, then scheduled optional H-series capabilities. Vulkan ray
tracing (R36/R37, J3-J8) and the shared acceleration-structure/traversal
engine (RT-D1) are done. R38 is
resourceful round-trip verification, not the old misidentified opcode
incompatibility.

### 3.3 API runtime tracks

For Vulkan, close K1/K2 mandatory query omissions and refresh full evidence
while completing the explicit H/J/K gaps. Preserve implemented V1-V6 and
the tessellation/geometry/mesh/WSI portions of V7/V8; V7/V8's wider capability
and ray scope remains. V9 qualification is independent.

For Direct3D, W0/W1 are complete; close W2 before general W3 graphics,
then W4/W5 FL 12_2/ray breadth and W6/W7 interoperability/qualification.
Shared engine work can proceed concurrently, but API-specific correctness
and deployment evidence must stay independent.

### 3.4 Documentation debt

**Completed group:** V6-V8 design content, renderer/scene/image fixture
documentation and DXIL texture/sampler type decisions are written.

Remaining upkeep is to update capability inventories, scoped design
deviations, external harness patches and dated evidence as implementation
changes. Keep this roadmap concise; do not add completed investigation
transcripts or new copies of the same shared-engine milestone.

## Part 4: Explicitly not scheduled

- MLIR `gpu`-dialect retargeting, source HLSL/GLSL frontends and standalone
  out-of-tree LLVM/MLIR builds.
- DXIL-to-DXBC and SPIR-V-to-DXBC retargeting.
- Vulkan video: a permanently excluded codec/session backend.
- Optional Vulkan multi-device execution, external-handle import/export,
  cross-driver sharing and cooperative vector capabilities: deferred,
  not implied by mandatory core query completion or labeled impossible.
  Cooperative matrices (`VK_KHR_cooperative_matrix`, maintenance1, bf16 and
  float8) are implemented (SM-D4; see "Cooperative matrices" in
  FeMeVulkanDesign.md). Their remaining optional breadth is not scheduled:
  workgroup scope, float8 accumulator combinations (blocked on a CTS
  tolerance), `VK_NV_cooperative_matrix2`, and robust buffer access.
- Work graphs: a separate persistent-node/backing-memory design, not mesh
  fanout or bounded ray continuations.
- A native Direct3D 11 DDI before evaluating D3D11-on-12.
- System WARP binary replacement or universal transparent adapter selection.
  The selected product is application-local and uses existing Windows
  runtime/kernel services; installed-adapter/display/qualification evidence
  is separate.

YCbCr is **not** wholly out of scope: the mandatory floor is complete and
K7(b) owns optional breadth. Sparse/protected memory and H41-H45 remain
explicit scheduled groups. Ray tracing, mesh, tessellation, geometry and WSI
must not return to the old compute-only non-goals.
