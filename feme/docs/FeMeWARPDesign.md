# FeMe Direct3D Software Adapter Design

## Status

The implementation now includes a portable, tested `FeMeDirect3D` plan library
for W1-W7 state normalization. Its 65 unit cases validate root signatures,
descriptor heaps, resource/subresource plans, barriers, graphics/blend/depth
state, advanced-graphics limits, DXR bounds, presentation contracts, and FL
12_2 capability gating, plus headless queue/wave/dispatch/copy/fence/object
plans, heap/residency/placed-resource/image-copy plans, draw/mesh dispatch,
viewport/scissor/IA layout, BLAS/TLAS
build policy, enhanced barriers and conformance release gating. It is
deliberately not itself a device implementation. A separate compiler-backed
application-local prototype now closes W0 and W1 with real stock-runtime
device creation, owned initialization/application shaders and pipelines,
KMD-backed buffers, typed queues/lists, asynchronous kernel-ordered compute
and copies, monitored fences, completed readback and pending teardown.
The W1 v1 inventory records the completed internal headless subset. W2 now
adds owned placed buffers, bounded aliases, whole-buffer alias barriers,
decreasing monitored fences, indirect dispatch with partial inline constants and multiple
root CBVs, inline constants, finite CBV/raw/structured descriptor tables and
R32_UINT/R32_SINT/R32_FLOAT typed buffer views, two/four-component R32 SRVs
and buffer-command predication, plus checked structured-UAV counters and bounded
uint append/consume, typed SRV component mappings and narrow/packed SRVs;
pitched buffer-footprint copies and single-plane linear texture storage with
mip/array subresource copies;
inventory v21
explicitly marks W2 in progress.
General bindings/resources, graphics, ray traversal,
presentation and conformance remain W2-W7 work.

This design defines a full-featured Direct3D 12 software adapter using FeMe's
CPU target as its shader execution engine. The completed adapter targets the
same reference, compatibility, testing, headless, and software-rendering use
cases for which applications select the Windows Advanced Rasterization
Platform (WARP). Its product baseline is complete feature level 12_2 behavior,
including conventional graphics, mesh shading, variable-rate shading, sampler
feedback, and DXR 1.1, plus separately reported post-12_2 capabilities where
the selected Windows runtime and DDI expose them.

This is not a compute adapter with graphics left as an optional extension.
Compute-only bring-up remains a useful implementation checkpoint, but every
public interface, ABI, resource model, and scheduling decision must be
compatible with the completed graphics, presentation, and ray-tracing driver.
The adapter reports only capabilities which have reached their required
behavioral and validation threshold; the implementation plan may be staged,
but the architecture and product contract are full-featured from the outset.

This document uses "WARP replacement" as shorthand for that role. The selected
product contract is a WARP-compatible, application-local UMD drop-in using
stock Windows D3D12/DXGI, Microsoft's WARP adapter identity, and the existing,
unmodified WARP kernel-mode driver. This decision closes W0(b); it does not
claim that arbitrary applications can transparently load FeMe through the
Windows-owned `D3D_DRIVER_TYPE_WARP`/`IDXGIFactory4::EnumWarpAdapter` paths.
The current probe demonstrates application-local routing into an owned UMD
under WARP identity, but the loading boundary is not a documented general
third-party provider registration mechanism. Device/resource feasibility and
owned headless compute are now proven; a complete adapter and broad runtime
compatibility remain W2-W7 work. The implementation and validation are now
VM-first, per the 2026-11-17 development-flow change. System WARP binaries are not replaced,
and no new kernel-mode driver is in scope. A separately implemented
D3D12/DXGI COM runtime is not selected.

The shader compiler and execution machinery described in
[FeMeCPUDesign.md](FeMeCPUDesign.md) already imports DXIL and executes compute
shaders. The work designed here is the Direct3D/DXGI runtime, a software
graphics pipeline, and the FeMe CPU-target changes required to execute all
Direct3D shader stages. Like the expanded Vulkan ICD in
[FeMeVulkanDesign.md](FeMeVulkanDesign.md), the design includes complete
resource and synchronization semantics, rasterization, texture sampling,
format conversion, depth/stencil, blending, advanced shader stages, ray
tracing, and presentation interoperability.
The API-neutral core, CPU stage ABI, image/sampler, and software-executor
portions of that work are factored into
[FeMeGraphicsDesign.md](FeMeGraphicsDesign.md); this document owns their
Direct3D mapping and Windows deployment.

### Implementation baseline (2026-11-05)

The local Direct3D source evaluation and concise W0-W7 status are recorded in
[WARPRoadmap.md](WARPRoadmap.md); detailed progress and evidence are in
[WARPImplementationLog.md](WARPImplementationLog.md). At this historical
checkpoint no Direct3D implementation milestone was complete; W0 and W1
have since closed as recorded above.
The original compute-only compiler baseline is no longer current:

- `feme::cpu::CompiledStage` supports compute, vertex, fragment, hull,
  patch-constant, domain, geometry, mesh, and task invocation. Reuse its
  prepared resource and stage ABIs rather than inventing a Direct3D variant.
- `StageArtifactInfo` uses artifact ABI version 14 and populated wave,
  workgroup, and groupshared reflection. Divergent groupshared indexing has
  lowering and regression coverage; remaining barrier and masking limitations
  must be assessed against individual shaders, not treated as blanket gaps.
- Image and sampler descriptors, CPU sampling helpers, and a substantial
  `FeMeGraphics` raster/tessellation/mesh executor already serve the Vulkan
  ICD. Some reusable image layout, decoding, descriptor preparation, and
  scheduling machinery still lives in `lib/Vulkan`; extracting that machinery
  is a prerequisite to sharing it with Direct3D.
- Root-constant lowering accepts one binding at any register/space, bounded
  arrays, and dynamic row indices for homogeneous 16-/32-/64-bit integer
  and floating-point rows. Components are bounded against their array
  element and supplied root bytes, with overflow-safe offset arithmetic.
  Opt-in `--root-signature-constants` now selects one visible inline
  parameter from a checked root plan and refuses to promote descriptor-backed
  CBVs. Its full span/register/space remain reflected even if no cbuffer
  reads survive, including resource-free and mixed-heap compilation.
  Before normalization it checks live declarations in the entry/direct
  helper graph for class, space, visibility and complete containment in one
  root binding; adjacent ranges cannot collectively cover an array.
  Preflight also requires raw/structured buffers for root SRV/UAV descriptors;
  typed buffers and textures require tables. Live original native heap
  handles require the matching resource/sampler direct-index root flag;
  heap accesses generated for traditional bound emulation do not.
  Native opcode 140 and legacy opcode 69 raw/structured stores now raise
  contiguous masks 3/7/15 into packed two/three/four-component i32/FP32
  operations through existing CPU vector helpers. Scalar behavior is
  preserved; sparse/dynamic/oversized masks, packed non-32-bit types and
  mixed active fields remain unraised. Native SM6.6 heap and SM6.0 bound
  compute tests pass normal waves 4/8, reference and ARM64 AOT-object
  paths with exact bits, preserved field strides/sub-offsets, divergent
  masks, five lanes, guards and two repeats. Three-component writes use
  12 bytes; partly out-of-bounds vectors commit no words. Legacy AOT uses
  an explicit physical heap, not new object-mode binding materialization.
  Packed loads also raise: opcode 139 uses contiguous masks 1/3/7/15,
  keeping explicit widths for partial uses; legacy opcode 68 infers width
  only from complete leading-component uses. Packed i32/FP32 widths
  two/three/four retain existing vector-helper bounds without narrowing
  scalar support. Sparse/isolated-later legacy uses, invalid masks/types
  and status/aggregate uses stay unraised. Native SM6.6/SM6.0 tests cover
  exact-bit `Load2`/`Load3`/`Load4` and structured uint4/float3 fields,
  divergent uses, guards, last-valid and all-zero partial/large-address
  reads, and two repeats across the same CPU modes. A separate tail
  descriptor avoids legacy source-width coalescing; general legacy partial/
  coalesced-width semantics remain unproven. This changes DXIL raising,
  not runtime/SPIR-V implementation, status handling, artifact ABI 8,
  argument layouts or owned-device support.
  Native FP32 breadth additionally checks float2/float3/float4 structured
  loads and stores at offset 4 with strides 12/16/20 in SM6.6 heap and
  SM6.0 bound compute shaders across the same CPU modes. Negative zero,
  signed subnormals/infinities/quiet-NaN payloads and adjacent values near
  one retain their bits in copies without arithmetic. Partial final
  vectors and invalid indices read all zero; partial/invalid writes leave
  inputs unchanged. Five lanes, divergent copies, 732 guarded output
  bytes and two repeats pass, including 12-byte float3 stores. This adds
  native CPU copy/bounds evidence, not general FP32 arithmetic conformance,
  broader legacy admission or owned-device execution.
  Native raw/structured i32 atomics also check add/and/or/xor, signed/
  unsigned min/max, exchange and successful/failed compare-exchange/store
  across the same SM6.6/SM6.0 CPU modes. Existing getpointer/atomicrmw/
  cmpxchg and CPU helpers retain stride 12 and field offsets 4/8.
  Five lanes own independently initialized state; exact old values,
  high bits, UINT_MAX + 1 wraparound, divergent increments, invalid-
  address zero/no-op behavior and guards pass twice. This adds native
  buffer evidence, not contention/memory-order/barrier conformance,
  typed/image/int64 atomic breadth, owned-device support or new descriptor
  materialization. Runtime/SPIR-V code and ABI remain unchanged.
  Native typed R32_SINT/R32_UINT atomics additionally check all nine
  binary operations across the two formats, successful/failed compare-
  exchange/store, exact old values, wraparound, divergent increments and
  element-index bounds across the same CPU modes. Modern scalar/legacy
  atomic-only four-component fallback handles retain signedness; atomic
  exchange initializes lane-owned state. Guarded 28-byte state/464-byte
  output words pass twice. Legacy width inference is unchanged. This is not
  contention/order/barrier, other-format/image/int64 atomic or owned-
  device closure; runtime/SPIR-V code and ABI remain unchanged.
  Separate public stock-runtime controls now reuse both native shader
  sources in SM5.1 DXBC and original SM6.0 DXIL on direct and compute
  queues. Independent scalar oracles verify exact old values and final
  raw/structured/R32 signed/unsigned states, bounded nonzero views, null
  replacement, post-record descriptor copies, heap rebinding, complete
  allocation guards, unchanged uploads and three-submit replay.
  Held owned controls release list/allocator/root/PSO definitions as
  retention hardening; reference cases retain them, and both routes retain
  resources and shader-visible heaps. This adds owned public evidence for
  lane-owned 32-bit atomics, not contention/order/barrier or full W2 closure.
  Additional public controls now dispatch two five-thread groups contending
  on the same raw/structured/R32 signed/unsigned destinations. A memoized
  scalar history search checks every old result and final word independently
  for each address, retaining both lane subset and exchange/CAS value.
  Impossible traces must reject; validated nondeterministic words still
  participate in full-allocation guard checks. This covers cross-group atomic
  serialization, not cross-address publication or memory-barrier semantics.
  Separate publication controls use two isolated five-thread groups and three
  uniform AllMemoryBarrierWithGroupSync points. Buffer and groupshared neighbor
  reads cross the four-lane wave boundary, complete before overwrite, and
  publish dependent payloads. Independent scalar oracles check both rounds,
  group isolation and final storage, including shared publication with null
  UAVs, while retaining the same descriptor, guard and lifetime controls.
  Legacy DXBC conversion emits a two-result unsigned divide for neighbor
  remainder. Raising preserves its named aggregate and guards LLVM division
  before selecting UINT_MAX quotient/remainder for a zero divisor. This is
  not general divergent-barrier or device-wide publication acceptance.
  Full-mask typed-store raising now closes the scalar-store gap found
  by that probe. Mask-15 i32/FP32 payloads through narrower handles
  retain all four channels in canonical vector stores, avoiding scalar
  helpers' 0/0/1 fills on wide descriptors. Handle width/signedness remain.
  Native SM6.6/SM6.0 scalar SINT/UINT/FP32 assignments pass R32/RGBA32
  cases across the same CPU modes, checking all broadcast channels,
  exact bits, divergent stores, invalid indices, texel guards and two
  repeats. Invalid/nonmatching partial masks, mixed types and non-32-bit
  promotion stay unraised. This adds native CPU store evidence, not
  general typed or owned-device closure; runtime/SPIR-V code, loads/
  status, atomics and ABI are unchanged.
  Native four-component typed loads now check SDK DXC SM6.6/SM6.0
  SINT/UINT/FP32 SRV/UAV shaders on nine R32/RGB32/RGBA32 formats across
  the same CPU modes. Valid R32 zero-G/B/one-alpha defaults and RGB32's
  real 12-byte stride/alpha one differ from all-zero incomplete/invalid
  loads, including alpha. Exact bits, valid-end accesses,
  divergent use, all input/output words, guards and two repeats pass.
  Distinct SRV/UAV data proves namespace separation; legacy AOT supplies
  physical heaps ordered by space/register/namespace. This is bounded
  shared CPU load/bounds evidence, not D3D12 view construction or general
  typed/owned-device closure; admission, status, runtime/SPIR-V code
  and ABI remain unchanged.
  Native scalar/vector-two typed loads additionally execute SDK DXC
  SM6.6/SM6.0 SINT/UINT/FP32 SRV/UAV shaders on matched R32/RG32
  formats and wider RGB32 descriptors at both widths across the same CPU
  modes. Modern properties/legacy uses recover narrow handles; existing
  helpers retain exact bits and RGB32's physical 12-byte stride.
  Incomplete RG32/RGB32 elements return zero; RGB32 missing Z is invalid
  even when R/G fit. Upper/negative bounds,
  namespace separation, valid-end accesses, divergence, all input/output
  words, guards and two repeats pass. AOT uses space/register/namespace-
  ordered physical heaps. This adds narrow CPU evidence, not D3D12 view
  construction or general typed/owned-device closure; admission, status,
  runtime/SPIR-V code and ABI remain unchanged.
  Typed-buffer opcode-72 field-zero dimensions now raise to
  `llvm.dx.resource.getdimensions.x` and lower to the existing CPU typed
  element-count helper. Complete physical texels are counted from descriptor
  byte size/format, not shader width. Unused/zero mip operands are accepted;
  other fields, aggregate uses and meaningful mips remain unraised.
  Native SDK DXC SM6.6/SM6.0 SINT/UINT/FP32
  SRV/UAV queries pass RGB32 and mixed R32/RG32/RGBA32 layouts across
  the same CPU modes, including partial/too-short views, namespaces,
  divergence, guards and repeats. Runtime/SPIR-V code, ABI 8 and argument
  layouts remain unchanged; no stores, advertisements, descriptor
  materialization or owned-device closure are added.
  Byte-address field-zero queries now also raise/lower to the existing raw
  metadata helper with stride one/prefix zero, returning bytes rather than
  DWORDs or structured elements. Native SDK DXC SM6.6/SM6.0 SRV/UAV
  queries pass namespaces, divergence, output query/store coexistence,
  guards and repeats across the same CPU modes. Odd-byte counts,
  metadata-only access and inactive/unbound/bounds zeros have runtime
  tests. Buffer xy fields remain unsupported.
  Runtime/SPIR-V code, ABI 8 and argument layouts remain unchanged;
  no advertisements, descriptor materialization or owned-device closure.
  Structured field-zero element counts now also raise/lower to the raw
  metadata helper with the handle's declared structure size as stride and
  prefix zero. DXC's constant HLSL stride result is preserved, not treated
  as a second DXIL dimension field. Native SM6.6/SM6.0 SRV/UAV queries
  pass 12/20-byte strides, partial/too-short views, namespaces, divergence,
  guards and repeats across the same CPU modes. Buffer xy fields and
  meaningful mips remain unsupported. Runtime/SPIR-V code, ABI 8 and
  argument layouts remain unchanged; this adds no descriptor materialization,
  advertisements or owned-device/conformance closure.
  Plain 2D heap-backed texture scalar/pair dimensions now lower to the
  existing CPU metadata width/height helper in any stage, without sampler
  or derivatives. FP32/i32 scalar/vector SRV/UAV queries pass native SDK
  DXC SM6.6 in waves 4/8, reference and ARM64 AOT, including width-only,
  height-only and paired results, a three-mip base extent, divergent/
  unbound indices, query/load coexistence, all words, guards and repeats.
  Sampled plain 2D explicit mips/counts use the separate path below.
  Non-32-bit declarations, aggregate
  uses and bound/static images remain outside this CPU path.
  Runtime/SPIR-V code, ABI 8 and layouts remain unchanged; this adds no
  descriptor materialization, advertisements or owned-device closure.
  Heap-backed 1D/array dimensions now share admission/lowering eligibility
  through existing metadata helpers with literal mip zero, no sampler or
  derivatives. Plain 1D accepts scalar width; array 1D accepts width or
  width/layer count. Native SDK DXC SM6.6 FP32/i32 SRV/UAV queries
  pass waves 4/8, reference and ARM64 AOT, including three-mip base
  widths, distinct layer counts, divergent/unbound indices, query/load
  coexistence, all words, guards and repeats. Portable fragment tests
  verify layer-derived loads and idempotence; plain 1D base-pair queries
  remain rejected. Explicit queries use the path below. Runtime/SPIR-V code, ABI 8 and
  layouts remain unchanged; no bound/static images, advertisements or
  owned-device closure are added.
  Sampled plain 2D explicit dimensions now preserve live i32 mips and total
  mip counts through `getdimensions.levels.xy`, symmetric LLVM forward/
  DXIL reverse lowering and shared CPU metadata helpers in any stage.
  Native SDK DXC SM6.6 passes waves 4/8, reference and ARM64 AOT for
  three valid mip extents, fixed counts, divergent/unbound indices,
  query-derived exact integer loads, all words, guards and repeats.
  Count-unused queries also execute. Writable/unsupported-shape/undefined-mip
  canonical forms reject; depth/aggregate uses remain unraised. Helper
  clamping is unchanged, with no native out-of-range-mip claim.
  Runtime/SPIR-V code, ABI 8 and layouts remain unchanged; no bound/
  static images, advertisements or owned-device closure are added.
  Sampled 1D-array explicit dimensions now use the same three-component
  intrinsic, preserving width/layers/count and the live mip. CPU lowering
  selects the existing 1D-array size helper plus shared total-level helper.
  Native SDK DXC SM6.6 passes waves 4/8, reference and ARM64 AOT for
  widths 7/3/1, two layers/three mips and widths 5/2, three layers/two
  mips, including exact query-derived SINT loads, divergent/unbound indices,
  skipped stores, every word, guards and repeats. Count-unused queries also
  execute. Writable explicit queries remain unsupported.
  Only valid mips are measured; helper clamping, runtime/SPIR-V code,
  ABI 8, layouts and advertisements are unchanged. No bound/static
  images or owned-device/conformance closure is added.
  Sampled plain 1D explicit dimensions now use `getdimensions.levels.x`,
  mapping width/count DXIL fields 0/3 to vector elements 0/1 through
  symmetric LLVM forward lowering and FeMe raising. Heap-backed FP32/i32
  CPU queries with defined i32 mips reuse existing 1D size/level metadata
  helpers without samplers or derivatives in any stage. Native SM6.6
  covers widths 7/3/1 with three mips and widths 5/2 with two mips,
  query-derived exact SINT loads, divergent/unbound indices, skipped stores,
  every word, guards and repeats in waves 4/8, reference and ARM64 AOT.
  Count-unused queries execute. Writable/undefined-mip and mismatched-shape
  canonical queries reject; base 1D pairs remain unsupported. Only valid
  native mips are measured; helper clamping, runtime/SPIR-V code, ABI 8,
  layouts and advertisements remain unchanged. No owned-device closure.
  Heap-backed sampled plain-cube FP32/i32 dimensions now accept base
  scalar/pair and explicit width/height/mip-count queries through existing
  2D size-at-LOD and total-level helpers. Raising preserves live mips and
  DXIL field-3 counts through `getdimensions.levels.xy`; existing LLVM
  forward lowering is reused. Queries need no sampler or derivatives in
  any stage. Native SM6.6 passes waves 4/8, reference and ARM64 AOT
  without a sampler heap and with query-derived explicit-LOD sampling,
  covering base 4x4, three valid face extents, distinct counts, divergence/
  unbound zeros, skipped stores, all words, guards and repeats. Writable
  cubes and undefined-mip canonical forms reject. Only valid
  native mips are measured; helper clamping, runtime/SPIR-V code, ABI 8,
  layouts and advertisements remain unchanged. No owned-device closure.
  Heap-backed FP32/i32 2D-array dimensions now accept base scalar/pair/
  triple SRV/UAV queries and sampled explicit width/height/layers/mip-count
  queries. New xyz/levels.xyz intrinsic forms preserve DXIL fields 0/1/2/3
  through symmetric LLVM forward lowering and FeMe raising. CPU lowering
  reuses existing array size/level metadata helpers in any stage without
  sampler/derivatives. Layers stay fixed as mip extents shrink. Native
  SM6.6 passes waves 4/8, reference and ARM64 AOT for base/explicit
  sampled and base writable queries, exact query-derived SINT loads,
  divergence/unbound zeros, skipped stores, all words, guards and repeats.
  Writable explicit, undefined-mip and mismatched-shape canonical queries
  reject; MS dimensions use the separate path below. Only valid native
  mips are measured; helper clamping, runtime/SPIR-V code, ABI 8, layouts
  and advertisements are unchanged. No owned-device closure is established.
  Heap-backed FP32/i32 3D dimensions accept base x/xy/xyz SRV/UAV queries
  and sampled levels.xyz with defined i32 mips. Existing intrinsic forms
  preserve width/height/depth and a separate total mip count; existing 3D
  size-at-LOD and shared level helpers need no sampler/derivatives in any
  stage. Depth shrinks with mip, unlike fixed array layers. Native SM6.6
  passes waves 4/8, reference and ARM64 AOT, each repeated twice,
  checking all 916 bytes, exact query-derived SINT loads, divergent/
  unbound indices, skipped stores and guards. Writable explicit, undefined-
  mip and wrong result-form queries reject. Only valid native mips are
  measured; runtime/SPIR-V code, helper clamping, ABI 8, advertisements and
  layouts remain unchanged. This adds no owned-device/conformance closure.
  Heap-backed sampled FP32/i32 cube-array dimensions accept base x/xy/xyz
  and levels.xyz with defined i32 mips. Existing intrinsic forms and
  cube-array size/level metadata helpers return face width/height, fixed
  cube element count (`ArrayLayers / 6`) and total mip count, without
  sampler/derivatives in any stage. Native query-only and query-derived
  sampling variants pass waves 4/8, reference and ARM64 AOT, each repeated
  twice, checking all 656/736 bytes, divergence/unbound zeros, skipped
  stores and guards. Queried counts select the last cube and reverse two
  real mips. Writable cube arrays, undefined mips and wrong result forms
  reject. Only valid native mips are measured; runtime/SPIR-V code, helper
  clamping, ABI 8, advertisements and layouts remain unchanged. This adds
  no owned-device/conformance closure.
  Heap-backed sampled FP32/i32 2DMS/array dimensions use new samples.xy/
  xyz forms without a mip operand for width/height, optional fixed layers
  and sample count. DXIL field 3 maps to sample count, not total mip count,
  through symmetric LLVM forward lowering and FeMe raising. Count-unused
  queries use x/xy/xyz. Existing size/sample-count metadata helpers need
  no sampler/derivatives in any stage. Native SM6.6 passes waves 4/8,
  reference and ARM64 AOT, each repeated twice, checking all 332 bytes,
  query-derived FP32/exact SINT sample loads, divergence/unbound zeros,
  skipped stores and guards. Writable/non-heap/non-32-bit, wrong result
  forms, samples-on-non-MS and levels-on-MS queries reject. Runtime/
  SPIR-V code, existing load/store/status/atomic policy, ABI 8, layouts
  and advertisements remain unchanged. This adds no resolve or owned-
  device/conformance closure.
  Three-component i32/FP32 typed CPU loads now reuse vector-four helpers
  and select XYZ via shared texel-result narrowing, avoiding nonexistent
  `v3` helpers while retaining physical stride/complete-texel bounds.
  Portable i32/FP32 regressions and native SM6.6/SM6.0 FP32 SRV/UAV
  RGB32/RGBA32 cases check XYZ order, 12-byte stride, W discard,
  incomplete/invalid all-zero reads, exact bits, namespace separation,
  valid-end accesses, divergence, guards and two repeats. Image/raw/non-
  32-bit paths, raising, stores, status, runtime/SPIR-V code and ABI are
  unchanged. Broader format and owned-device closure are not established.
  Native integer-three typed loads now execute SDK DXC SM6.6/SM6.0
  `int3`/`uint3` SRV/UAV shaders on RGB32/RGBA32 SINT/UINT across
  the same CPU modes. Shared RGB32 integer decoding now preserves exact
  bits at a real 12-byte stride and supplies alpha one; typed narrow/wide
  reads, complete-element dimensions, integer image loads and fixed-alpha
  borders have runtime tests. XYZ order, distinct-W discard, all-zero
  incomplete/invalid loads, namespace separation, divergence, guards and
  repeats pass natively. RGB32 integer typed stores remain tested no-ops;
  Vulkan advertisements, raising/lowering, status, SPIR-V code, ABI 8 and
  argument layouts remain unchanged. General typed-format and owned-device
  closure remain open.
  Visible static samplers must match the declared default/comparison mode:
  minimum/maximum filters remain default, not comparison filters.
  Descriptor-table and native-heap sampler contents are not validated.
  Legacy sampler metadata now preserves default/comparison modes and
  reconstructs canonical handles through the existing cast bridge. Real
  native DXC shaders therefore reach static-mode preflight. Valid/inferred
  linkage still fails unsupported bound descriptors or comparison access;
  no new sampler descriptor materialization or execution is established.
  Scalar FP32 `SampleCmpLevelZero` now has matching LLVM opcode-65
  lowering and checked FeMe raising, including real forward/reverse and
  native DXC evidence. Valid bound comparison access reaches descriptor
  admission. Heap-backed scalar FP32 1D/2D/cube level-zero comparison, including
  array forms, now executes through shared CPU image helpers in JIT/reference/AOT modes,
  with constant texel offsets and reflected sampler-heap usage.
  Plain 1D uses scalar U/offset; array coordinates add a separate FP32
  layer component (second for 1D, third for 2D). Offsets remain spatial
  and use the existing shared sampling runtime.
  Cubes use three FP32 direction components and an optional fourth
  cube-array element coordinate; unused scalar offsets are poison/undef
  or zero, never passed to the shared cube comparison helper.
  Scalar FP32 implicit `SampleCmp` now has checked opcode-64 forward/reverse
  mapping, including preserved real zero/nonzero/dynamic MinLod clamps.
  Undefined/poison clamps select the plain canonical intrinsic.
  Six-shape LLVM roundtrips and native SDK DXC pixel-shader import pass.
  Heap-backed scalar FP32 1D/2D/cube implicit comparison, including arrays, executes in
  compiled fragment stages through shared helpers, with real coarse quad
  spatial/direction derivatives, implicit LOD, supported offsets and the optional shader
  MinLod clamp. Tests distinguish mip 1 from explicit zero and clamped mip 2,
  including helper lanes, partial waves, guards and repeated invocation.
  Array layers remain separate from the U/V derivatives and signed spatial
  offsets. Complementary layer depths, divergent layers/references and dynamic
  zero/two clamps make wrong layer/mip selection observable. Missing-layer
  coordinates still reject; native DXC plain/clamped array import is tested.
  Plain 1D uses scalar U/offset; 1D arrays add a separate FP32 layer.
  Only U is differentiated. Compiled plain/array tests distinguish implicit,
  explicit-zero and shader-clamped mips with X- and Y-derived footprints,
  divergent layers/references, dynamic clamps and guarded partial waves.
  Native DXC plain/clamped 1D/array import is tested; ordinary DXIL 1D
  sampling/loading eligibility remains unchanged.
  Cubes differentiate all three raw direction components; their six derivatives
  feed the existing cube projection/LOD runtime. The fourth cube-array
  coordinate is never differentiated; unused scalar offsets accept
  poison/undef or zero only. Combined compiled execution tests all six faces,
  both cube elements and both screen derivative axes, dynamic clamps,
  helper lanes and guarded partial waves. Native DXC plain/clamped cube/array
  import is tested, not bound execution.
  Compute/unannotated stages and other shapes still fail explicit
  admission; no implicit LOD is replaced with zero. Other dimensions,
  dynamic/undefined spatial offsets, broader comparison conformance and half/vector
  results remain open;
  no bound/static descriptor
  materialization or owned D3D12 execution is established.
  FP32 `SampleBias` now has checked opcode-61 import/raising against LLVM's
  existing forward lowering for 1D/array, 2D/array, 3D and cube/array textures.
  Scalar and two-/three-/four-component FP32 texels and default samplers
  are supported. Bias, spatial offsets and real MinLod clamps survive;
  undefined/poison clamps select the plain intrinsic. Status/aggregate uses
  and malformed calls stay unraised without an extra sample. Seven-shape
  roundtrips, idempotence and native DXC pixel-shader import pass.
  Heap-backed FP32 1D/2D/3D/cube biased sampling, including arrays, now executes
  in compiled fragment stages with real coarse spatial/direction derivatives,
  implicit LOD, bias, supported offsets and optional shader MinLod clamps.
  Scalar/vector results up to the
  declared texel width (at most four) narrow the shared four-component result.
  Shared admission/signature growth/lowering, sampler reflection and dead
  handle cleanup are tested. Compiled execution checks both derivative axes,
  mip/texel/component selection, divergent bias/clamps, helpers, partial waves
  and guarded repeats. Compute/unannotated stages, other shapes, non-heap
  handles, comparison samplers and dynamic/undefined spatial offsets reject explicitly;
  normal/reference/AOT compute rejection is tested. This does not materialize
  descriptors or establish owned D3D12 execution.
  Biased 2D array sampling passes a separate third FP32 layer coordinate;
  only U/V are differentiated and the two signed offsets remain spatial.
  Distinct layer/mip/texel/component values, divergent layers/bias/clamps,
  helpers and guarded partial waves are tested. Missing-layer coordinates
  and compute/unannotated array access still reject explicitly.
  Cubes supply six raw-XYZ derivatives to the existing face-projection/LOD
  runtime; the separate cube-array element is never differentiated. Unused
  scalar offsets accept poison/undef or zero only. All six faces, both
  elements, biased/clamped mip selection, components and guarded partial
  waves are tested. Nonzero/dynamic cube offsets remain unsupported.
  Biased 1D sampling uses scalar U and a constant signed scalar i32 offset.
  Arrays add a separate second layer coordinate; only U is differentiated
  and the offset remains spatial. Compiled tests check mip-0/mip-1
  footprints, both derivative axes, layer/mip/texel/component values,
  divergent layers/bias/clamps and guarded partial waves. Malformed
  coordinates and dynamic/poison/undefined 1D offsets reject. Implicit DXIL
  1D sampling outside fragment stages and non-32-bit 1D/array loading remain unsupported.
  Biased 3D sampling passes FP32 (U, V, W), six coarse spatial derivatives
  and three constant signed i32 offsets to the existing shared 3D helper.
  Compiled tests isolate each coordinate's LOD contribution on both screen
  axes, signed XYZ offsets, biased/clamped mips and result components with
  guarded partial waves. Malformed coordinates/offset widths and dynamic or
  partially undefined offsets reject. Implicit DXIL 3D sampling outside
  fragment stages and non-32-bit 3D loading remain unsupported. Seven-shape fragment
  biased execution is bounded compiler/executor coverage, not descriptor
  materialization or owned-device execution.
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
  reference and ARM64 AOT-object paths. Other sampling, runtime/SPIR-V
  lowering, ABI 8 and argument layouts are unchanged; no owned D3D12
  execution or W2(a)/W2(b)/W3(b) closure is added.
  Heap-backed FP32 2D/array `SampleLevel` now uses shared checked
  admission/lowering in any stage with default samplers, FP32 U/V or
  U/V/layer coordinates, FP32 LOD, constant signed XY offsets and results
  up to the declared texel width (one through four). Helpers receive live
  explicit LOD, zero derivatives/bias, separate layers and no shader
  MinLod clamp. Malformed shapes/offsets, comparison samplers, non-heap
  handles, non-FP32 texels and too-wide results reject, including through
  the old zero-offset fallback. Transforms/admission check forwarding,
  narrowing, reflection, idempotence and every-stage invalid offsets.
  Compiled fragment arrays cover all widths, mips/layers/coordinates,
  helpers, masks, partial waves, guards and repeats. Native DXC plain/
  array shaders execute three rectangular mips, signed/omitted offsets,
  half-mip blends and sampler clamps through normal/reference/AOT-object
  paths with waves 4/8. Implicit 2D/cube sampling, runtime/SPIR-V
  lowering, artifact ABI 8 and argument layouts are unchanged; no owned
  D3D12 execution or W2(a)/W2(b)/W3(b) closure is added.
  Heap-backed FP32 1D/array `SampleLevel` now executes in any stage with
  default samplers, scalar U or `(U,layer)` coordinates, constant signed
  scalar offsets and scalar/vector results up to the declared texel width
  (at most four). Explicit LOD survives with zero derivatives/bias; existing
  sampler LOD behavior is unchanged. Compiled fragment and normal/reference
  compute tests verify multi-mip/layer selection, offsets, components,
  sampler clamps, helpers, partial waves, guards and repeats. Native SDK
  DXC bindless 1D/array shaders execute through normal/reference/AOT paths
  with three real mips of widths 5/2/1 and two fixed layers, retaining
  original one-mip coverage. New exact FP32-bit checks cover signed/
  omitted offsets, components/layers, negative/upper LOD, half-mip blends
  and sampler clamps at mip 1, with waves 4/8, guards and repeat 2.
  Malformed shapes,
  non-heap handles, comparison samplers and dynamic/undefined/poison offsets
  remain rejected. This does not change other ordinary shapes or
  materialize bound/static descriptors.
  Owned D3D12 execution and W2/W3 closure remain open.
  Heap-backed FP32 3D `SampleLevel` now also executes in any stage with
  default samplers, three-component U/V/W coordinates, FP32 LOD, constant
  signed XYZ offsets and scalar/vector results up to the declared texel
  width (at most four). Explicit LOD survives with six zero derivatives
  and zero bias; existing sampler LOD behavior is unchanged. Compiled
  fragment and normal/reference compute tests verify multi-mip selection,
  offsets, components, sampler clamps, helpers, partial waves, guards and
  repeats. Native SDK DXC bindless 3D shaders execute through normal/
  reference/AOT paths with three rectangular mips of extents 4x2x2,
  2x1x1 and 1x1x1, retaining original one-mip coverage. New exact FP32-bit
  checks cover shrinking depth, signed/omitted XYZ offsets, components,
  negative/upper LOD, half-mip blends and sampler clamps at mip 1, with
  waves 4/8, guards and repeat 2.
  Malformed shapes, non-heap handles, comparison samplers and dynamic/
  undefined/poison or partially undefined offsets remain rejected.
  Non-fragment implicit 3D sampling, non-32-bit 3D loading and other ordinary shapes
  are unchanged.
  No bound/static descriptor materialization or owned D3D12 execution is added.
  Heap-backed FP32 3D `Load` now executes in any stage with three-component
  i32 XYZ coordinates, an i32 mip, constant signed XYZ offsets and scalar/
  vector results up to the declared texel width (at most four). Offsets
  become wrapping integer coordinate adds; the volume helper receives
  explicit mip, sample zero and no sampler/derivatives. Native DXIL's
  all-undefined omitted 3D offset raises to zero; partially undefined
  offsets stay rejected. Bounds now use
  all three per-mip extents, preventing higher-mip X/Y aliasing; negative/
  out-of-range coordinates and invalid mips read zero. Compiled normal/
  reference compute tests cover distinct mips/XYZ/components, all result
  widths, offsets, bounds, partial waves, guards and repeats. Fragment
  tests add divergent mips and helper masks. Native SDK DXC bindless
  shaders execute through normal/reference/AOT paths on one mip.
  Malformed shapes, non-heap handles, non-32-bit texels and dynamic/undefined/
  poison offsets remain rejected. Other loading/sampling, SPIR-V lowering,
  artifact ABI 8 and argument layouts are unchanged. Bound/static
  descriptors, owned D3D12 execution and W2(a)/W2(b)/W3(b) remain open;
  `CreateDevice` remains `E_NOTIMPL`.
  Heap-backed signed/unsigned i32 3D `Load` now also executes in any stage
  with the same coordinate/mip/offset rules and widths one through four.
  Result scalar types must match the texel; the integer helper preserves
  exact bits without FP32 conversions. All three per-mip extents and
  invalid mips are checked before fetching; invalid accesses read zero.
  Compiled normal/reference compute tests distinguish high-bit/negative
  values, mips, XYZ and components, all result widths, offsets, bounds,
  partial waves, guards and repeats. Fragment tests add integer outputs,
  divergent mips and helper masks. Native SDK DXC `int4`/`uint4` shaders
  execute through normal/reference/AOT paths on one mip. Mixed scalar
  types, non-32-bit texels, too-wide results, non-heap handles and dynamic/
  undefined/poison offsets remain rejected. Existing FP32 loads, sampling,
  other dimensions, SPIR-V lowering, artifact ABI 8 and argument layouts
  are unchanged; existing SPIR-V integer loads share the runtime bounds
  correction. Bound/static descriptors, owned D3D12 execution and
  W2(a)/W2(b)/W3(b) remain open; `CreateDevice` remains `E_NOTIMPL`.
  Heap-backed FP32 1D/array `Load` now executes in any stage with scalar
  i32 X or paired `(X,layer)` coordinates, an i32 mip, constant signed
  scalar spatial offsets and scalar/vector FP32 results up to the texel
  width (one through four). Wrapping adds offset only X; layers remain
  separate. Existing helpers need no sampler/derivatives. Native omitted
  undefined/poison spatial offsets normalize to zero; canonical dynamic/
  undefined/poison offsets reject. Runtime checks per-mip width, invalid
  mips and independent layer bounds, returning zero instead of aliasing
  another subresource; SPIR-V FP32 users share the runtime correction.
  Compiled normal/reference compute tests distinguish three mips, layers,
  X and components with all result widths, offsets, bounds, partial waves,
  guards and repeats. Fragment tests add divergent mips/layers and helper
  masks. Native SDK DXC shaders execute through normal/reference/AOT paths
  on one mip. Non-32-bit 1D/array loads remain unsupported. Existing 3D loads,
  sampling, SPIR-V lowering, artifact ABI 8 and argument layouts are
  unchanged. Bound/static descriptors, owned D3D12 execution and
  W2(a)/W2(b)/W3(b) remain open; `CreateDevice` remains `E_NOTIMPL`.
  Heap-backed signed/unsigned i32 1D/array `Load` now also executes in any
  stage with the same coordinate/mip/offset rules and widths one through
  four. Matching result/texel scalar types and existing integer helpers
  preserve exact bits without FP32 conversions. Per-mip width, invalid
  mip and independent layer checks now match FP32, returning zero for
  invalid accesses; SPIR-V integer users share the runtime correction.
  Compiled normal/reference compute tests distinguish high-bit/negative
  and adjacent non-FP32-exact components, three mips, layers and X with
  all result widths, offsets, bounds, partial waves, guards and repeats.
  Fragment tests add integer outputs, divergent mips/layers and helper
  masks. Native SDK DXC plain/array `int4`/`uint4` shaders execute through
  normal/reference/AOT paths on one mip. Mixed scalar types, non-32-bit
  texels, too-wide results, non-heap handles and dynamic/undefined/poison
  offsets remain rejected. Existing FP32 loads, 3D loads, sampling,
  SPIR-V lowering, artifact ABI 8 and argument layouts are unchanged.
  Bound/static descriptors, owned D3D12 execution and W2(a)/W2(b)/W3(b)
  remain open; `CreateDevice` remains `E_NOTIMPL`.
  The existing heap-backed FP32 2D/array `Load` path now shares
  stage-independent admission/lowering with paired `(X,Y)` or
  three-component `(X,Y,layer)` i32 coordinates, an i32 mip, constant
  signed XY offsets and scalar/vector results up to the declared FP32
  texel width (one through four). Wrapping adds offset only X/Y; layers
  stay separate. Existing helpers need no sampler/derivatives. The old
  zero-offset-only fallback is removed. Malformed coordinates, padded
  array offsets, integer/non-FP32 texels, too-wide results, non-heap
  handles and dynamic/undefined/poison or partial offsets reject.
  Native omitted undefined/poison XY offsets raise to zero; canonical
  offsets remain strict. Per-mip spatial extents, invalid mip and
  independent layer checks return zero for invalid accesses; SPIR-V FP32
  users share the runtime bounds correction. Compiled normal/reference
  compute tests distinguish rectangular mips, X/Y, layers/components,
  all result widths, offsets, bounds, partial waves, guards and repeats;
  fragment tests add divergent mips/layers and helper masks. Native SDK
  DXC plain/array shaders execute through normal/reference/AOT paths on
  one, two and three real mips. The 5x3/2x1/1x1 chain retains two fixed
  layers and checks exact negative quarter-valued FP32 bits, signed/
  omitted offsets, first/last texels and all lower/upper X/Y/layer/mip
  bounds, with normal waves 4/8, five lanes, guards and repeat 2.
  Existing 1D/3D loads, sampling, SPIR-V lowering,
  artifact ABI 8 and argument layouts are unchanged. Bound/static
  descriptors, owned D3D12 execution and W2(a)/W2(b)/W3(b) remain open;
  `CreateDevice` remains `E_NOTIMPL`.
  Heap-backed signed/unsigned i32 2D/array `Load` now also executes in any
  stage with matching result/texel scalar types, widths one through four
  and the same coordinate/mip/offset rules. Integer helpers and shared
  narrowing preserve exact bits without FP32 conversions. Integer
  per-mip X/Y, invalid mip and independent layer checks match FP32,
  returning zero for invalid accesses; SPIR-V integer users share the
  runtime correction. Compiled normal/reference compute tests verify
  high-bit/negative and adjacent non-FP32-exact components, rectangular
  mips, X/Y/layers, all result widths, offsets, bounds, partial waves,
  guards and repeats. Fragment array tests add integer outputs,
  divergent mips/layers and helper masks. Native SDK DXC plain/array
  `int4`/`uint4` shaders execute through normal/reference/AOT paths on one,
  two and three real mips. The 5x3/2x1/1x1 chain retains two fixed layers
  and checks exact integer bits, signed/omitted offsets, first/last
  texels and all lower/upper X/Y/layer/mip bounds, with normal waves 4/8,
  five lanes, guards and repeat 2.
  Mixed scalar types, non-32-bit texels, too-wide results, non-heap
  handles and dynamic/undefined/poison or partial offsets reject.
  Existing FP32 loads, 1D/3D loads, sampling, SPIR-V lowering, artifact
  ABI 8 and argument layouts are unchanged. Bound/static descriptors,
  owned D3D12 execution and W2(a)/W2(b)/W3(b) remain open;
  `CreateDevice` remains `E_NOTIMPL`.
  Heap-backed FP32 `Texture2DMS::Load`/`Texture2DMSArray::Load` now execute
  in any stage. Native `dx.MSTexture` opcode 66 raises to
  `llvm.dx.resource.load.ms`, keeping the sample index separate from the
  integer coordinates and signed XY offsets. Shared matching retains
  FP32 scalar/vector widths one through four and heap-backed handles.
  Existing 2D/array helpers receive mip zero, the live sample and separate
  layers without samplers or derivatives. FP32 runtime sample bounds now
  prevent invalid samples from aliasing another texel/row/layer; SPIR-V
  FP32 users share this correction without lowering changes. Compiled
  normal/reference compute and fragment array tests cover samples,
  components, offsets, bounds, helper masks, partial waves, guards and
  repeats. SDK DXC FP32 plain/array shaders pass import/raising and
  normal/reference/AOT execution with runner MS YAML.
  Integer MS execution is covered below.
  MS sampling and dynamic/undefined/poison or partial offsets remain
  unsupported. Bound/static
  descriptors and owned D3D12 execution remain open. Artifact ABI 8 and
  argument layouts are unchanged; `CreateDevice` remains `E_NOTIMPL`;
  W2(a)/W2(b)/W3(b) are not closed.
  Heap-backed signed/unsigned i32 MS `Load` now also executes in any stage
  with matching scalar types, widths one through four and the same
  coordinate/sample/offset rules. Integer helpers preserve exact bits
  with mip zero, live samples and separate layers. Runtime sample bounds
  now match FP32, preventing aliasing another texel/row/layer; SPIR-V
  integer users share the correction. Runtime and compiled
  normal/reference compute tests distinguish exact components, samples,
  coordinates/layers, offsets and bounds, partial waves, guards and
  repeats; fragment array tests add integer outputs, divergent samples/
  layers and helper masks. SDK DXC `int4`/`uint4` shaders pass native
  import/raising and normal/reference/AOT execution with runner MS YAML.
  Mixed scalar types, non-32-bit texels, too-wide
  results, non-heap handles and dynamic/undefined/poison or partial offsets
  remain rejected. Native raising, FP32 MS/single-sample loads, sampling,
  artifact ABI 8 and argument layouts are unchanged. Bound/static
  descriptors, owned D3D12 execution and
  W2(a)/W2(b)/W3(b) remain open; `CreateDevice` remains `E_NOTIMPL`.
  Runner YAML accepts `2d-ms`/`2d-ms-array` with a positive `sample-count`
  and checked one-mip sample-interleaved layouts. Native SDK DXC
  FP32/SINT/UINT plain/array MS shaders execute through normal/reference/
  AOT-object paths with distinct samples, rows/layers/components,
  offsets, bounds, partial waves, guards and repeats. Invalid YAML
  counts/extents/layers, overflow and host allocation limits are errors.
  This does not advertise D3D12 MSAA quality or materialize owned
  bound/static descriptors. MS images retain one mip; owned-device
  execution remains open; artifact ABI 8 and argument layouts are unchanged.
  Runner image YAML also accepts `mip-levels`, default 1, in [1, 32] for
  non-MS dimensions. Checked mip-major layouts halve/clamp nonzero
  spatial extents and 3D depth, retain fixed array/cube layers and check
  cumulative offsets before allocation. Single-mip defaults, zero-fill
  and repeated-dispatch ownership remain unchanged. Canonical all-path
  tests cover non-power-of-two mips, 1D/2D arrays, 3D depth, mip 31,
  trailing zero-fill and cube/array half-mip blending. Native SDK DXC
  FP32/SINT/UINT 2D/plain-array fixtures execute three mips with extents
  5x3/2x1/1x1 and fixed layers, retaining one/two-mip regressions.
  Exact negative/fractional FP32 and integer bits check signed/omitted
  offsets, first/last texels/components and all lower/upper X/Y/layer/
  mip bounds, with normal waves 4/8, five lanes, guards and repeat 2.
  Native FP32/SINT/UINT 1D/plain-array and 3D load fixtures
  also execute three mips through normal/reference/AOT-object paths.
  Widths 5/2/1 keep fixed array layers; 3D extents 4x2x2/2x1x1/1x1x1
  shrink depth. Signed offsets select first/last texels and components;
  invalid X/layers/mips and upper XYZ bounds read zero. Native raising,
  exact integer bits, waves 4/8, five lanes, guards and repeat 2 pass.
  Original one-mip coverage remains; no implementation change was needed.
  Image-binding preparation is tested without bound-image
  execution. CPU storage counts are not D3D12 mip/format support;
  owned-device gaps, artifact ABI 8 and argument layouts are unchanged.
  Heap-backed FP32 3D implicit `Sample` now executes in fragment stages
  with default samplers, three-component U/V/W coordinates, constant signed
  XYZ offsets and scalar/vector results up to the declared texel width (at
  most four). Six real coarse spatial derivatives drive LOD with zero
  shader bias and no shader MinLod clamp. Compiled tests isolate signed
  U/V/W derivatives on both screen axes for mips 0/1/2, signed offsets,
  all four result widths, helpers, partial waves, guards and repeats.
  Native SDK DXC pixel shaders pass import/raising; real shader-clamped
  variants remain unraised. Non-fragment calls and malformed/dynamic/
  undefined/poison offsets remain rejected, including normal/reference/
  AOT compute admission. Non-32-bit DXIL 3D loading, other sampling, SPIR-V, artifact
  ABI 8 and argument layouts are unchanged. Bound/static descriptors,
  owned D3D12 execution and W2(a)/W2(b)/W3(b) remain open;
  `CreateDevice` remains `E_NOTIMPL`.
  Heap-backed FP32 1D/array implicit `Sample` now executes in fragment
  stages with default samplers, scalar U or `(U,layer)`, constant signed
  scalar offsets and scalar/vector results up to the declared texel width
  (at most four). Real coarse U derivatives select LOD with zero shader
  bias; array layers remain undifferentiated. Compiled tests verify both
  signed screen-axis derivatives, mips 0/1/2, layers, offsets, components,
  helpers, partial waves, guards and repeats. Native SDK DXC plain/array
  pixel shaders pass import/raising; real shader-clamped variants remain
  unraised. Non-fragment calls and malformed/dynamic/undefined/poison offsets
  remain rejected, including normal/reference/AOT compute admission.
  Other ordinary shapes and explicit LOD are unchanged.
  No bound/static descriptor materialization or owned D3D12 execution is added.
  FP32 `SampleGrad` now has checked opcode-63 import/raising against LLVM's
  existing forward lowering for all seven sampled texture shapes. Scalar/
  vector FP32 texels up to four components use default samplers. Coordinates/
  layers, spatial gradients, signed/dynamic spatial offsets and optional
  real MinLod clamps survive; gradient width excludes array layers.
  Undefined/poison clamps select the plain intrinsic. Shared bias/gradient
  guards check operand types, complete results and every result use before
  adding a sample; malformed calls and unsupported status/aggregate uses
  stay unraised without an extra read. Seven-shape roundtrips, raw guards,
  idempotence and native DXC plain/clamped import pass. Heap-backed FP32
  1D/2D/3D/cube gradients (including arrays) execute in any stage with default
  samplers, shape-matched coordinates/gradients and optional shader clamps.
  1D/2D/3D use constant signed offsets; cubes require an unused zero/undef/poison
  scalar offset. Scalar/vector results cannot exceed the declared texel
  width (at most four). Array elements remain coordinate-only, excluded
  from scalar U, U/V or raw-direction gradients. 1D gradients/offsets are
  scalar; 3D coordinates, gradients and offsets have three U/V/W components.
  Supplied derivatives drive existing
  LOD/projection helpers without synthesized derivatives or an LOD-zero
  approximation. Compiled fragment and normal/reference compute tests
  verify multi-mip/face/element selection; single-mip runner tests cover
  normal/reference/AOT execution. Actual SDK DXC SM6.6 2D/plain-array
  and 3D gradient shaders also execute three real mips through normal
  waves 4/8, reference and ARM64 AOT-object paths. Live U/dX, negative
  V/dY and 3D W/dX distinguish mips 0/1/2; shader MinLod floors 0.5/1.5
  check exact FP32-bit half-mip blends. Independent plain-gradient
  samples check sampler clamps at mip 1, with signed/omitted offsets,
  fixed layers, shrinking depth, components, five lanes, guards and
  repeat 2. Native 1D/plain-array and cube/plain-array gradient shaders
  also execute three real mips through the same CPU paths. Scalar 1D
  gradients/offsets, negative U/dY, scalar cube texels/results, all
  faces/elements and face-local tangent projection on both screen axes
  are checked. Joint cube direction/gradient scaling by one/two
  preserves LOD; exact-bit shader half-mip blends and sampler clamps
  at mip 1 pass with five/thirteen lanes, guards and repeat 2.
  Native gradient execution evidence now spans all seven raised shapes.
  All seven raised gradient shapes have bounded CPU execution; malformed
  or non-heap calls remain explicitly rejected. This does not
  materialize descriptors or establish owned D3D12 execution.
  Counter/promise compatibility remains separate. The check does not
  materialize tables, prepare dynamic descriptors, enable unsupported
  operations or establish full shader/root compatibility.
  Bound raw/typed buffers now retain separate SRV/UAV namespaces through
  normalization, reflection and host preparation, including coincident
  register numbers. Unqualified host bindings must be unambiguous.
  Multiple inline parameters, general CBVs and descriptor preparation
  still need compiler work. `BoundResourceNormalizationPass`
  currently normalizes typed/raw buffers, not general constant buffers.
- FeMe has a DXBC importer and translation path, but its existence does not
  establish compatibility with the legacy shader corpus. W0 must audit the
  shader input requirements of the promised Direct3D profile.

There is still no FeMe Direct3D frontend or installed software adapter.
The 2026-11-06 [Windows integration probe](W0WindowsIntegrationProbe.md)
establishes reference-WARP loading through `CreateSoftwareAdapter` on inbox
and Agility runtimes and executable-local WARP DLL selection. An LLVM-owned
rejection stub fails before DDI open negotiation. A valid third-party
user-mode bootstrap remains unproven; a new kernel miniport must not be treated
as necessary merely because the stock runtime uses adapter/thunk services.
The shared ray-tracing library remains planned. Existing Vulkan functionality
is evidence for reuse, not proof of Direct3D feature-level compliance.
The broader scheduling index remains [Roadmap.md](Roadmap.md) (§1.10 and
§3.3).

## Summary

FeMe should provide a Windows software adapter whose user-mode driver accepts
the complete Direct3D 12 command and DXIL surfaces required by feature level
12_2, lowers shaders through FeMe's existing DXIL importer and CPU pipeline,
and executes commands against host memory. The selected compatibility path
retains Microsoft's WARP identity/device IDs and is selected through the
application-local WARP route; FeMe is not a separately enumerated adapter.

Implementation begins by validating device creation and headless compute
because those isolate the reusable object, compiler, queue, and synchronization
layers. That bring-up device is a development configuration, not the product
definition. The shipping architecture is a unified software graphics adapter:
programmable stages are compiled by FeMe; fixed-function graphics, ray
traversal, resource management, and Direct3D semantics live in API-neutral
graphics/ray-tracing cores plus the Direct3D runtime.

```mermaid
flowchart LR
    App[Direct3D 12 application] --> DXGI[DXGI adapter discovery]
    App --> D3D[D3D12 runtime]
    DXGI --> Adapter[WARP identity / application-local FeMe UMD]
    D3D --> Adapter

    subgraph Adapter[WARP-compatible FeMe user-mode driver]
      API[Device and object DDI]
      Record[Command recording and state]
      Queue[Queue executor]
      Compile[PSO compiler and cache]
      Graphics[Software graphics pipeline]
      Memory[Resources and residency]
      API --> Record
      Record --> Queue
      API --> Compile
      Queue --> Graphics
      Queue --> Memory
    end

    Compile --> Import[DXIL import and raising]
    Import --> CPU[FeMe CPU pipeline]
    CPU --> Kernel[Compiled stage kernels]
    Queue --> Kernel
    Graphics --> Kernel
```

The Direct3D layer owns API semantics: object lifetime, root signatures,
descriptor heaps, resource states, command ordering, residency, tiled-resource
behavior, and translation of graphics fixed-function state. The shared
graphics executor implements the normalized fixed function. FeMe owns shader semantics
and CPU code generation. FeMe must not acquire knowledge of `ID3D12Resource`,
DXGI adapters, command allocators, or Windows presentation objects.

## Goals

- Expose a truthful Direct3D 12 software adapter through DXGI on Windows.
- Deliver complete feature level 12_2 behavior rather than a representative
  subset of WARP workloads.
- Support the full conventional graphics pipeline, mesh/amplification shaders,
  DXR 1.1, variable-rate shading, sampler feedback, tiled resources, and the
  other capabilities required by feature level 12_2.
- Add independently queried modern capabilities, including enhanced barriers,
  later shader models, and Work Graphs, when the chosen runtime/DDI supports
  them and their feature-specific validation passes.
- Use headless compute only as an internal bring-up configuration which cannot
  constrain the final graphics-capable architecture.
- Consume application DXIL directly through `feme::DXILImporter`; do not
  translate through SPIR-V, NIR, or another shader compiler IR.
- Reuse FeMe's DXIL raising, optimization, CPU lowering, runtime helpers, and
  JIT/AOT infrastructure.
- Implement root signatures and Direct3D descriptor heaps directly over
  FeMe's resource and root-constant ABI.
- Preserve deterministic, specification-correct execution suitable for tests
  and differential comparison, with an optional performance-oriented mode only
  where it does not change observable results.
- Support concurrent devices, command queues, and pipeline compilations without
  mutable process-global FeMe state.
- Fail malformed DXIL, hostile object sizes, and unsupported features cleanly
  without exposing arbitrary host memory.
- Keep shader lowering independent of the rasterizer, ray traversal engine,
  and Direct3D object model.
- **Reach a Direct3D 12 compliance target equivalent in scope to the Vulkan
  ICD's conformance target**
  ([FeMeVulkanDesign.md](FeMeVulkanDesign.md)'s "Conformance Target": full
  Vulkan 1.4 including compute, graphics and ray tracing) — see
  "Conformance Target" below.

## Conformance Target

The Vulkan ICD's target is full Vulkan 1.4 conformance across compute,
graphics, and ray tracing. Direct3D has several distinct validation and
qualification mechanisms rather than one Khronos-style conformance submission,
so this design defines completion in corresponding Direct3D terms.

The minimum completed product reports **feature level 12_2** explicitly and
implements every capability that level requires. Feature level 12_2 is not
inferred from a collection of individual feature queries and does not imply
post-12_2 features or any performance level. Its required capability matrix
includes:

| Capability | Feature level 12_2 minimum |
|---|---|
| Driver/runtime baseline | WDDM 2.0-compatible D3D12 path |
| Shader model | 6.5 |
| Ray tracing | `D3D12_RAYTRACING_TIER_1_1` |
| Variable-rate shading | Tier 2 |
| Mesh shaders | Tier 1 |
| Sampler feedback | Tier 0.9 |
| Resource binding | Tier 3 |
| Tiled resources | Tier 3 |
| Conservative rasterization | Tier 3 |
| Root signatures | Version 1.1 |
| Shader and raster features | Wave operations, 64-bit integer shader operations, output-merger logic operations, depth bounds, fully typed format casting, unaligned block textures, and viewport/render-target array indices from any shader feeding the rasterizer without geometry-shader emulation |
| Commands and queries | Direct/compute/bundle `WriteBufferImmediate` support and copy-queue timestamp queries |
| GPU virtual addressing | At least 40 bits per resource and per process in 64-bit processes |

The implementation must maintain the normative feature-level table from the
selected SDK/WDK as checked data rather than relying on this summary. In
particular, resource heap tier is queried and tested independently; Resource
Heap Tier 2 is not an implied feature-level 12_2 capability.

Capabilities introduced or expanded independently of feature level 12_2 are a
second, equally intentional part of the high-feature design:

- **Enhanced barriers** are supported and reported through their dedicated
  options query and DDI only after split barriers, texture layouts, queue
  ownership, and discard semantics pass targeted tests.
- **Later shader models** are negotiated independently of feature level. The
  adapter supports the highest shader model implemented by FeMe and the
  selected runtime, with decreasing-version query behavior and per-model DXIL
  validation.
- **Work Graphs** are implemented as an independently tiered execution model
  over the shared scheduler, including backing-memory, node-record, recursion,
  and ordering semantics. They are not presented as an implication of 12_2.
- Later D3D12 options and tier revisions are added to a versioned capability
  inventory. No option bit is enabled merely because a CPU implementation
  appears able to emulate it.

Completion requires separate evidence:

1. The applicable Microsoft Direct3D 12 runtime conformance tests pass for
   each reported feature level.
2. The applicable graphics-driver HLK playlists pass for the installed-adapter
   deployment and all reported capabilities match observed behavior.
3. FeMe's focused unit, differential, stress, robustness, and cross-API tests
   pass for the same capability inventory.
4. "Windows Certified," "WHCP-qualified," and "WHQL-signed" are used only
   after the corresponding Microsoft Partner Center process succeeds. They are
   not synonyms for Direct3D behavioral compliance.

Three consequences follow, and they are the reason this section exists
rather than a single "be conformant" bullet:

1. **The equivalence is in the graphics/ray-tracing core, not the API
   layer.** G3–G8 are shared; what is Direct3D-specific is the object
   model, root signatures/descriptor heaps, resource states, DXGI, and the
   capability-reporting rules above. A Vulkan conformance gap traced into
   `feme::graphics`/`feme::raytracing` is a Direct3D gap too, and vice
   versa; the roadmap tracks it once.
2. **Shared-core sequencing may be Vulkan-first, deliberately.** The Vulkan
   CTS is runnable on the project's Linux and Windows development hosts.
   The Windows development VM is the primary environment for Direct3D builds
   and tests; access to a local Direct3D sources/test checkout remains a
   separate setup detail. The VM does not by itself supply an installed FeMe
   adapter or an HLK lab.
   Driving the shared core to conformance
   through the CTS first is what makes the Direct3D target reachable at
   all. This affects implementation order, not the Direct3D product baseline.
3. **The honesty rules are identical.** No feature level, capability bit,
   or tier is reported before the tests behind it pass; no conformance is
   claimed in the adapter description string, documentation, or
   distribution name before the specific conformance, HLK, and project test
   evidence stated above exists to back it.

## Scope Boundaries and Bring-up Non-Goals

- Replacing Microsoft's system WARP binaries or modifying its kernel-mode
  driver. FeMe targets WARP selection only through the selected
  application-local packaging path; working-device behavior and universal
  transparent substitution for `D3D_DRIVER_TYPE_WARP` remain unvalidated.
- Binary compatibility with undocumented WARP internals.
- Native Direct3D 11/10 frontends and legacy DXBC execution in the first
  checkpoint. W0 must establish whether DXBC support is required for the
  completed profile and schedule any required importer/execution work before
  claiming compliance. D3D11-on-12 does not by itself supply missing shader
  execution support; native D3D11 DDI support is a separate design.
- Hardware acceleration or forwarding work to another GPU.
- Video decode/encode/processing and DirectML-specific acceleration. These are
  separate API and scheduling designs; compute shaders used by DirectML remain
  supported as ordinary D3D12 workloads.
- Graphics, ray tracing, mesh/amplification shaders, and presentation in the
  first executing checkpoint. They remain mandatory product scope and their
  exclusion from early bring-up does not permit incompatible interim designs.
- Claiming D3D12 conformance, a feature level, or WARP performance parity
  before the corresponding tests pass. Reaching that conformance is the
  target of the section above; asserting it early is what is forbidden.
- Matching WARP's undocumented scheduling, floating-point implementation
  details, or output in cases where Direct3D permits multiple results.
- Supporting arbitrary application-supplied native code in pipeline libraries
  or caches. Cached executable code is accepted only after a separate trusted
  cache format and validation design exists.

## Replacement and Deployment Model

There are four materially different products that can be called a WARP
replacement:

1. **A WARP-compatible application-local software driver using stock
   D3D12/DXGI.** This is the selected direction, not a working FeMe adapter
   today. FeMe intentionally retains Microsoft's WARP identity and relies on
   its existing, unmodified kernel-mode driver.
   The generic `CreateSoftwareAdapter` experiment opens reference WARP but
   rejects the owned stub before its DDI. The W0(b)-selected WARP-specific
   route instead selects Microsoft's existing WARP adapter and routes
   stock D3D12 into an application-local owned `d3d10warp.dll`, including
   public adapter queries/close in the Windows container. No ordinal 199 or
   reference forwarding is needed for this stage. The route is not a
   documented general-provider recipe; a supported DDI, working device and
   resource lifecycle through WARP's existing kernel-mode support remain W0
   requirements. Application-local routing is not a system WARP replacement
   or proof of universal transparent selection.
2. **An installed Direct3D software adapter.** Applications enumerate it with
   DXGI and pass the selected adapter to `D3D12CreateDevice`. Installation,
   kernel/miniport, INF, signing and reboot requirements are a separate
   host/VM deployment evaluation, not gates for user-mode VM bring-up.
3. **An application-local compatibility runtime.** A replacement or forwarding
   `d3d12.dll`/DXGI-facing layer can make unmodified application calls reach a
   FeMe implementation in controlled test environments. This has deployment,
   API-coverage, and system-DLL redirection constraints and is not the primary
   architecture.
4. **Transparent replacement of system WARP.** System-wide replacement is not
   selected: the public API does not offer a provider registration mechanism
   for the built-in WARP selector, and system WARP binaries must remain intact.
   The selected compatibility product is limited to the validated
   application-local path.

The first prototype must resolve the exact supported Windows integration
contract before runtime implementation begins. D3D12's device driver interface
is versioned with Windows and the WDK; it is not equivalent to implementing the
public `ID3D12*` interfaces.

Investigate the user-mode boundary using the
[Windows integration evidence](W0WindowsIntegrationProbe.md). `CreateSoftwareAdapter` success,
executable-local DLL loading, and WARP reference-device success are three
different observations; none proves a working FeMe device. W0(b) now selects
the application-local WARP-compatible product direction: retain Microsoft's
WARP identity and use its existing, unmodified kernel-mode driver. This
product decision does not authorize private ABIs or replacement of system
WARP binaries. The prohibition on unapproved undocumented binary dependencies
remains. Container headless bring-up is not a presentation or installed-adapter
qualification claim.

The prototype should answer:

- Whether the development VM's stock runtime opens reference WARP and reaches
  owned DDI through the selected compatibility boundary. B proves owned
  adapter queries/close on inbox and Agility 619; a supported DDI, real FeMe
  device, and a working resource path through the existing WARP kernel-mode
  driver remain unproved. Record VM results independently of historical
  host/container measurements.
- Which driver model applies. Microsoft Compute Driver Model is useful only
  for a separate `D3D_FEATURE_LEVEL_1_0_CORE` compute prototype: it cannot host
  the graphics pipeline or presentation and therefore cannot be the foundation
  of the product designed here. The selected user-mode contract must preserve
  the eventual graphics/presentation requirements; installed WDDM deployment
  must be evaluated separately if that boundary is selected.
- Whether an installed deployment is required for later product use cases;
  if so, which kernel-mode/display-miniport component, INF metadata and signing
  workflow Windows requires. These do not gate the VM loading prototype.
  Attestation signing is suitable for testing under current policy; retail
  Windows certification and distribution require the applicable HLK/WHCP
  submission and signing path.
- Which D3D12 DDI version is the smallest practical baseline and which headers,
  samples, and redistribution terms apply. The Agility SDK redistributes
  Microsoft's own runtime; it is not a hosting mechanism for third-party
  drivers.
- Whether the adapter can be made available in CI and developer machines
  without test-signing the whole system.

W0(b) selected WARP-specific compatibility on 2026-11-17. If the selected
boundary cannot create a real device and use the existing WARP kernel-mode
driver without a new kernel component, system-WARP replacement, or unapproved
private ABI, stop and return to the user for a revised product decision. The
routing proof does not establish feasibility, but the negative public-provider
search does not block further public-DDI investigation. Container installation
limits alone do not select a fallback.
The object model, shader compiler, command
executor, and software graphics pipeline below remain reusable; only the
Windows-facing boundary changes.

## Reference Model

The implementation has four independent contracts:

1. DXGI discovery, adapter identity, capabilities, and memory reporting.
2. The versioned D3D12 runtime/driver interface or, for a compatibility
   runtime, the public COM interface behavior.
3. Direct3D object and execution semantics.
4. Shader semantics encoded in DXIL and shader model metadata.

Microsoft's WARP behavior and the D3D12 reference rasterizer are useful
differential oracles, but observable agreement with them does not replace the
Direct3D specification or conformance tests. Open-source implementations such
as Mesa's D3D12 frontend and vkd3d-proton are valuable references for API and
DXIL behavior, but neither provides the proposed Windows software-adapter
boundary or FeMe CPU backend.

Primary references to pin to the selected WDK/SDK version during the prototype:

- Microsoft Direct3D 12 programming guide and functional specification.
- The normative Direct3D 12 feature level 12_2 capability and validation
  specification.
- Direct3D 12 DDI documentation and WDK headers.
- DirectX specifications for ray tracing, mesh shaders, variable-rate shading,
  sampler feedback, enhanced barriers, Work Graphs, resource binding, and each
  advertised shader model.
- DXGI adapter enumeration, software adapter, and residency documentation.
- DirectX Shader Compiler documentation and the DXIL specification.
- D3D12 runtime conformance tests, debug layer, DRED, Windows Hardware Lab Kit,
  and Windows Hardware Compatibility Program documentation.
- Mesa D3D12 and vkd3d-proton source as implementation references.

## Project and Binary Boundaries

A tentative source layout is:

```text
feme/
  include/feme/Direct3D/       Shared compiler/runtime interfaces, if any
  lib/Direct3D/                D3D12 objects, commands, and state translation
  lib/Direct3D/Windows/        DDI, DXGI, adapter, and OS integration
  test/Direct3D/               Lit tests with small D3D12 clients
  unittests/Direct3D/          Object, state, descriptor, and raster tests
```

The Direct3D component is Windows-only and optional. It depends on a selected
Windows SDK and WDK plus FeMe, LLVM, MLIR, and platform threading/dynamic-library
support. OS-facing code stays in `lib/Direct3D/Windows`; command execution,
resource layout, and software graphics code should remain portable enough to
unit test on non-Windows hosts.

Shared extraction follows WARPRoadmap's WS0-WS3 gates: a small `FeMeImage`
library owns API-neutral format/layout, decoded-view preparation, and image
copy/resolve mechanics migrated from Vulkan; `FeMeExecution` owns reusable
task dispatch and execution-retained storage. They are introduced with real
migrated callers, not empty interface scaffolding. Image helpers depend only
on low-level core/support and existing runtime ABI definitions, avoiding a
cycle through `FeMeGraphics` or `FeMeTargetCPU`. Both API frontends consume
these helpers without depending on each other's runtime library. API command
streams, fence/semaphore rules, resource states, and Windows ownership remain
in the frontends; sampling/code generation and fixed function retain their
existing CPU-runtime and `FeMeGraphics` owners.

The adapter is loaded into application processes which may already contain
other LLVM users, including DXC. It must statically link its private LLVM,
MLIR, and FeMe components, hide all non-DDI symbols, avoid `llvm::cl` option
registration, and initialize unavoidable LLVM target state exactly once. The
exported symbol set must be generated or checked against the selected DDI
contract.

## Object Model

The runtime maps Direct3D objects onto immutable descriptions and explicit
execution state:

| Direct3D object | FeMe adapter responsibility |
|---|---|
| Adapter | Identity, feature queries, node count, memory budgets |
| Device | Object creation, compiler service, queues, worker pool |
| Command queue | Ordered submission, fence signals, device removal state |
| Command allocator/list | Reusable storage and typed recorded command stream |
| Fence | Runtime-owned monitored values/waits/events; paired device liveness only, no UMD private storage |
| Heap/resource | Host allocation, placed/committed layout, mapping, state |
| Descriptor heap | CPU records plus shader-visible compact descriptor slots |
| Root signature | Parameter layout, visibility, static samplers, ABI map |
| Pipeline state | Compiled stage kernels plus fixed-function state |
| Pipeline library | Owner-checked empty driver object; the runtime keeps validated descriptors and FeMe recompiles on load, like stock WARP |
| Query heap | Typed result slots resolved into a buffer by `ResolveQueryData` |
| Command signature | Validated indirect-command decoding plan |

COM identity and lifetime belong at the public-runtime boundary. A DDI-backed
implementation instead follows runtime-owned handle and callback rules. The
portable core should not expose either ownership model; it consumes validated
descriptions and returns explicit errors.

The first device exposes one node. Multi-adapter, linked-node, cross-adapter,
protected-session, and hardware-protected resource features report unsupported.

Direct3D 12 has no equivalent of a Vulkan queue-family advertisement, so a
graphics-capable adapter cannot describe itself as compute-only. Unless the
adapter is a compute-only device at `D3D_FEATURE_LEVEL_1_0_CORE`, direct
queues, allocators, and command lists must be creatable from the first
milestone. The compute prototype creates them, records the compute/copy command
subset, and fails graphics pipeline-state creation cleanly.

## Capabilities and Feature Reporting

Feature support is a contract. Every `CheckFeatureSupport` result, resource
limit, format capability, shader model, root-signature version, and command-list
tier must be backed by focused tests.

Capability state is represented as one immutable, test-generated support
profile containing:

- minimum Windows build and WDDM version;
- D3D12 DDI version;
- inbox or Agility SDK runtime identity and version;
- maximum feature level and shader model;
- root-signature version;
- every applicable `D3D12_OPTIONS*` result and feature tier;
- per-format `FORMAT_SUPPORT1`/`FORMAT_SUPPORT2`, multisample-quality, and
  plane-count results; and
- queue, node, memory, residency, and GPU virtual-address limits.

The selected user-mode driver and any approved installed-adapter or
compatibility-runtime frontend consume the same
profile. A profile is generated only from named tests and cannot contain
hand-maintained optimistic overrides. An incomplete development harness does
not report a lower feature level merely because compute works: every reported
level must satisfy all of its requirements, including graphics. Release
completion requires the full feature level 12_2 profile defined above.

Specific reporting rules include:

- Shader model 6.5 is part of the 12_2 baseline. Later shader models are
  exposed only after their new DXIL operations, validation rules, metadata, and
  execution semantics are implemented. Queries from runtimes newer than the
  adapter must return the specified `E_INVALIDARG`/retry behavior rather than
  guessing.
- During DXIL-only bring-up, DXBC fails pipeline-state creation explicitly.
  The completed profile must satisfy W0's
  [shader compatibility audit](W0DirectXTestCorpusClassification.md#legacy-shader-compatibility-audit-vm-2026-11-18),
  including the public SM 5.1 input requirement, reusing and extending
  FeMe's existing DXBC path where required. Real FXC compute inputs now
  validate import/IR translation and DXIL export with payload re-import.
  The scoped [reference compute oracle](W0WindowsIntegrationProbe.md#w0d-legacy-compute-dispatchreadback-oracle-vm-2026-11-20)
  also proves public SDK validation and byte-exact execution on Microsoft
  WARP, not an owned FeMe device. Bare export remains rejected; validated
  output comes from the public SDK validator, not bypassed validation or
  driver signing. The legacy raw-buffer raising path preserves bindings
  and compute group dimensions;
  broader legacy execution coverage remains required. D3D11-on-12 cannot
  be assumed to replace that compiler work.
  The [grouped SM6 reference oracle](W0WindowsIntegrationProbe.md#w1b-grouped-sm6-compute-oracle-vm-2026-11-20)
  additionally verifies 3-D dispatch/group IDs and three groupshared barriers
  in real DXC and FeMe-re-emitted DXIL on Microsoft WARP. The
  [legacy grouped follow-up](W0WindowsIntegrationProbe.md#w1b-legacy-grouped-compute-follow-up-vm-2026-11-20)
  also executes original FXC SM5.0/5.1 and validated FeMe DXIL after adding
  raw/structured TGSM and synchronization translation. Nonstandard
  group-UAV/thread-only barrier export remains unsupported. Neither result
  establishes an owned device, exact wave policy or full W1(b)
  lifetime/barrier coverage.
- Wave lane count is pinned device-wide, and the reported
  `WaveLaneCountMin`/`WaveLaneCountMax` must match FeMe's compile-time wave
  size policy. A shader model that lets a shader request a wave size is
  advertised only once that request is honored or rejected explicitly.
- Root Signature 1.1 and Resource Binding Tier 3 are release requirements,
  including their unbounded-range and non-uniform binding requirements.
  Directly indexed resource/sampler heaps are a separate Shader Model 6.6
  capability, not implied by the feature level 12_2 / Shader Model 6.5 baseline.
  The shared ABI must accommodate them without advertising them prematurely.
  W6 slice 3 implements them and reports shader model 6.6. W6 slice 4 adds
  the 6.7 operations (advanced texture ops, writeable MSAA UAVs, quad votes,
  `WaveOpsIncludeHelperLanes` and the A12 sampler flags) and reports 6.7.
  W6 slice 5 adds the 6.8 operations other than work graphs (`SampleCmpBias`
  and `SampleCmpGrad`, `SV_StartVertexLocation` and
  `SV_StartInstanceLocation`, ranged `WaveSize` and the memory-type and
  handle barriers) and reports 6.8 with `WorkGraphsTier` NOT_SUPPORTED, which
  the runtime accepts. W6 E6 adds work graphs and reports tier 1.0 like
  stock.
- The format table is operation-specific. A format is not advertised for
  sampling, filtering, typed load/store, render target, blend, depth/stencil,
  multisampling, resolve, display, or atomic access until that exact operation
  is tested.
- UMA and cache-coherent UMA reporting must match actual map/visibility
  behavior. A software adapter is not automatically entitled to report every
  UMA capability.
- Tiled Resources Tier 3, Conservative Rasterization Tier 3, VRS Tier 2, mesh
  shaders, sampler feedback, DXR 1.1, copy-queue timestamps, and the remaining
  12_2 requirements are mandatory release gates.
- Enhanced barriers, Work Graphs, later shader models, and later option tiers
  are independently enabled in profiles whose runtime/DDI baseline supports
  them.

Adapter vendor/device IDs and LUIDs are ecosystem-visible. The selected
application-local compatibility mode intentionally uses Microsoft's WARP
identity; FeMe must not present that identity as a distinct FeMe adapter or
claim that the underlying driver is Microsoft's. Package/runtime documentation
must identify the compatibility mode and FeMe module provenance. Internal
pipeline-cache identity remains FeMe-specific and includes the FeMe ABI, LLVM
version, target triple, host CPU feature policy, wave size, and adapter build.

## Shader and Pipeline Compilation

Pipeline-state creation validates the root signature and fixed-function state,
imports each DXIL stage through `feme::DXILImporter`, raises `dx.op` calls and
metadata, verifies supported operations, and compiles an immutable CPU kernel.

```mermaid
flowchart TD
    DXIL[Stage DXIL] --> Validate[Container, validator, stage, metadata checks]
    Root[Root signature] --> ABI[Build root and descriptor ABI map]
    Validate --> Import[DXILImporter]
    Import --> Raise[DXIL op and metadata raising]
    ABI --> Lower[FeMe CPU resource and root lowering]
    Raise --> Check[Check supported stage operations]
    Check --> Lower
    Lower --> JIT[Compile reusable CPU kernel]
    Fixed[Fixed-function PSO state] --> PSO[Immutable pipeline state]
    JIT --> PSO
```

All programmable stages use explicit stage ABIs rather than pretending every
stage is a compute kernel:

- Vertex shaders consume vertex/instance IDs and input-assembler attributes
  and produce position plus interpolants.
- Hull and domain shaders require patch storage, tessellation factors, and a
  software tessellator.
- Geometry shaders require variable output streams and primitive assembly.
- Pixel shaders consume interpolated attributes, derivatives, coverage/sample
  state, and helper-lane semantics, and produce color/depth/stencil outputs.
- Mesh and amplification shaders exchange task payloads, mesh vertices,
  primitives, culling data, and topology through bounded workgroup-local output
  storage before entering the shared primitive pipeline.
- Ray-generation, miss, closest-hit, any-hit, intersection, and callable
  shaders use a continuation-capable ABI carrying ray, hit, payload, attribute,
  shader-table, and local-root-signature state.
- Work Graph nodes consume and produce bounded node records through scheduler
  queues and backing memory; they are not lowered to unconstrained recursive
  host calls.

Each compiled stage owns the `feme::Context` and code object needed for its
lifetime. Concurrent PSO creation uses independent contexts. Pipeline state
cache keys include every shader byte, root signature, relevant PSO field,
compiler/runtime ABI version, CPU policy, and robustness option.

DXIL validation is a distinct concern from parsing. The adapter must determine
which signed/validated containers the D3D runtime guarantees and which inputs
it must validate itself. FeMe import succeeding is not evidence that a module
is valid DXIL or legal for the selected shader model.

## Root Signatures and Descriptor Heaps

Direct3D maps naturally onto FeMe's CPU ABI, but the mapping must preserve
Direct3D visibility, range, and volatility rules.

The [W2(a) parsing prerequisite](W0WindowsIntegrationProbe.md#w2a-root-signature-parsing-and-immutable-binding-plans-vm-2026-11-21)
now provides portable, owned 1.0/1.1 binding plans and a non-dispatch
inspection path. It preserves serialized promises and resolves table
offsets, but does not implement the runtime mapping below, enforce every
SDK semantic rule or replace use-inferred cbuffer promotion.
General heaps and descriptor preparation remain pending; finite CBV and
raw/structured SRV/UAV ranges now execute through owned descriptor heaps and
CPU-source copies.
Owned raw SRV/UAV and CBV roots now map to bounded CPU
descriptors; the owned compiler disables inferred single-CBV promotion.

- Root constants become immutable command-local byte blocks, separately mapped to
  CBV descriptors by register/space. Partial updates affect the recording
  state; submitted occurrences retain the original closed recording. This reuses
  descriptor-backed cbuffer lowering rather than inferring one inline block.
- Root CBV/SRV/UAV descriptors become bounds-checked `FemeDescriptor` records.
  A root descriptor is a bare GPU virtual address with no size, so the runtime
  must recover the owning resource's range to fill `SizeInBytes`. It must not
  fabricate an unbounded descriptor or set `FEME_DESCRIPTOR_TRUSTED` to avoid
  the lookup.
- Descriptor tables map each declared range to a contiguous physical FeMe heap
  range, preserving register, space, count, and append/explicit offsets.
- Static samplers become immutable pipeline metadata. The accepted W2 policy
  decision (2026-12-02, option 2) excludes static-sampler filter-mode mismatches
  from the clean-refusal guarantee on the application-local UMD using
  unmodified D3D12. Supported matching configurations must still execute
  correctly. Retain mismatch diagnostics without treating device removal as
  clean rejection or claiming mismatched execution support or reference parity;
  other validation guarantees remain unchanged.
- Shader-visible CBV/SRV/UAV and sampler heaps remain distinct.
  Materialization reuses the existing buffer, image, and sampler descriptor
  ABIs, preserving D3D's logical heap indices across those physical heaps.
  At most one shader-visible heap of
  each type is bound at a time, and the heap size limits of the reported
  binding tier are part of the contract.
- Root Signature 1.1 volatility/static flags control when descriptor contents
  and referenced data may be cached. Treating every descriptor as volatile is
  a correct bring-up policy, but the final implementation must still preserve
  the stronger promises and invalid-use rules attached to static data.
- Direct heap indexing implements both resource and sampler heap builtins with
  per-lane non-uniform selection, bounds checks, and lifetime tracking.
- DXR global and local root signatures share the same validated layout engine;
  local arguments are decoded from shader records and cannot point outside the
  owning shader table.

The runtime stores source Direct3D descriptors, not raw `FemeDescriptor`
objects. At draw/dispatch preparation it snapshots the descriptors used by the
pipeline, resolves resource addresses and ranges, and materializes the compact
physical heap. This is required for descriptor copies, placed-resource aliasing,
heap rebinding, and resource lifetime checks.

That preparation happens on the queue timeline when the command executes, not
when it is recorded. Direct3D permits an application to write descriptors after
recording and before execution, and Root Signature 1.0 treats every descriptor
as volatile, so a record-time snapshot would read stale contents. Descriptors
changed while a queue may be executing a command that reads them remain
application error; the snapshot point does not repair that, it only stops the
runtime from creating the problem itself.

FeMe's existing root-constant promotion is not a general root-signature
mapping: it infers one binding from shader use rather than accepting a D3D
root layout. W2 must supply an explicit binding map for multiple constants,
CBVs, tables, and static samplers. Finite descriptor-backed CBV rows now use
the shared bounded lowering, including independent 16/32/64-bit components.
Multiple inline parameters now map through those same bounded descriptors;
complete descriptor/table mappings remain separate work.

## Memory, Resources, and Residency

Committed, placed, and reserved resources all reduce to host allocations plus
validated layout metadata, but their API behavior remains distinct.

- Upload, readback, and default heaps are separate API classes even if they
  share physical host memory.
- `Map` returns stable pointers only where the heap/resource contract permits.
- Placed resources retain heap-relative offsets and aliasing relationships.
- Reserved resources use sparse page tables with explicit tile mappings,
  null-tile behavior, packed-mip handling, and queue-ordered mapping updates.
  Tiled Resources Tier 3 is a feature level 12_2 release requirement.
- 64KB-tile-layout, reserved and multisample textures keep stock's in-tile
  layout in tile memory and give shaders a linear shadow. Batches, and
  barriers after any command, synchronize the shadows. A write-watched shadow
  flushes only written runs. A refresh compares each run with its tile and
  copies only changed or written runs. Shadows reload only when another
  writer could have changed their tiles: a flush to a shared heap by another
  shadow, self-aliasing reserved writes, direct residents of the heap, a
  mapping change, or (between batches) CPU access or sharing.
- Resource descriptions use checked arithmetic for dimensions, mip chains,
  plane counts, alignments, and subresource footprints.
- Resource-state tracking validates and orders accesses; it is not erased just
  because CPU memory is coherent.
- W2 uses the conservative backing-store admission contract below, alongside
  real stock-runtime/KMD residency. Eviction may retain a backing store, but
  must preserve contents and fence ordering; retained storage remains charged.
- Shared heaps/resources and shared fences use validated NT handles and the
  selected WDDM lifetime model. Cross-adapter resources preserve the restricted
  layouts, flags, and synchronization rules visible to both adapters.
- Acceleration structures are opaque resources with explicit prebuild sizing,
  alignment, build/update/compaction state, and post-build information.
- Sampler-feedback maps preserve region granularity, mip-region encoding, and
  resolve semantics independently of the texture's private software layout.

Textures use a canonical internal layout plus explicit copy-footprint
conversion. The layout should optimize software sampling and raster writes
without exposing private tiling through public row-major footprints. Format
support must account for typed load/store, sampling, filtering, render-target,
depth/stencil, blend, multisample, resolve, video/display interoperability, and
copy capabilities independently.

Every shader memory access remains host-bounds checked even where Direct3D
does not promise a defined out-of-bounds value. Undefined GPU results must not
become arbitrary reads or writes in the application's CPU address space.

### W2 conservative residency admission contract

Profile238 removes temporary handle-array allocations for up to32 actual heap
occurrences in native MakeResident/Evict callbacks, using bounded caller-stack
storage. The observed inbox runtime splits1024-object public requests into
32-object callbacks;32 is an optimization capacity, not a DDI admission limit.
Larger native lists retain an exact-size fallible allocation charged before
allocation and through the original single KMD callback. Storage is freed before
its charge retires. Duplicate occurrences, input order, flags, pending fence
values and WaitMask semantics are unchanged. Native tests cover inline calls
with the software allowance fully reserved, actual33/1024-handle quota denial,
exact charges during callbacks, callback failure rollback and recovery.
The public4MiB fixture reuses an existing upload resource at its metadata limit:
1024 duplicate synchronous and queued residency requests preserve every byte,
GPUVA, exact fence completion and device health, with balanced evictions.
Calibrated observation of the actual native callbacks measures zero temporary
CRT allocations instead of the earlier72 across74 callbacks.

This is not a universal clean public late-OOM guarantee: a separately measured
late charge removed the device through the current runtime's Evict path.
Arbitrary-size fallback denial is native-DDI evidence only. General
compiler/LLVM/ORC construction accounting and other W2 prerequisites remain open.

The profile242 follow-up directly observes the construction gap without host
pressure. A warmed compiler-only process redirects only its own four imported
CRT allocation entries, forwards every allocation unchanged, calibrates four
calls/192 requested bytes, and restores all entries. Before the first admission
callback, simple DXIL requests585 allocations/152444 bytes and the buffer
fixture requests940/203380. A callback policy denying the very first request
still observes those prior allocations, then returns genuine native
E_OUTOFMEMORY with a null shader and no leaked leases. These are cumulative
requests through four direct imports, not total/live/peak memory or public OOM
evidence. The mip fixture also has shader-dependent pre-admission requests.
Context construction, DXIL import/DXBC translation and LLVM passes precede the
first compiler lease; the COFF mapper additionally does not cover ORC's ordinary
bookkeeping allocations. Closing W2 requires a genuinely fallible, lifetime-
tracked compiler allocation boundary, including retained JIT metadata, or a
separately designed isolation/transport boundary with equivalent accounting.
A fixed shader-size multiplier, an earlier token charge, a cap adjustment,
or additional passing workload matrices does not establish that contract.
This is a current counterexample, not proof that every architecture is
impossible and not authorization to exclude compiler memory.

Checkpoint243 fixes the separate late shared-control-block charge. A dedicated
exception-enabled ownership translation unit instantiates the standard shared
pointer with an allocator that reserves the exact rebound control-block request
plus its aligned allocation header before calling `malloc`. The header retains
the callback values and lease until control-block deallocation, including any
weak-reference tail; storage is freed before the lease is released. Quota denial
preserves the native error, malformed callback success becomes E_UNEXPECTED,
and an actual null allocation becomes E_OUTOFMEMORY. All failure paths destroy
the incoming stage and leave the destination unchanged.

Only this ownership helper and its test enable C++ exceptions/RTTI; the compiler
and LLVM retain their existing flags. The boundary catches its admission failure
and `std::bad_alloc` before returning to exception-disabled code. Its accounting
covers the requested control-block/header storage, not CRT allocator overhead,
exception-runtime infrastructure, parser/import/LLVM construction or ORC
bookkeeping. This narrows the measured gap without claiming complete compiler
admission or selecting an isolation architecture. A calibrated test redirects
only its own executable's actual malloc import, verifies pre-admission and zero
control-block allocation on quota denial, injects one bounded null return after
successful admission, checks rollback and restores the import. It does not
inject host pressure or alter production imports.

Checkpoint244 adds a **test-only compiler-process candidate**, not a production
admission boundary. A compiler-free supervisor creates a Windows job with hard
256MiB process/job private-commit limits, one active process and kill-on-close.
It supplies the job atomically through `PROC_THREAD_ATTRIBUTE_JOB_LIST`, before
worker code runs, and explicitly allowlists inherited transport/standard
handles. A Windows-subsystem worker, with the normal CRT entry, compiles the
actual WARP compiler implementation and compiler libraries. The test verifies
the configured limits and actual sole worker PID, retains a successfully
compiled native stage through a parent handshake, destroys it in the worker,
joins the job and requires zero active members.

Both raw DXBC and DXIL controls calibrate an actual denied VirtualAlloc, compile
successfully, then lower the initialized worker's real limit to page-rounded
current private commit plus64KiB. Real compiler allocation failure invokes the
worker-local LLVM/C++ allocation-failure handlers, records an explicit shared
marker and terminates only the disposable worker. The supervisor reports
E_OUTOFMEMORY only for that tagged failure or a returned native OOM; invalid
input, unrelated exit37 and a deliberately timed-out worker remain distinct.
Fresh workers compile successfully after failures. The256MiB ceiling is an
enforced experimental limit; the64KiB margin is a failure probe, not a guessed
compiler charge, accepted shader limit or proposed product configuration.

Checkpoint244 alone does not transport executable code, reflection/binding tables
or stage ownership into the application process. It changes no public compiler path,
profile, capability or residency setting. Job private commit is not total
resident memory: shared mappings, mapped executable images and uncommitted
address reservations are not thereby admitted. Parent transport, process/job
infrastructure, full stack reservations and retained artifacts still need
explicit accounting. A product boundary would reserve its enforced worker
allowance from the existing process-wide cap before startup and retain it
through join, alongside separately admitted transport/parent storage. Multiple
workers must share that cap, not each acquire an independent allowance.

Remaining implementation must define checked, bounded executable/reflection/
binding transport, preserve WARP runtime-binding/access-guard semantics and
provide parent execution without recreating unaccounted LLVM/ORC construction.
It must also establish all startup, failure, cancellation and artifact-lifetime
charges and public quota recovery. The in-process construction counterexample
therefore remains valid; this experiment is not W2 completion or a newly
authorized accounting exclusion.

The job is supplied at creation because
[late association does not examine earlier memory operations](https://learn.microsoft.com/en-us/windows/win32/api/jobapi2/nf-jobapi2-assignprocesstojobobject).
The test does not infer failure reasons from job completion-port messages:
[their delivery is generally not guaranteed](https://learn.microsoft.com/en-us/windows/win32/procthread/job-objects#job-limits-and-notifications).
This is private-commit enforcement, not a security sandbox.

Checkpoint245 extends this **test-only candidate** with real executable-section
transport. Private compiler helpers accept an alternate COFF memory manager and
an object-loaded callback; ordinary exported compiler calls keep their existing
defaults. An alternate linker cannot be combined with native memory callbacks.
Explicit remote linking requests asynchronous unwind tables and the host COFF
module triple for code generation, without changing ordinary compilation.
The public C ABI, bridge24, profile242 and residency settings are unchanged.

The worker relocates for distinct parent addresses using
`RuntimeDyld::mapSectionAddress`, then copies its allocated section storage in
bounded64KiB packets. The experimental parent arena is16MiB with at most32
sections. Original `ObjectFile` section sizes, matched through
`LoadedObjectInfo` mapped addresses, describe logical code and unwind data;
allocation/padding/stub capacity is kept separate. Working-memory spans are not
logical section lengths. The parent checks bounds and sequential writes, applies
RX/RO/RW protections, flushes the instruction cache and owns Windows unwind-table
registration until artifact destruction. The compiler-free parent does not
recreate LLVM or ORC.

Only after the worker destroys its stage, exits and leaves zero active job
members does the parent invoke the transported empty1x1x1 compute entry.
Both raw DXBC and DXIL must execute actual parent-side guard callbacks, preserve
E_ABORT cancellation reporting and unwind through the generated frame back to
the parent using Windows function-table lookup and `RtlVirtualUnwind`.
Malformed logical sizes and writes must fail at their respective protocol
operations; an out-of-range entry must fail before invocation. Canaries remain
intact, mixed-admission callbacks are never charged, and a fresh successful
transport follows the negative controls.

This establishes an executable/unwind transport slice, not complete shader
transport or a product admission boundary. Runtime-binding/reflection payloads,
parent-side external symbol resolution, synthetic/common sections and general
multi-object behavior are not established by this empty shader. The parent
arena and transport/startup/image/stack infrastructure are not yet charged to
the existing process-wide cap, and public compilation does not use this worker.
Production integration, all retained lifetimes and public quota recovery remain
required alongside unknown-layout clean refusal and the other W2 gates.

Checkpoint246 adds a **bounded buffer-binding experiment** to that candidate.
Pointer-free metadata transports actual CPU range assignments, physical heap
prefixes, groupshared requirements and C-ABI shader binding requirements.
The compiler-free parent validates the fixture's single raw u0 UAV contract,
uses its reflected heap slot rather than guessing descriptor order, and reserves
a64KiB groupshared slab inside the existing16MiB experimental arena. This fixed
transport has room for64 range/requirement entries; it does not establish a
general product limit or complete reflection representation.

Existing matching DXBC/DXIL shaders execute six5x3x2-thread groups after worker
retirement, exchanging neighboring values through groupshared memory and
reading/writing180 parent-owned words. Scalar oracles check every word,
descriptor rebinding preserves the old buffer, actual access denial and
cooperative cancellation preserve storage, and fresh execution recovers.
Output, shared-workspace and section canaries must remain intact. Invalid
reflected heap slots are rejected before invocation despite successful native
compilation. All envelope/retirement checks must pass before any parent call.

Checkpoint246 rejected undefined object symbols rather than allowing child
addresses into parent execution. Checkpoint247 replaces that diagnostic boundary
with an optional executor-symbol lookup hook on explicit COFF linking. It
replaces ORC's process-symbol generator rather than adding a fallback: an
unresolved executor name stays unresolved even when the worker exports it.
Ordinary compilation keeps its default process lookup. As with other explicit
linker hooks, this hook requires an alternate memory manager and cannot bypass
native memory callbacks.

The test worker requests external names through bounded pointer-free packets.
The compiler-free parent searches its own loaded modules, returns its own
addresses and holds references to the actual resolved modules, including
forwarded-export targets, until artifact retirement. It does not import worker
addresses or initialize LLVM/ORC in the parent. Loader failures remain distinct
from absent exports and malformed packets. Fixed module/symbol capacities remain
diagnostic limits, not product admission settings.

Matching DXBC/DXIL shaders now exercise a real sinf libcall while exchanging
groupshared data and accessing all180 parent words. Independent quadrant oracles,
rebinding, access denial, cancellation, recovery and real unwinding still apply.
A deliberately missing parent export must fail compilation despite successful
ordinary compilation in the worker; an oversized symbol packet must reject
before lookup. Neither case invokes code or fabricates OOM, and fresh transport
must recover. This establishes that real external references use the parent,
not general public shader transport or complete import/synthetic/common/
multiple-object handling. Other bindings, arrays, root constants, complete
reflection/signatures and production lifetime/admission integration remain open.

Checkpoint248 separates native ownership and invocation from LLVM/ORC
construction. `ExecutableStage` borrows typed resource/signature views and owns
native storage through a type-erased deleter. `CompiledStage` derives from it,
retaining its existing owned reflection, signature and JIT; moving a compiled
stage rebinds borrowed views, including short-string entry names. Ordinary
compilation and its public metadata API remain unchanged.

The shared `FeMeTargetCPURuntime` library contains executable-stage invocation
and resource preparation, with LLVM Support but no compiler/IR/MLIR/ORC
dependency. The compiler-free parent imports typed reflection without
reconstructing compiler containers, prepares caller-owned descriptor heaps with
`PreparedDispatch::createBorrowedChecked`, and invokes `ExecutableStage`.
Rebinding explicitly refreshes prepared storage. The stage's storage owner keeps
sections, unwind tables and executor-module references alive through execution;
retirement must release mappings, registrations and retained module references.
The existing paired empty/buffer/CRT fixtures retain their scalar, denial,
cancellation, recovery, unwind and malformed-input controls.

This removes a compiler/runtime coupling, not the production allocation
counterexample. The public bridge and graphics pipelines still retain compiled
stages. Complete reflection/signatures and original binding requirements,
fallible artifact ownership, normalized root validation without compiler
reconstruction, production worker integration and all corresponding lifetime
charges remain required. Prototype capacities and uncharged infrastructure
are not product admission or a W2 closure claim.

Checkpoint249 changes shared public shader storage and every software graphics
stage slot to `ExecutableStage`. Ordinary compiled shared pointers convert
without another allocation or control block; native stages no longer require a
compiled-stage downcast. Runtime binding helpers consume borrowed reflection,
and graphics signature lookup reads the signature span directly rather than
copying a complete artifact. Fragment side-effect decisions similarly read the
stage's existing side-effect bits without allocating artifact reflection.
FeMeGraphics depends on the CPU runtime rather than the CPU compiler; its
existing Core/signature dependencies are unchanged.

A compiler-free native vertex unit case supplies owned signature/range storage,
retains it through a graphics pipeline after the original stage reference
retires, prepares the reflected nonzero descriptor slot, executes permuted
vertex invocations and verifies values before final owner retirement. Ordinary
graphics/JIT and public native controls remain required as well. This enables
runtime-stage consumers; the public compile entry points still construct their
stages in-process and full worker/admission integration remains open.

Checkpoint249's clean production-source controls pass all943 public cases,
including all11 quota phases, and all six paired worker transports. The actual
full build catches a Vulkan producer test relying on the former transitive
CompiledStage include; the test now declares that dependency explicitly.
With production sources unchanged, corrected68a16b69c5dc passes4588 expanded/
1506 unique physical `check-feme` cases in545.78s after same-shell FeMe Vulkan
preflight (15 skipped/10 unsupported). These are runtime-consumer regression
controls, not production isolation/admission or complete W2 acceptance.

Checkpoint250 extracts the existing root coverage/compatibility algorithm into
`RootBindingPlanView` and the BinaryFormat/Support-only `FeMeDXILBindingRuntime`.
The view borrows normalized binding/static-sampler readers over actual owner
storage. It does not own vectors, parse root blobs, inspect IR, or allocate
diagnostic errors. Structured failures preserve the uncovered-register cursor,
filter and required sampler mode; the compiler wrapper formats its existing
LLVM diagnostics. The narrow `ShaderRootBinding` projection contains only root
compatibility inputs, not complete original requirements or a transport format.

The owned frontend root plan projects into this same checker. Direct flat
record tests also cover visibility, finite/unbounded single-range coverage,
root-kind eligibility, sampler reduction bits and heap flags. Runtime and
compiler must reuse these semantics rather than duplicate or infer them from
the lossy public binding ABI. The public native bridge still constructs its
owned frontend root plan from serialized bytes; projecting its existing
normalized root records and replacing that path remains required. This
extraction alone does not remove that allocation or admit compiler construction.

Checkpoint251 separately removes original-DDI root validation scratch.
The native validator previously allocated one temporary extent array before
retained root admission, even for later overlap rejection. It now replays only
the already validated prefix of the caller's original parameter/range/sampler
records for the existing pairwise overlap check. This preserves first-error
ordering, namespace/space/visibility and UINT32_MAX extents without copied
storage. The pairwise algorithm remains quadratic; stack storage is constant,
including for the existing count-sized2033-sampler controls.
An actual Debug UMD function probe with positive CRT-hook calibration observes
one allocation before this change and zero afterward on all eight nonempty
accept/reject controls (the empty ninth control allocates neither before nor
after). Native pipeline validation's separate owned frontend root parse remains
open; this fix is not a new exclusion, cap, ABI or compiler-isolation claim.

Checkpoint252 adds a private normalized-root bridge over borrowed callback
records, retaining the serialized interface and existing ABI layouts/version.
It validates record envelopes/enums/extents and every declared reader row
before checking full original retained shader requirements. Reader failures
remain distinct from root incompatibility, including failures during the
subsequent compatibility traversal; S_FALSE inside a declared count is invalid.
Diagnostics contain bounded scalar fields rather than allocated LLVM errors or
unbounded function names. Callers must retain immutable, already validated root
owners and supply allocation-free readers. This is not an arbitrary root-layout
parser: native creation must still validate complete DDI layout semantics.
The actual compiler-import probe observes zero requests for normalized
acceptance, incompatibility, malformed rows and recovery, versus one504-byte
request for the equivalent serialized positive control. UMD integration and
eliminating its now-redundant serialization are implemented by checkpoint253
below; general compiler construction/admission remains open.

Checkpoint253 projects the UMD's existing root parameters/ranges/static samplers
under its root registry read lock. Compute pipeline validation no longer invokes
the serialized frontend parser. Root ownership no longer stores serialized
bytes or their charge; root creation also removes the scratch conversions and
external serializer Blob constructed before its size was known. Admitted root
metadata now consists only of its actual retained native owner/ranges/samplers.
Native validation explicitly preserves known/local root-flag constraints and
cross-class table-slot overlap checks formerly supplied by serialization or
the frontend parser. Prefix replay keeps constant scratch, APPEND/unbounded
extent rules and permitted same-class slot aliases. Invalid creation leaves
private output unchanged.

The empty-root admission test uses the actual reduced owner size. Measured
public quota alignment requires three fewer16-byte timestamp rows to reach the
control-block phase after reflection; retaining dummy charges or accepting a
generic earlier out-of-memory would not prove that phase. All11 distinct
denial diagnostics and recovery remain required. These root-path changes do not
admit general compiler/JIT construction or exclude any lifetime from the cap.

Checkpoint254 replaces lossy public requirement enumeration in the worker
experiment with a private borrowed view of the complete original declarations.
Its pointer-free protocol5 carries function-name spans, original resource class,
register/space/count, root flags/eligibility/alignment, sampler mode and complete
heap/view/component classification. Execution reflection also retains entry
name, all root-constant coordinates/minimum offset, sampler-heap use, static
indices, serialized signature and side-effect flags rather than synthesizing
empty/default values in the parent. Existing stage/shape/groupshared and range
fields remain.

Checked counted tails fit a fixed test metadata arena; capacity failure is
explicit, never truncation. The parent bounds all spans/counts and validates
the current fixture's original declarations before importing the stage.
It copies metadata into its own stable owner before lending views. Overwriting
the dead worker's shared metadata, indices and requirement records must not
change the stage's signature/reflection or retained original names/alignment.
Malformed original-record and overflowed-span packets must not invoke code.
This preserves complete fields for the experimental compute fixtures; it does
not validate arbitrary signature semantics, establish general shader coverage,
make fixed test capacities production limits or admit the arena/worker lifetime.
Fallible admitted ownership and production integration remain required.

Checkpoint309 extends that fine sweep by eight public imported owners beyond
the first parent denial. Require an actual executable-arena admission failure,
then restore the original fine boundary before its retirement and metadata
recovery checks. Profile248 extends the existing service-only gate without
changing native accounting, policy, compatibility gates or deadlines.

Checkpoint308 refines the coarse recovery boundary using imports of a second
64KiB shared backing, then at most1024 public timestamp-query heaps. Binary
search finds the last successful metadata-owner count; one additional live
owner must deny compilation cleanly, and retiring exactly that owner must
restore success. Actual parent reflection/adoption failures have distinct
source diagnostics, without changing their result or liability lifetimes.
The recovered program executes while the remaining fine owners stay live,
followed by the existing retained-payload/fence/recovery oracle. Profile247
extends the service-only gate; other service phases and final policy remain
open.

Checkpoint307 reuses that public shared-buffer oracle with a synchronous
quota-held probe. The service-only compiler-admission fixture prepares a
valid empty compute program/root, retains its shared payload while imported
owners fill an explicit1GiB allowance, and requires clean public pipeline OOM
with null output and device health before/after eviction and residency.
Retire owners in bounded4MiB steps until a real compiler transaction succeeds.
Source diagnostics identify actual denied worker-window, inspection-mapping
and final startup-image admissions; preserve original errors and accounting.

The recovered program must execute a dispatch and bounded fence without the
in-process FeMe compiler DLL; the existing shared-buffer oracle then checks
retained payload/guards and backing recovery. Profile246 adds this separate
experimental service gate, not a replacement for the existing eleven-phase
fixture or approval of default worker policy. Fine-grained parent-adoption
and other equivalent quota phases plus complete loader/thread/address policy
remain open.

Checkpoint306 adds an explicit public shared-quota control, separate from the
existing eleven-phase memory-admission fixture. Repeated known-layout imports
of one4MiB shared buffer must create distinct resource owners, reach clean
E_OUTOFMEMORY within512 attempts, preserve device health and recover one
same-sized import after one owner retires. Reuse the shared-buffer copy/fence
oracle to verify193 payload bytes and3904 guard bytes after that denial,
then require fresh backing admission after imported/recorded owners retire.

The fixture explicitly selects16MiB in the compatibility package and1GiB in
the experimental service package, allowing its initialization worker before
quota filling. It does not change automatic process-cap selection or approve
the experimental worker policy. Profiles244/245 record the additional gate;
compiler_policy_final remains false. Known-layout imports conservatively
charge their actual owned extent even when physical backing is shared.
No private ledger interface, synthetic charge, large distinct-backing filler
or new foreign-layout exception is introduced.

Checkpoint305 also admits the startup dependency resolver's maximum-length
wide path through TransportStorage, using the startup image's captured
callbacks. Admit before resolving or constructing that path and release after
the dependency has been pinned and identified. Preserve the existing
dependency closure, file-identity deduplication, loader references, error
ordering and bounded inspection mapping/transfer rules.

This temporary is separate from the supervisor's shared command/path scratch:
the formatted command remains live while startup inspection resolves imports.
Do not overwrite it or change command-validation precedence to reuse that
storage. The temporary does not become part of the retained child image
allowance. Storage cleanup follows the existing free-before-retire and
retained-charge-on-failure rules.

The direct startup controls require the exact rounded path admission,
unchanged OOM/non-OOM denial results, unpublished failed image state, captured
callbacks despite descriptor poisoning, complete retirement and a subsequent
successful initialization. This removes the dependency-path array, not all
parent stack objects or the open worker loader/thread/address and policy
obligations.

Checkpoint304 moves the generic supervisor's command-line, suspended-image
path and loaded-module path buffers into one caller-admitted TransportStorage
allocation with capacity32768 wide characters. These uses are sequential;
borrow the same checked span instead of nesting independent large stack
arrays. Admission precedes the worker window and native job/process work.
Keep the original worker-path input distinct from the writable command/path
scratch and preserve existing formatting, truncation and native error rules.

The existing storage helper rounds actual backing before admission, snapshots
callbacks, frees backing before retiring its charge and retains the charge on
failed cleanup. Scratch stays alive through supervisor completion and cleanup,
but the child borrows none of it after CreateProcessW; uncertain child
retirement does not turn this parent-only temporary into retained child
backing. Denied scratch admission preserves original OOM/non-OOM errors and
rolls back before later worker resources are constructed.

This removes those three fixed supervisor arrays, not every PE-inspection
stack object, worker additional-thread/address lifetime, final compiler
policy or service-specific public quota obligation.

Checkpoint303 exposes that native route in a separate experimental
stock-runtime interposition package. The standalone
windows-warp-interposition CMake option FEME_WARP_COMPILER_SERVICE now
defaults ON (routing decision A); set it OFF for the legacy in-process
compiler package. With it ON, supply the real feme_warp_runtime.dll and its
import library through FEME_WARP_COMPILER_DLL and FEME_WARP_COMPILER_LIBRARY,
and use a separate build directory. The worker must already exist beside the
input DLL. Packaging also copies the non-System32 import closure of the shim and
worker (for example LLVM's zlib when it is a DLL) from the input DLL's
directory, so the package does not depend on whether LLVM's optional
dependencies are static or shared; a package lit test verifies that closure
resolves within the package directory and System32, matching the runtime's
restricted LoadLibraryExW search. Do not rename the compatibility DLL or mix it
into a runtime-only package. The service package reports compiler_backend
admitted-worker and compiler_policy_final true; the legacy package reports
false.

Both the shim and public harness select the service mode consistently. The
shim imports only the runtime DLL; its actual link has no compiler/IR/ORC/
Object libraries. The harness requires the runtime's exact seventeen exports,
the expected module-relative path and source revision, and absence of the
compatibility compiler DLL before and after application execution. The
default harness retains its exact twenty-one-export compatibility audit.
The harness can intentionally load independent D3DCompiler/DXC or Vulkan
components; absence of the FeMe compiler DLL is not a claim that those
independent components contain no compiler.

The generated inventory identifies admitted-worker-experimental and the
actual runtime module in schema243, versus legacy-in-process in schema242;
compiler_policy_final remains false. Twenty-two focused public controls
exercise owned/reference device/refusal contracts, raw/DXIL dispatch,
retained replay, wide image metadata, comparison/static/FP16 cube-array
samplers, counters, indirect dispatch, root validation and fences.
These controls do not establish the entire public matrix or W2 closure.

The default compatibility package's existing eleven-phase public quota gate
is unchanged. Its four-MiB fixture cannot initialize the experimental service
package: the enforced 256MiB worker private window is admitted before process
creation, and the first initialization shader returns E_OUTOFMEMORY with no
device. Preserve that failing experimental quota evidence, not a passing
classification or a reason to bypass admission. Final worker policy,
construction/loader/thread/address lifetime accounting and equivalent
phase-specific public denial/recovery evidence remain prerequisites for
default production selection.

Checkpoint302 adds an opt-in native createShader service route. The
FEME_BOOTSTRAP_WARP_COMPILER_SERVICE definition is selected only by the
runtime-only native integration target at that checkpoint; checkpoint303
also selects it explicitly in the experimental package, not by default.
Preserve stage validation and publication/ownership rules; route both
legacy words and DXIL programs through the generic admitted-stage service,
not the compute-only wrapper. Use the actual native ledger's matching atomic
transfer adapter.

Admit the maximum-length wide worker-path buffer before heap allocation and
keep its charge through deallocation. Discover the worker relative to the
runtime DLL and keep borrowed path/word storage alive through service return.
Path allocation, discovery and service errors use the existing native error
path; never retry through the direct compiler. The original direct-backend
configuration remains independently built and tested.

The native integration host imports only the runtime DLL and runtime/image/
LLVM-Support dependencies, not the compatibility DLL or compiler/IR/ORC/Object
libraries. Its deliberate ledger holds are unit admission controls, not public
memory-pressure evidence. Separately preserve the existing public quota gate.
Fixture program selection is shared with the existing isolation test to admit
original DXIL inputs without adding LLVMObject to the native host; this is
test-only borrowed input selection, not production strict-container or root
validation. No existing strict root reader is replaced.

Selecting a test route does not select final worker limits, establish full
construction/stack/address/loader accounting, change capability reporting or
integrate the production public package. Those W2 requirements remain open.

Checkpoint301 packages the existing admitted shader service and runtime leaves
as feme_warp_runtime.dll, with no compiler/IR/ORC/Object dependency. Keep the
legacy feme_warp_compiler.dll and its existing exports for direct-backend
compatibility. Share the source-revision implementation between both DLLs and
the independently linked compiler worker; a shared revision string is not a
substitute for package hash verification.

The additive compiler-service ABI is version1, independently sized/versioned
from unchanged shader bridge24. Its request carries borrowed words/path,
explicit DXIL selection, the matching atomic memory-transfer adapter and a
bounded worker deadline. Capture request and memory callback descriptors before
admission; contexts outlive derived runtime owners. Unknown flags, size/version
mismatches and invalid service inputs fail explicitly, clear output and preserve
caller Info. Preserve original non-OOM admission errors and service cleanup
precedence. There is no in-process compiler fallback. Worker discovery is
relative to the module containing the runtime export, not the host executable
or current directory.

The DLL exports the existing normalized-root execution/ownership operations,
not the legacy direct-compilation or serialized-container root-validation
exports. This does not weaken the compatibility DLL's strict container reader
or claim general serialized-root construction is compiler-free. Actual public
DDI routing and compiler-profile packaging still use the compatibility DLL
until separately integrated and validated. Existing experimental worker
limits are not thereby selected as final product policy.

Checkpoint299 shares raw RTS0 framing and structural validation between
RootSignatureView and owned RootBindingPlan conversion. The borrowed view
allocates no records, scratch or diagnostics and requires source bytes to stay
alive and unchanged. Preserve 1.0/1.1 cost/flags, parameter and range kinds,
visibility, register/table overlap, static samplers and APPEND semantics;
same-class table-slot aliases and noncontiguous/backward offsets stay legal.
The streaming cursor carries table-offset state, preserving linear projection
and the validator's existing pairwise structural checks. This changes only
an internal C++ cursor layout; rebuild consumers together.

All37 root cases pass, including four new borrowed cases and existing malformed
framing/structural controls; native compiler-free controls cover both versions,
coverage, prefixes, flags and cleared failure output. Focused controls pass
5/54.90s. The original owned container reader and its checks remain unchanged;
the public serialized-root export still depends on it. Raw decoding alone is
not compiler-free public serialized-root construction, production frontend
routing, complete admission or remaining W2 gate closure.

Checkpoint298 moves the public vertex-pipeline and UAV-clear packing exports
into FeMeWarpShaderRuntime. FeMeGraphicsRuntime contains Pipeline.cpp and
ImageFixture.cpp with only CPU-runtime/LLVM-Support dependencies; compiler/IR
readers remain in FeMeGraphics. A vertex-only pipeline has zero color
attachments and explicitly empty blend storage, avoiding the generic
constructor's otherwise unadmitted default blend-vector allocation.
Keep its owner lease until after object deallocation. The public ABI,
private protocol and existing descriptor/pipeline semantics are unchanged.

Compiler-free controls cover invalid descriptors before admission, original
non-OOM refusal, snapshotted callbacks, pipeline-only retained native ownership,
guarded clear packing and NaN normalization. Original raw/DXIL vertex service
controls execute after worker retirement and wrapper destruction with only
the public vertex pipeline retaining shader storage. Focused five-file
controls pass9.00s. This is a physical runtime-extraction prerequisite:
serialized-root validation, production compiler routing and remaining W2
admission/public quota/operation/refusal gates are still open.

Clean a936b3d2276b passes native16/202.53s and the additional DXIL vertex
fixture; all ten compute/ten vertex service cases, four direct stage cases,
six metadata/six stage-kind checks and32 signature tests pass. Actual
check-feme passes4600 expanded/1513 physical cases in587.75s,15 skipped/10
unsupported, with exact297 physical names. The physical static link adds
only FeMeGraphicsRuntime to the existing runtime leaf set and no compiler/
IR/ORC/Object libraries. Compiler exports and compiler/worker package
source/hash provenance pass unchanged.

Checkpoint297 extends private compiler protocol14 with actual conventional
stage, native group dimensions, declared signature element count and
invocation-mutex requirement. Public noncompute Info dimensions remain zero;
runtime adoption preserves the independent native dimensions. Match stage
against the source program kind and retained native groups against the final
reply, including compute Info. Preserve compute's strict dimensions,
zero-element signature and cooperative guard; noncompute guard/runtime-binding
flags must match the existing non-reference public compilation path.
A nonzero invocation-mutex requirement is rejected explicitly: these frontends
never select reference compilation, so it must not be silently discarded.

Metadata admission includes checked, aligned, count-sized borrowed signature
records and ID-sorting scratch in the retained backing. Validate the declared
count against serialized framing bounds before allocation and against decoded
count before publication. Wire-copy bounds exclude the scratch tail.
Malformed framing/enums/structural fields fail validation; actual allocation
or admission failures retain their HRESULT and normal cleanup semantics.
Compute-only requirement import remains unchanged for conventional graphics.

compileShaderWorker adopts validated conventional stages through the existing
transaction; compileComputeWorker remains strict. Original raw/DXIL vertex
controls now execute transported code with retained signature/storage and
independent guarded input/output oracles after compiled-wrapper destruction.
Non-OOM admission, descriptor snapshots, cleanup precedence and full
retirement controls cover the new path. This is not graphics pipeline or
rasterization acceptance, nor production compiler routing.
Final focused compute/vertex/raw/DXIL/general controls pass5/15.92s.
Clean71e02bfe649f additionally passes native16/215.09s and the DXIL vertex
fixture; ten compute/ten vertex service cases, six metadata and six stage-kind
checks, four direct stage cases and all32 signature tests pass. Actual
check-feme passes4600 expanded/1513 physical cases in595.93s,15 skipped/10
unsupported, preserving the exact296 names plus the new DXIL vertex fixture.
Runtime-only dependency and unchanged export audits, and compiler/worker
package source/hash provenance, pass. No production-routing or W2 closure
is implied by these experimental-service results.

Checkpoint296 introduces FeMeSignatureRuntime, an LLVM-Support-only shared
signature decoder and structural validator. ABI9 remains27 fixed DWORDs plus
semantic-name bytes per element. Owned and borrowed element models share
fields; borrowed names reference caller-retained bytes. readSignatureView
uses caller-owned record storage, clears its output on failure and publishes
only complete decoding. verifySignatureView uses separate caller-owned
ID-sorting scratch and allocates nothing with a null diagnostic stream.
The owned parser uses the same decoder and rejects impossible record counts
before reserving its vector. Structural checks are shared private helpers.

The compute reflection validator uses this API without changing its strict
eight-byte empty-signature contract or adding scratch allocation. Nonempty
transported signatures require explicitly admitted, count-sized record and
ID scratch with correct failure/retirement behavior before all-stage routing.
All32 signature cases and focused raw/DXIL/general3/16.82s pass; these do not
prove transported graphics shaders or complete compiler-memory admission.
Clean8029863ff7c4 additionally passes native16/211.92s, four direct stage
cases, ten service cases, runtime-only link/export/package provenance and
actual same-shell FeMe check-feme4599 expanded/1512 physical PASS in582.85s,
15 skipped/10 unsupported, exact295 physical passing names.

Checkpoint295 factors admitted construction into adoptShader with a
RuntimeShaderDesc carrying actual conventional stage identity. Preserve
resource/group/shared/signature/guard fields and their admitted storage.
Imported requirements remain compute-only, matching the existing public
frontend; HasBindings follows the actual stage. adoptComputeShader remains
strict and rejects noncompute descriptors. Snapshot callback descriptors before
construction admission so callbacks may overwrite their source descriptor
without changing subsequent admissions or retained release behavior.

Four trusted-descriptor controls prove native vertex execution after wrapper
destruction, retained signature lifetime, poisoned source callbacks, E_ABORT
control-block refusal and strict-compute/unsupported-stage cleanup. Focused
raw/DXIL/general controls pass3/16.08s. This is not a transported-vertex proof:
the producer/transport still require stage-aware info and serialized signature
validation before those descriptors can be supplied. Compute wire checks and
all other W2 acceptance gates remain unchanged.
Clean0f175d5d5149 passes native16/210.19s, four direct stage cases, ten
standalone service cases, runtime-only link/export/provenance checks and
actual same-shell FeMe check-feme4595 expanded/1512 physical PASS in595.01s,
15 skipped/10 unsupported, exact294 passing names.

Checkpoint294 separates WarpCompilerWorker.cpp from the test facade and builds
feme-warp-compiler-worker.exe. The service resolves the sibling executable
relative to the module containing a supplied address, never the current
directory or implicitly the process executable. Caller-owned path storage
must fit both the containing module path and sibling leaf; invalid/truncated
requests fail explicitly. Native startup inspection still pins and admits the
resolved image/dependencies. An actual DLL-relative control distinguishes the
new lookup from executable-relative discovery.

Compiler-profile packaging requires the worker beside the input compiler DLL,
tracks both files for relinking and copies both beside the packaged UMD.
Build the worker target before configuring the package. --revision exposes
worker source provenance; do not infer matching source merely from adjacency.
Focused raw/DXIL/general controls pass3/15.82s with matching packaged worker
hashes. The worker preserves existing transaction/diagnostic semantics and
experimental limits. All-stage validation and production routing remain open.
Clean38d00ddba87c passes native16/206.67s, ten standalone service cases,
runtime-only links/unchanged exports and exact packaged compiler/worker
hashes/source provenance. Actual same-shell FeMe check-feme passes4595
expanded/1512 physical cases in594.72s,15 skipped/10 unsupported, exact293
passing names. Standalone GUI worker provenance uses explicit waited process
capture and requires nonempty output.

Checkpoint293 composes admitted generic artifact ownership, worker supervision
and compute adoption into FeMeWarpCompilerService. Snapshot request, Info and
callback descriptors before the first admission callback. Input words/path
remain borrowed through return; successful runtime ownership retains captured
callbacks, whose context must outlive the shader. Admit the artifact's rounded
physical backing before placement construction and keep it charged through
destruction/free.

Adopt into private RAII ownership during completion, but publish output only
after supervisor cleanup succeeds. On failure preserve caller Info and leave
output null. Adoption failure wins over subsequent cleanup failure; successful
adoption followed by failed cleanup destroys the unpublished shader.
Raw/DXIL controls exercise poisoned descriptors, workspace-only execution,
cancellation/recovery, adoption/late-cleanup/combined failures and first-owner
admission refusal. This private service remains compute-only; it does not
replace the public all-stage frontend or select new product limits.
Clean2175aa996e11 passes native16/283.18s and ten standalone raw/DXIL
service cases, runtime-only link/export/provenance checks and actual
same-shell FeMe check-feme4595 expanded/1512 physical PASS in796.41s
(15 skipped/10 unsupported, exact292 passing names).

Checkpoint292 extracts the actual HRESULT job into FeMeWarpCompilerSupervisor.
The caller supplies an admitted artifact, explicit worker path/private-transfer
adapter and scoped completion/packet/ready callbacks. Startup image
inspection/pins, native handles and typed retirement also use explicit
callbacks/cleanup accounting, not bootstrap-ledger identity, test globals or
test job helpers. Owner creation, executable-relative discovery, fixture
oracles/execution and diagnostic mode selection remain in the test facade.
The runtime-only boundary adds no compiler/IR/ORC/Object dependency.

Count native cleanup failures locally for every job, even without an external
counter. Later cleanup turns success into E_FAIL but never replaces an earlier
primary error; merge counts into an optional caller counter after native job
resources retire. Input/path remain unchanged and context/counter remain valid
through return. Completion may consume the admitted artifact owner; borrowed
reply/accounting references cannot escape the callback. Suspended image
identification follows the caller path's leaf name case-insensitively; loaded
image identities still match pinned files.

Six invalid direct requests prove no admission callback runs. Two actual
counter-free generic jobs preserve cleanup-only E_FAIL and earlier E_ABORT
despite native close failure, restore imports/handles and retire all charges.
Existing eleven typed/sealed controls and startup/window cases pass in the
three-file focused run,5.94s. These are experimental compute-worker mechanisms,
not product limits, packaging or actual frontend routing. Preserve all supported
shader stages when integrating. Full construction/stack/address/loader
admission and W2 public quota/operation/refusal gates remain open; no ABI,
protocol, profile or selected policy changes.

Ready/packet status callbacks require S_OK for success. Packet transfer also
preserves S_FALSE for a zero-address symbol request with one newly recorded
artifact symbol miss; this is the existing negative-lookup wire reply, not
successful symbol resolution. Normalize other positive results to
E_UNEXPECTED before continuing/replying, preserving
that primary failure through cleanup. Two additional real counter-free
worker cases cover both paths with native close failure and complete
restoration; focused three files pass5.31s.

Clean44e1883e56d1 passes native16/211.90s, nine original transports/90 plans,
twelve owned transports/72 cases/plans and all12 fixture-independent native
entries with complete retirement. Runtime-only supervisor/window links,
unchanged compiler exports and matching main/package DLL/source provenance
pass. Actual same-shell FeMe check-feme passes4595 expanded/1512 physical
cases in620.37s,15 skipped/10 unsupported, exact291 names. The subsequent
c7181daf626b positive-callback correction is validated separately by the
focused three-file5.31s run; comprehensive evidence remains pinned to44e1883e56d1.

Checkpoint291 moves the actual supervisor's executable sections, retained
reflection/ranges, module inventories/pins, native protection/unwind
registration, validation and runtime descriptions into
FeMeWarpCompilerArtifact. Explicit caller callbacks and cleanup accounting
replace bootstrap-ledger/test-global identity in that component. Inline
section storage is replaced by counted arena plans, not a production cap.
All physical scratch/arena storage remains admitted; failed release retains
its charge. Fixture identity/execution and missing-symbol injection remain
outside the component.

Runtime-description handoff seals all further transfers before allocation,
module pinning or mutation; repeated descriptions do not rewrite converted
range storage. The existing packet-count guard and its control allowance are
independent of fixture binding counts. The direct generic transaction rejects a
valid symbol request after handoff without side effects, then executes
through retained runtime ownership after the reply retires. Focused three
files pass12.55s, including general-compute and existing native fault/lifetime
controls. Full supervisor/frontend extraction and remaining W2 gates stay
open; no ABI/protocol/profile or selected policy changes.

Clean5ac464659248 passes native16/253.82s, nine original transports/90 plans,
twelve owned transports/72 cases/plans and all12 fixture-independent native
entries with complete retirement. Sealed handoff, standalone controls, exact
runtime-only artifact/supervisor links, unchanged window link/exports and
main/package DLL/source provenance pass. Actual same-shell FeMe check-feme
passes4595 expanded/1512 physical cases in756.26s,15 skipped/10 unsupported,
exact290 names. This is checkpoint evidence, not W2 completion.

Checkpoint290 separates actual worker transaction HRESULT/ownership from the
fixture completion oracle. A scoped completion callback may move admitted
artifact ownership into runtime storage, but shared reply/accounting references
are valid only inside that callback. Successful compute/artifact metadata is
revalidated after worker retirement. Preserve earlier primary errors; if later
cleanup alone fails, return E_FAIL rather than success and retain the native
cleanup diagnostic. Path, startup/loader verification and job-limit helpers
also preserve HRESULT. Native events are checked individually before proceeding.

Eleven direct controls cover input framing, calibration, compile, invalid
program, unrelated worker exit, active timeout, bounded worker OOM, generic
adoption and native cleanup failure. Generic adoption deliberately disagrees
with the fixture's group-size selector, overwrites the shared reply and
dispatches through retained runtime ownership after transaction retirement.
Existing admission controls now assert exact native/callback HRESULTs.
Focused two files pass5.35s. This is still internal experiment code with
diagnostic modes/global cleanup accounting, not an extracted production
supervisor or frontend route. Preserve existing noncompute compiler stages
when integrating that route; all remaining W2 gates/policy stay unchanged.

Cleanb24637f760e4 passes native16/223.21s, nine original transports/90 plans,
twelve owned transports/72 cases/plans and all12 fixture-independent native
entries with complete retirement. Standalone11 typed-transaction controls,
exact runtime-only links, unchanged exports and main/package DLL/source
provenance pass. Actual same-shell FeMe check-feme passes4595 expanded/1512
physical cases in946.87s,15 skipped/10 unsupported, exact289 names.
This is checkpoint evidence, not W2 closure.

Checkpoint289 preserves HRESULT throughout actual startup image parsing,
dependency inspection, temporary mappings, growth/opaque-token transfer and
retained admission. Native file/query/mapping errors remain native errors;
invalid image framing returns invalid data rather than OOM. Inspection cleanup
preserves the primary failure, reports native cleanup errors and retains the
charge whenever the backing cannot be retired.

Direct controls preserve E_ABORT at first inspection/final startup admission
and forced growth/transfer, native invalid-handle and malformed-span results,
reentrant callback snapshots, repeated-initialization rejection and retirement.
Existing bounded-inspection controls now assert precise admission/cleanup
HRESULTs. Focused two files pass2.96s. All dependent calls explicitly interpret
S_OK. This does not yet expose a complete generic supervisor or production
frontend; remaining W2 gates and the selected policy remain unchanged.

Clean5ea9f23ead73 passes native16/195.74s, nine original transports/90 plans,
twelve owned transports/72 cases/plans and all12 fixture-independent native
entries with complete retirement. Main/package provenance, matching DLLs,
unchanged exports and exact runtime-only links pass. Actual same-shell FeMe
check-feme passes4595 expanded/1512 physical cases in734.12s,15 skipped/
10 unsupported, exact288 names. This is checkpoint evidence, not W2 closure.

Checkpoint288 makes actual process-attribute/shared-mapping ownership reusable
in FeMeWarpCompilerLaunchStorage. Both owners return callback/native HRESULTs,
without a compiler/IR/ORC dependency or bootstrap-ledger identity. Shared
transport rounds its own extent; both capture caller admission before native
allocation and preserve charge-through-cleanup. Attribute-list deletion
precedes backing release. Failed native release or unverified worker retirement
retains its admitted charge.

Four direct cases exercise E_ABORT, reentrant callback-source poisoning,
rounded active accounting, repeated-initialization rejection and retirement.
The actual supervisor uses these owners. Existing native allocation/cleanup
fault controls additionally assert precise HRESULTs: Win32 allocation failure
is not relabeled callback OOM, and cleanup access denial remains distinct.
Focused two files pass3.10s; actual external-DXIL transport retains workspace
dispatch, unwind, recovery and unchanged accounting. This does not yet provide
complete startup/inspection/transaction HRESULT propagation or production
frontend routing. Other W2 gates and the selected policy remain unchanged.

Clean8db012d053c9 passes native16/206.54s, nine original transports/90 plans,
twelve owned transports/72 cases/plans and all12 fixture-independent native
entries with complete retirement. Main/package source provenance, matching
DLLs, unchanged exports and exact runtime-only links pass. Actual same-shell
FeMe check-feme passes4595 expanded/1512 physical cases in726.79s,15 skipped/
10 unsupported, exact287 names. This is checkpoint evidence, not W2 closure.

Checkpoint287 separates successful compute-info validation from fixture
expectations. The reusable protocol component checks the active bridge/artifact/
wave contract, compute stage, exact native-entry flag and no cross-process
input-only callback pointer. Logical Direct3D dimensions must be nonzero,
within1024/1024/64 and within1024 total threads. Division before multiplication
avoids overflow. Partial SIMD waves and legal groups absent from the fixtures
remain valid.

The actual supervisor uses this predicate, then separately applies its
test-only group-size oracle. It no longer accepts incompatible nonzero artifact
versions or nonbinary native-entry flags. Twenty-seven focused accept/reject
cases and focused four files pass54.84s, including actual general/native-heap
retained execution/adoption. The helper allocates no storage and adds no
compiler/IR/ORC dependency. It is not complete transaction validation or
production frontend routing. Other W2 gates, public ABI, protocol13, profile
and selected policy remain unchanged.

Clean71f07dd746aa passes native16/207.31s, nine original transports/90 plans,
twelve owned transports/72 cases/plans and all12 fixture-independent native
entries with complete retirement. Rebuilt main/package provenance, matching
DLLs, unchanged exports and exact runtime-only links pass. Actual same-shell
FeMe check-feme passes4595 expanded/1512 physical cases in565.37s,15 skipped/
10 unsupported, exact286 names. This is checkpoint evidence, not W2 closure.

Checkpoint286 moves joined-worker terminal HRESULT classification into the
small FeMeWarpCompilerProtocol component. The actual supervisor calls this
shared implementation rather than retaining its own result-selection oracle.
Preserve native negative compile errors and parent transfer errors. Only the
matching native exit plus recorded allocation-failure marker establishes tagged
worker OOM. Unrelated exits and confirmed timeout termination remain distinct.

Validate protocol identity and binary terminal markers before classification.
Reject a returned success record with a contradictory allocation-failure marker.
Positive nonzero compile/transfer/calibration statuses become E_UNEXPECTED,
not success or fabricated OOM. These operations allocate no storage and add no
compiler/IR/ORC dependency. Classification alone does not validate successful
shader metadata, artifact ownership or the whole transaction.

Seventeen focused status cases and the existing actual worker controls use the
same implementation. Focused two files pass3.15s; actual external-DXIL transport
retains workspace dispatch, unwind, recovery and unchanged accounting. Generic
successful-reply validation, production frontend routing and other W2 gates
remain open; the public ABI, protocol13 and selected policy are unchanged.

Clean9b12c61f1201 passes native16/201.68s, nine original transports/90 plans,
twelve owned transports/72 cases/plans and all12 fixture-independent native
entries with complete retirement. Main/package provenance, matching DLLs,
unchanged exports and exact runtime-only links pass. Actual same-shell FeMe
check-feme passes4595 expanded/1512 physical cases in601.20s,15 skipped/
10 unsupported, exact285 names. This is checkpoint evidence, not W2 closure.

Checkpoint285 separates reusable protocol declarations and general artifact
admission from test-fixture interpretation. WarpCompilerProtocol.h contains
the unchanged native protocol13 enums, arena/packet records and shared message.
It is a private Windows transport contract, not a new public compiler ABI or
production frontend.

Generic artifact admission requires complete received metadata and canonical
compute reflection, executable entry containment/protection and unwind metadata.
Binding identities are validated by the canonical reflection contract, not
hardcoded fixture shapes. Legacy import/owned execution tests retain their
separate fixture-shape oracle. Actual retained entries remain transport-valid
after a fixture-selector-only change while that execution oracle rejects; the
selector is restored before adoption. Native-heap capability metadata and its
existing runtime pre-execution refusal remain unchanged. Counted metadata also
rejects incomplete framing and recovers without allocating. Final focused four
files pass48.89s. Generic worker transaction/HRESULT behavior, production
frontend integration and the other W2 gates remain open.

Clean defecf21a588 passes native16/202.56s, nine original transports/90 plans,
twelve owned transports/72 cases/plans and all12 fixture-independent
native-entry controls. Rebuilt main/package provenance, matching DLLs,
unchanged exports and exact runtime-only supervisor/window links pass.
Actual same-shell FeMe-preflight check-feme passes4595 expanded/1512 physical
cases in569.50s,15 skipped/10 unsupported, exactly284's physical names.
These regression results do not close production compiler admission or W2;
retain build-rel\w2-v285-*.

Checkpoint284 extends captured caller admission to the actual supervisor's
retained image/initial-stack allowance and temporary bounded inspection maps.
For mapping growth, reserve an extension before increasing its enforced address
extent. Transfer only extension payload into the existing mapping lease; its
own token remains charged until destruction, not invented retained padding.
Keep backing/token charges on failed unmap/close or unverified worker retirement,
alongside the existing native file/module pins.

The private transfer operation must match the caller's opaque token format.
Select the native adapter automatically only when the complete Reserve/Release
callback identity matches the native adapter. Otherwise require an explicitly
paired private transfer callback before any admission. This adds no field to
the public memory-callback ABI. First-inspection and final-startup E_ABORT
controls create no process, unwind prior leases and recover with a real worker.
Existing exact-fill/growth/failed-unmap and close/join checks include actual
token storage. Focused three files pass4.12s; actual external-DXIL transport
verifies552730704 retained-fault and946536568 precreation charges. Generic
production supervisor/frontend integration and the other W2 gates remain open.

Clean9d4c7dd0646d passes native16/201.66s, nine original transports/90 plans,
twelve owned transports/72 cases/plans, rebuilt main/package provenance,
matching DLLs, unchanged exports and exact runtime-only supervisor/window links.
Actual same-shell FeMe-preflight check-feme passes4595 expanded/1512 physical
cases in569.99s,15 skipped/10 unsupported, exactly283's physical names.
These regression results do not close production compiler admission or W2;
retain build-rel\w2-v284-*.

Checkpoint283 applies captured caller admission to the actual compiler
supervisor's enforced worker window, shared transport and process-attribute
backing. (Under routing decision A, the worker window and startup-image
extents are no longer charged because the worker job limit bounds them. The
transport and process-attribute charges remain. The runtime service now uses
one persistent serialized worker per process with a 1 GiB job limit. Its fixed
session overhead is uncharged; each job charges its transport, and any unclean
or out-of-memory job retires the worker.) The artifact factory snapshots
callbacks before the first potentially
reentrant admission. Reuse that captured identity for every subsequent launch
allocation; mutating the caller's original callback struct must not redirect
allocation or retirement. Process attributes reuse TransportStorage, deleting
the initialized attribute list before its backing retires.

The native adapter's token cost is real additional storage, not a reduction in
the enforced worker ceiling or mapping extent. Failed free/unmap/handle close
or unverified job retirement keeps the corresponding backing/token charge.
Release worker allowance only after verified retirement, including the native
process's signaled state. Non-OOM callback denials at all three launch-storage
phases create no process, unwind prior leases and permit a fresh real worker.
Focused three-file controls pass3.49s; actual external-DXIL transport verifies
552730688 retained-fault and946536544 precreation charges. Startup/image-
inspection ownership still uses the native ledger; this does not establish a
generic production supervisor, frontend integration or W2 closure.

Clean4730f6564d3e passes native16/204.33s, nine original transports/90 plans,
twelve owned transports/72 cases/plans, rebuilt main/package provenance,
matching DLLs, unchanged exports and exact runtime-only supervisor/window links.
Actual same-shell FeMe-preflight check-feme passes4595 expanded/1512 physical
cases in763.42s,15 skipped/10 unsupported, exactly282's physical names.
These regression results do not close production compiler admission or W2;
retain build-rel\w2-v283-*.

Checkpoint282 supplies a private supervisor transfer operation alongside, not
inside, the unchanged public Reserve/Release callback ABI. CompilerMemoryLease
lives in a small LLVM/compiler/IR/ORC-independent component with unchanged
layout. Both leases must use the same captured callback identity; failure leaves
both opaque tokens and liabilities unchanged. A whole move may consume the source
token. Native splitting creates a destination token from allowance already made
unused at the source, not a new unadmitted allocation. Transferred bytes include
the destination's actual token storage.

Reduce an enforced stopped-worker ceiling before splitting its reservation into
worker and parent backing. Floor the resulting ceiling to the actual system
page size before checking current private usage; reject zero. Windows applies
this rounding itself. Keep the rounding residue in the worker reservation until
join instead of assigning nonexistent padding to the destination. On parent
allocation failure, merge the complete destination reservation/token into the
source, retire that token, then restore the previous worker ceiling. Never drop
the global charge or briefly expose live allowance to another consumer.

The normal/cancellation/delayed-retirement stopped-worker controls now execute
this path through the same caller leases at a full process budget, preserving
real arena guards and charged-through-free retirement. This establishes that
private partition mechanism, not the integration of the production compiler
frontend or general process/image/additional-stack/address lifetimes.

Clean92c9eca38da1 verifies this boundary with native16/205.75s, nine original
transports/90 plans, twelve owned transports/72 cases/plans, matching rebuilt
main/package DLLs, provenance and unchanged exports. Exact link audits keep the
supervisor compiler/IR/ORC/Object-free and the window dependent only on the small
memory component among FeMe libraries. Actual same-shell FeMe-preflight
check-feme passes4595 expanded/1512 physical cases in885.02s,15 skipped/
10 unsupported, exactly281's physical names. These are prerequisite regression
results, not production admission or W2 closure; retain build-rel\w2-v282-*.

Checkpoint281 extends the same callbacks to the artifact self-owner and code
arena. Snapshot callback identity before the first potentially reentrant
reservation. A temporary TransportStorage owns the self mapping until placement
construction succeeds; destruction first moves that ownership out, then runs the
artifact destructor, and only then releases the self mapping. Its member storage
must never deallocate the object while member/destructor code still needs it.

Code-arena release follows unwind-table retirement. Retain the code mapping,
imports, metadata and their callback-token liabilities if native unwind cleanup
fails. Native deallocation failure retains the corresponding backing/token
charge. Count self/code tokens alongside metadata/import tokens in all exact
quota, overlap, retirement and native precreation controls. Tests deny owner and
arena callbacks with non-OOM errors and mutate the source callback struct during
the first successful reservation, proving both the factory snapshot and captured
release identities. This does not move process/worker/shared-transport/startup
reservations or the production frontend onto the caller-budgeted supervisor.

Checkpoint280 extends the artifact's copied callbacks to retained import-handle
backing and temporary executor-module inventory. Reuse TransportStorage rather
than introducing another native allocation/lease implementation. Typed growth
admits the whole replacement while the old mapping and token remain charged,
copies live handles, then retires the old backing. Callback denial leaves the
old view intact. Failed native release retains the old charge and propagates its
actual error; a successfully allocated replacement remains owned and charged.

Include every native callback reservation token in overlapping growth, exact
quota fills, failed-free retention and owned-artifact retirement. Exercise both
import and inventory callback denial, not only a direct storage test. Copy the
artifact callback identity before borrowing it for subsequent allocations, and
retain each successful lease's original release identity. Import-handle backing
does not account for the mapped DLL images themselves: loader/image lifetimes,
other artifact/process/worker reservations and production compiler integration
remain separate requirements.

Checkpoint279 moves retained metadata backing into caller-admitted
TransportStorage. Reserve actual allocation-rounded mapped bytes before the OS
allocation; retain copied callback identities until backing retirement. A native
allocation failure rolls its reservation back with its real HRESULT. A failed
free abandons neither backing liability nor the callback's reservation-token
liability: both remain charged. Clear borrowed reflection views before releasing
the mapping, as before. Artifact factories copy injectable metadata callbacks.

Native callback adapters separately charge their actual reservation-token
storage; do not mistake mapped bytes alone for complete callback cost. Calibrate
denials and retirement against both, and preserve non-OOM failures. Tests mutate
the caller's callback struct after successful reservation to verify that final
release uses the captured original identity. This is the metadata owner, not a
claim that artifact/import/process/worker reservations already use caller
callbacks or that the production frontend has moved out of process.

Checkpoint278 extracts reusable private compute reflection from fixture
declaration checks. Protocol13 uses canonical (space, register, namespace)
ordering for execution ranges and original requirements; duplicates retain their
individual function-name spans. Finite heap prefixes are dense in that order.
Unbounded ranges retain reflection-row indices, not compile-time physical slots.
Exact counted-view equality prevents consumers from observing an unvalidated
tail when a declared count is shorter than its retained view.

Validate canonical rows with a linear merge, not pairwise scans of unbounded
metadata. Check spans/signature, booleans/enums, root-constant span and shared
alignment, original resource classification, register endpoints, disjoint source
and finite physical ranges, heap extents and matching original declarations.
The shared component borrows only stable admitted views and allocates nothing.
Do not infer original-record uniqueness from normalized execution ranges:
multiple reachable helpers may legally use the same declaration.

Actual retained runtime execution now covers two helper-owned declarations of
one structured SRV with stride12, alongside typed SINT SRV, CBV and raw UAV
bindings. Query every original requirement; the test root reader deduplicates
binding identities rather than removing original records. Owned denial/error/
recovery and guarded data/rebinding/cancellation/unwind checks remain required.
This establishes reusable canonical compute reflection and that execution
case, not arbitrary object/code/import/signature lifetimes or public production
compiler-worker integration.

Checkpoint277 carries the compiler's separate native image/sampler-heap
classification in private protocol12. Reserved bound image/sampler heap counts
do not imply direct ResourceDescriptorHeap/SamplerDescriptorHeap use. Validate
the wire boolean and project it into the owning runtime descriptor; retain the
actual compiler classification rather than a default or heap-size inference.
Real direct-image/direct-sampler DXIL fixtures verify preservation through owned
adoption and pipeline retention, including all six denial/error/recovery cases.
The retained runtime must preserve its existing pre-execution refusal, not
silently execute an unsupported binding mode. Synthetic metadata tests reject
non-boolean/mismatched flags and check descriptor projection. This is capability
metadata preservation, not native direct-heap support or a new public refusal
policy; general transport and production UMD integration remain outstanding.

Checkpoint276 extends that owned runtime path to the existing bound/groupshared,
resolved-CRT, mixed image/sampler/CBV and65-SRV-wide compute fixtures. Construct
production input bindings from their live private test descriptors and use the
same independent content/guard/rebinding/null/denial/cancellation/unwind/recovery
oracles as direct execution. Record actual production HRESULTs, not synthesized
direct-guard callbacks. Derive immutable workspace capacities from retained heap
reflection; refresh borrowed descriptor values on each dispatch.

After transferring the outer owner and dropping shader/caller pipeline refs,
enumerate all imported requirements and validate root addresses through public
runtime APIs. Normalized root checks cover matching roots, mismatches, reader
failures and recovery using those same retained counted records. The workspace
keeps every view and executable/import owner alive until final release. Wide
native fixture input storage is two admitted counted mappings, distinct from
production prepared heaps. These proofs cover nine finite transported shapes,
not the public UMD compiler-worker boundary or arbitrary shaders/signatures.

Checkpoint275 adds private owned compute-artifact adoption to the compiler-free
production runtime. The transport must first validate the native entry,
reflection, signature and counted original requirements. An owning descriptor
then transfers its already admitted backing into a separately allocated
ExecutableStage. All borrowed reflection/signature/requirement views must refer
to that owner. Never give ownership of the outer fixture to its own embedded
optional stage: destruction would recurse through the enclosing object.

Admit the exact shared-shader/executable-stage headers, compiled wrapper and
allocator-measured shared control block before allocating them. The runtime
requires memory callbacks and consumes the descriptor on success or failure.
Preserve actual callback HRESULTs and leave failed output handles null and
shader info unchanged. Confine control-block exception translation to a small
runtime-only ownership library; do not add compiler/JIT dependencies or enable
EH throughout runtime code. Compiler-owned original binding containers remain
supported; imported wrappers instead project the retained counted reader,
including serialized-root checks in the compiler frontend.

The empty DXBC/DXIL controls relinquish their outer artifact owner before any
pipeline/workspace use. The workspace becomes the remaining wrapper owner;
private entry name/signature, generated unwind, cancellation and recovery stay
valid after shared-memory overwrite. Final release unmaps code, metadata and
the transport owner, removes unwind lookup and restores the entire allowance.
Three independent admission-denial controls, a non-OOM callback failure and
malformed callbacks check rollback before fresh successful adoption. These are
owned empty-stage controls, not bound/mixed/wide production dispatch, a general
transport security contract or complete production worker integration.

Checkpoint274 separates the actual production compute runtime from compiler
construction. A shared private ownership/layout header and compiler-free static
runtime library provide shader-wrapper publication, retained compute pipelines,
normalized root/binding queries, prepared workspace ownership and dispatch.
The compiler frontend retains DXBC/DXIL import, code generation, serialized-root
parsing, vertex pipelines and clear packing. It calls the same runtime wrapper
publication helper; no public export, bridge version or admission policy changes.
Static consumers use an explicit declaration annotation rather than importing
the compiler DLL.

The compiler-free supervisor links this production runtime, image helpers and
Direct3D compute planning, without LLVM IR, Object or ORC libraries. Actual empty
DXBC/DXIL entries transported from a retired worker execute through production
pipeline/workspace APIs. Drop the shader and caller pipeline references before
dispatch so the workspace is the remaining runtime wrapper owner. Check real
generated-frame unwind, cancellation, recovery and restoration of wrapper/
workspace charges. The fixture explicitly retains its outer artifact throughout;
its stage alias borrows that live owner without allocating a control block.
This tests runtime wrapper retention, not general production adoption or
artifact ownership after the fixture's outer owner retires. Bound/mixed/wide
production-runtime dispatch, general metadata/adoption and worker/callback
integration remain required.

Checkpoint273 shares the production compute binding-query and root-buffer
address checks through a compiler-free counted requirement reader. The same
view supplies normalized root validation. Compiler-owned original declarations
and validated private transported records project into this reader without
copying or allocating another table. Keep the owner and reader alive and
unchanged through each call; never import a function pointer from wire data.

The public bridge retains its stage/handle/input checks and existing HRESULT,
end-of-enumeration and output-preservation behavior. Query fields retain
resource namespace, register/space/count, physical heap, buffer kind/stride,
image kind, sampler mode and typed component classification. Root addresses
retain CBV alignment, structured strides (including non-power-of-two12),
64-bit register-end arithmetic and null-address semantics. The counted storage
fixture checks65 rows and register-edge/CBV/invalid-reader cases; actual
empty/buffer/mixed/wide transported stages use this same consumer after
worker retirement and shared overwrite. This removes a production metadata
consumer dependency on compiler-owned containers, not their current ownership
or the remaining production worker/adoption and lifetime-admission boundary.

Checkpoint272 additionally executes a finite DXIL compute fixture with65
distinct live SRVs and one UAV, preserving66 ranges, original requirements and
static indices through worker retirement and shared overwrite. Use count-sized
admitted native storage for buffer records, logical binding rows and the
physical invocation heap. Verify the complete live charge and post-invocation
restoration rather than treating metadata admission as invocation admission.

Distinct input values and weights provide an independent scalar oracle that
detects binding permutations. Guarded original/replacement banks check rebinding,
read-only inputs, denied access, cancellation and recovery; retain generated-code
unwind and malformed-metadata controls. This is real beyond64-row execution for
one finite compute shape. It does not establish general signatures/shaders,
public broker quotas or production isolation.

Checkpoint271 removes the candidate's inline64-row range/requirement/index
arrays. Protocol11 uses a checked canonical aligned row prefix and the existing
name/signature byte tail. Derive wire bytes from the scalar counts, append
aligned native converted-range storage and admit the complete rounded mapping
before allocation. Start trivial typed-row lifetimes before copying wire
representations. Keep counted private views stable through stage retirement
and reset all views before freeing or retaining backing after cleanup failure.
The normalized-root fixture reader uses the counted original requirements
directly, without another fixed scratch table.

The65-row storage control checks all three wire tables, native conversion and
root validation without shader execution. Its wire bytes exactly fill one
packet; native converted rows force a second allocation-granularity unit.
The separate beyond64KiB name/signature transport remains. This establishes
counted storage and preserves real empty/bound/mixed execution, not general
shader/signature acceptance. Fixture descriptor heaps and full lifetime/
production/public integration remain required.

Checkpoint270 replaces the candidate's inline64KiB metadata byte arrays with
actual-sized worker staging and admitted native parent storage. Protocol10
carries64-bit entry/signature/function-name spans. Snapshot the reflection
header before admitting the declared allocation-rounded extent, then accept
only consecutive nonempty packet-sized byte copies. Do not validate or import
incomplete metadata; validate completed spans/signatures and original records
against the private header and bytes, not a mutable shared-header revision.
Apply malformed-metadata fixture mutations before transmission.

Keep the native bytes alive through the stage's borrowed resource/signature
views. Shared-header/payload overwrite must not alter retained names, fields or
signature. Reset views before free/retained cleanup, preserve charge on failed
free and make repeated release safe. Reuse the native row allocator for trivial
byte elements rather than introducing a second admission/cleanup mechanism.
The worker's variable staging remains covered by its existing private window.
Actual byte demand, not packet size, determines parent storage.

Standalone coverage includes an actual two-packet extent beyond64KiB, short
quota without allocation, native-error rollback, overflow, incomplete/bad
packets, private-header/span/signature validation and failed-free retention at
an exactly full software ledger. This is not large-shader execution. The
candidate still has64-row range/requirement/index and fixture invocation/root
tables; counted rows, general signature coverage, complete lifetime accounting
and production/public integration remain required.

Checkpoint269 removes the candidate executor's fixed64 import slots and256
module-enumeration entries. Query the actual required enumeration extent,
pre-admit allocation-rounded native rows and grow before querying again if the
live inventory outgrows that storage. Pin storage also grows from actual demand.
Reserve new backing while old backing remains charged, copy used rows and
retire old backing before its charge. A failed free retains its charge and
reports failure without losing the live copied rows.

Pre-admit room for both temporary lookup/target references before acquiring
them. Keep failed-cleanup references for retirement, retain pin metadata on
unverified unwind/module cleanup, and free ordinary metadata only after its
references retire. Explicitly propagate native allocation/enumeration/cleanup
failures, without success-shaped zero-error results. This is metadata/reference
admission, not proof of accounting for newly loaded DLL mappings.

Remove the unrelated fixed binding-count allowance from symbol handshakes.
Bound the entire experimental transaction by elapsed time instead of restarting
the wait allowance after every message. The timeout fixture actively resolves
real parent symbols until its one-second deadline terminates the job, retaining
allowance through actual retirement. Other fixture transactions use30 seconds
overall. These test deadlines are not product shader/resource limits.

Standalone tests cover native rows beyond the old slot limit, overlapping
growth, short quota, native error8, overflow, exact-full admission and failed
cleanup charge retention. Seventy real repeated symbol references survive and
retire under the software allowance; no mass DLL load or host pressure is used.
General reflection/signature/binding transport, complete loader/stack/address
accounting and production/public integration remain required.

Checkpoint268 forwards the prospective object buffer into the optional COFF
memory-manager factory. Inspect that actual object before requesting an arena,
and carry its source-section count plus one possible common-symbol section in
private protocol9. RuntimeDyld emits each source section at most once per
object; COFF stubs/import slots stay inside those sections, and the supported
COFF backends do not allocate a separate GOT or IFunc section. This is an upper
bound for this object's rows, not a fixed shader limit or multiple-object proof.

Allocate count-sized section rows inside the already-precharged native arena,
in a separate RW metadata tail. Include checked row bytes and object-derived
per-section padding in its capacity. Round the tail to allocation granularity,
preserving the preceding shared slab's supported alignment, and keep code
requests/protections and shared work outside that tail. Reset the row view and
count before freeing or retaining failed backing, including when stage teardown
and artifact destruction both release storage. Only cleanup-fault fixtures
retain32 inline rows. Transfer accounting must represent the larger row count.

The existing CPU recovery regression verifies a real nonempty COFF buffer at
the factory. Standalone arena tests reject zero and unrepresentable counts,
then allocate/describe/copy/finalize65 sections with guards and RW metadata at
an exactly full software ledger, preserving native-error rollback, duplicate
stability and charge through actual free. This tests storage and protocol,
not execution of a65-section shader. Count-sized imports/reflection/signatures/
bindings, multiple objects and general common/synthetic execution, complete
worker lifetimes and production/public integration remain required.

Checkpoint267 removes the fixed16MiB code-arena allocation from actual worker
transports. Private protocol8 carries RuntimeDyld's declared code/read-only/
read-write storage sizes and maximum alignments before section allocation.
The parent validates alignment and checked arithmetic, adds an explicit upper
bound for per-section alignment gaps, canaries and protection-page rounding,
and reserves the resulting allocation-rounded capacity before native allocation.
That overhead is derived from the fixture's enforced32-section capacity, not
a shader-byte scratch multiplier. The existing64KiB shared-work slab remains.
Section requests and copies remain bounded by the actual admitted arena.

Actual transport arenas are admitted on demand after child creation, not charged
as an unrelated fixed16MiB precreation allocation. The worker's full enforced
private window, startup inventory, transport and parent owner still precede
creation. The original16MiB arena remains only in isolated cleanup-fault fixtures.
Standalone plan tests reject malformed alignment and overflow before allocation,
deny a one-byte-short quota without a native call, preserve an actual injected
native allocation error and rollback, and admit a computed arena exceeding the
old limit at an exact full ledger through native free. A second reservation
cannot replace a live arena. This32MiB declared-capacity test is allocation
evidence, not proof of executing a shader of that size.

This is one-object calculated arena admission, not general fallible transport.
Count-sized section/import/reflection/signature storage, general multiple-object
and synthetic/common handling, complete worker lifetimes and production/public
integration remain required. Fixed fixture capacities do not become product
limits and the conservative residency contract is unchanged.

Checkpoint266 extends the experimental precreation allowance to pinned static
DLL dependencies. Resolve already-loaded names and API-set hosts by balanced
module references; inspect other ordinary imports from pinned System32 files
without running their initialization. Windows can additionally load apphelp.dll
without a PE import, so the candidate conservatively admits that image and its
static closure whether or not a particular child loads it. Unknown or repeated
image identities reject before compilation. The fixed inventory is a fixture
capacity, not a product DLL limit.

Header SizeOfImage alone is insufficient on native ARM64 hybrid images:
KERNEL32's actual mapping exceeded its allocation-rounded header size. Inspect
native SEC_IMAGE mappings under documented MapViewOfFile3 address requirements,
with an actual free high-address range bounded by already-held allowance.
An insufficient native mapping can grow only after reserving and transferring
one additional allocation unit; denied growth never maps outside the old bound.
Keep this temporary charge through actual unmap and mapping-handle close, and
retain it on cleanup failure. No mapped code or DLL initialization is invoked.
The eventual full startup reservation precedes child creation and pins every
admitted file through verified retirement. After readiness, compare each actual
loaded image's file identity and entire mapping extent against that inventory.
Repeat the check while the worker is parked with a successful result, before
releasing the worker or adopting the artifact. Pre-admit the Windows
`bcryptPrimitives.dll` dependency through the same measured, pinned inventory:
the compilation path can load it after readiness. These two observations do
not account for a module loaded and unloaded between them.
At both checkpoints, also remeasure the original stack reservation identified
from the suspended initial thread context. Its allocation base and extent
must still match the admitted reservation. This does not inspect the current
stack pointer or account for additional stacks.

An isolated native regression fills only the software admission ledger, not
system memory: one-byte-short denial makes no mapping call, constrained native
mapping denies growth at a full ledger, an exact-cap success stays charged
through unmap, and failed unmap retains the charge even after test-only native
cleanup. These checks cover measured static/compatibility images, not arbitrary
dynamic loading, additional stacks, complete address lifetimes or production
compiler integration. Those W2 requirements remain open; the selected residency
contract and the experimental private window are unchanged.

Compiler and private-window probes share a bounded native job-retirement check:
a signaled process alone does not establish zero active job members. The window
probe observed an exited child with accounting still reporting one member.
Keep its full allowance through repeated actual accounting reads, and retain
the charge on query failure or timeout. A process-local delayed-accounting
regression forces the first read to remain pending, verifies the full ledger
at both native query boundaries and requires a subsequent actual zero count.
This does not waive retirement verification or retry a failed acceptance run.

Checkpoint265 keeps the executable file pin, not merely its admission charge,
when worker retirement remains unverified. Losing the file identity while a
child may still use the image violates the same lifetime being reserved.
The failed-join regression precedes the separate intentionally leaked close
fixture, joins the actual child through the unmodified API, drops its last
captured process handle and verifies the surviving file pin still denies a
write/delete open. Normal verified retirement continues closing the pin.
This is executable identity lifetime, not complete DLL/startup accounting.

Checkpoint264 adds an internal transfer of already-reserved allowance between
exclusively owned reservation objects. The global ledger does not change and
no capacity becomes temporarily available to other admissions. Enforced source
capacity must be reduced before transferring ownership. The native window
fixture stops all child threads using documented debug events, measures actual
private usage, rejects an insufficient residual ceiling, lowers both process
and job private limits, transfers allowance, then allocates parent storage.
Windows permits lowering those ceilings below current usage; successful limit
configuration alone is not proof of safe repartition.

An actual allocation failure transfers the charge back before restoring the
old native ceilings. The fixture checks actual kernel limits and the full ledger
inside its own allocation import, native failure without allocation, exact
rollback, child native denial/recovery, cancellation while stopped, debug-event
draining and verified zero-active-child retirement. Parent storage survives
child exit and remains charged through its actual free. These16MiB/64KiB test
capacities are not product limits. This proves private-window ownership only,
not complete loader/startup/address/stack accounting or a production compiler
broker; those remain prerequisites under the selected process-wide contract.

Checkpoint263 additionally validates compute signatures before stage import:
the transported bytes must contain the shared Core SignatureAbiVersion and
zero elements, with exactly the canonical two-word header. Compute system
values belong to the frame ABI, not conventional user input/output elements.
The parent uses the shared version constant without linking the compiler or
allocating a signature model. Protocol7 adds wrong-version and nonzero-count
packets with otherwise valid spans; neither may invoke code, and fresh normal
execution must recover. This is compute-only validation, not graphics signature
support or general resource-metadata/production-worker completion.

Checkpoint262 extends the private experiment to protocol6 and paired SM5.1/
DXIL mixed-resource fixtures. Five original declarations describe a two-element
nonuniform texture SRV array, texture UAV, sampler, raw UAV and CBV in distinct
spaces. The compiler-free parent verifies one-to-one declaration/range identity,
disjoint bounded physical heap slots and the exact heap/view/component,
alignment and sampler classifications. Duplicate logical ranges must reject
even when their physical slots do not overlap.

Retained original records build a compatible normalized root through the
shared checker after the worker and shared metadata are gone. Borrowed dispatch
preparation fills independent buffer/image/sampler prefixes. Generated runtime
image helpers travel with relocated code; external CRT symbols still resolve
and pin in the parent, never through worker addresses. Non-promoted CBVs use the
existing raw-load descriptor ABI, not ResourceKind::CBuffer.

Scalar point/linear/null oracles check both array elements, exact raw CBV values,
live destination/CBV/sampler rebinding, access denial, cancellation before
resource access, unwind and recovery. Input storage, retired outputs and guards
must remain intact. Wrong image classifications and duplicate range identities
must not invoke code. These are experimental fixtures, not a general metadata
validator, a new product limit or production-worker integration.

Checkpoint261 moves the existing normalized compute-root projection/checker
into a compiler-free shared helper. The public opaque-shader entry still
requires a compute shader with retained original requirements, then projects
them through an allocation-free borrowed reader. The isolated parent projects
its own retained transported records through that same helper after shared
metadata overwrite. No duplicate requirement container or second compatibility
implementation is introduced.

Both consumers preserve RootBindingPlanView's range/namespace/visibility,
root-descriptor, direct-index flags and sampler-mode semantics, full normalized
reader validation and native error propagation. Parent controls check matching
roots, wrong-space rejection, an actual reader E_ABORT and successful reuse
before invoking generated code. The static helper depends only on the borrowed
DXIL binding runtime and LLVM BinaryFormat/TargetParser/Support, not IR, MLIR,
ORC or the compiler DLL.

This shares an actual production validation mechanism with the compiler-free
candidate; it does not move public compilation into the worker or establish
general transported signature/resource semantics. Remaining metadata fixtures,
loader images/additional stacks/address/startup lifetimes and production
callback integration still keep W2 open.

Checkpoint260 additionally pre-admits the worker's actual main executable
and complete initial-thread stack reserve. A read-only-sharing file owner
pins the executable against replacement/write/delete while bounded PE64 header
reads establish SizeOfImage and SizeOfStackReserve. Checked allocation-
granularity rounding precedes a single reservation from the same ledger,
before CreateProcessW. The file and charge survive process/thread retirement;
failed close or uncertain retirement retains the charge. The allowance is
conservative alongside the separate private-commit ceiling: it is not an
exact physical/resident-memory sum and does not subtract an estimated overlap.

Before resuming each child, the compiler-free parent reads its real suspended
thread context and walks the complete initial stack reservation using
VirtualQueryEx. It independently locates the actual main MEM_IMAGE mapping
through its mapped filename and measures its full reservation. Image storage
must fit the rounded admitted image and the initial stack must match the
admitted reserve. One-byte-short quota causes no process creation; actual
write/delete sharing violation, native creation rollback, charge-through-file
close, retained failed-close/join allowances, import restoration and fresh
recovery are tested without writing the executable or applying host pressure.

This covers neither additional loader images nor compiler/loader-created
threads and their stacks, and does not bound dynamic address reservations or
other startup infrastructure. Shared-view address-space admission, general
metadata/signature validation and production callback integration remain
required. No new exclusion, product worker limit or residency policy is chosen.

Checkpoint259 additionally replaces uncharged HeapAlloc process-attribute
storage with a pre-admitted, granularity-rounded committed VirtualAlloc buffer.
The native size query remains authoritative. Initialization is staged so native
allocation/init failure publishes no partial owner and rolls back only after
cleanup. The charge survives DeleteProcThreadAttributeList and VirtualFree;
failed free retains it. The existing executable-local allocation observer checks
actual prior charges, no allocation at quota, native null-return rollback,
charge-through-free and fresh recovery, including a bounded failed-free control.
Every observed CreateProcessW charge includes the actual attribute buffer.

The owner/shared/attribute mappings reuse one native allocation-granularity
rounder. This accounts for caller-owned attribute storage, not unknown OS/
kernel bookkeeping or other image/full-stack/address/startup infrastructure.
General metadata and production integration remain required; no new product
capacity or accounting exclusion is selected.

Checkpoint258 additionally admits the complete shared transport section,
including message, metadata arena, packet storage, bytecode, guard and rounded
capacity, before CreateFileMappingW. A single physical backing charge survives
both parent unmap and section-handle closure. Staged creation publishes no
partial owner and rolls back after native creation/map failure. Failed unmap
or close retains the charge. If the child cannot be joined/verified retired,
its owner also retains the section charge before the parent's view/handle
retires, because inherited mappings may remain alive.

Executable-local observation of the four actual mapping/cleanup imports checks
pre-allocation and charge-through-cleanup order, zero native allocation on
quota denial, bounded native failures, unchanged output and fresh recovery.
Negative unmap/close controls deliberately retain their backing charges until
supervisor exit. Every job's observed pre-creation charge now includes its
actual section size, and the failed-join control verifies both private-window
and shared-backing retention. All imports are restored.

This accounts for the shared physical backing once, not per-view address-space
reservations or kernel mapping bookkeeping. Process-attribute allocations,
image/full-stack/startup/other infrastructure, general metadata validation and
production integration remain required. No product transport capacity or
additional accounting exclusion is selected.

Checkpoint257 reserves the worker's enforced256MiB private-commit ceiling
from the same process-wide ledger before job/process creation. The lease
transfers into the child owner only after successful creation and remains
charged through process join, zero-active-member verification and handle
retirement. Early creation failure rolls back. Failed/uncertain join retains
the whole allowance rather than refunding potentially live private storage.
The tight-OOM probe's lower cap does not prematurely release the original
window. This couples admission to the actual creation-time OS job limit;
it is not a guessed compiler scratch charge or unenforced token.

Executable-local CreateProcessW observation verifies every real job's
pre-creation charge, zero calls on quota denial, native failure rollback and
fresh recovery. Two bounded WaitForSingleObject failures exercise an actual
child's uncertain retirement. A separate captured process handle then proves
exit after the kill-on-close job retires; the original owner has already
conservatively retained its allowance. All imports are restored, and later
jobs must return to the resulting explicit baseline. Fault fixtures configure
the existing1GiB byte override rather than depending on automatic host RAM;
their deliberately withheld allowances do not allocate256MiB of host memory.

Only the enforced private-commit window is admitted here. Job accounting
does not cover shared mappings, mapped executable images or uncommitted stack/
address reservations. Those lifetimes, startup/transport infrastructure,
general metadata and production integration remain required. The experimental
256MiB ceiling is not a selected product shader limit or accounting exclusion.

Checkpoint256 admits the experiment's actual parent artifact storage through
that existing ledger. A fallible VirtualAlloc owner contains the complete
inline metadata/ranges and optional executable stage at a stable address.
Its full committed allocation is rounded to Windows allocation granularity
and reserved before allocation. A deleter moves the owner's lease out before
destruction, retaining it through VirtualFree. The full16MiB arena, including
all committed code/data/padding and groupshared capacity, is separately reserved
before allocation and remains charged through free. Failed native allocation
rolls back the pending lease and preserves the previous output.

Failed owner/arena frees retain their charges. Failed unwind-table deletion
additionally leaves the referenced mapping and imported modules alive rather
than creating dangling registered metadata. Executable-local import observation
checks actual allocation/deallocation order, quota denial without allocation,
native null-return rollback and fresh recovery; no worker or production imports
are modified. Negative cleanup controls deliberately retain one owner and two
arenas until the supervisor exits, including an actual registered table whose
removal was failed. Those charges remain unavailable, and each subsequent job
must restore that same explicit baseline. The registered-table negative control
does not execute synthetic code; ordinary transports still execute and unwind
through real generated code.

This remains a test-only boundary with fixed experimental capacities, not a
product shader limit. Worker allowances, images, full stacks, shared transport,
startup infrastructure, general metadata validation and production callback
integration remain required. The in-process construction counterexample is
unchanged; no compiler-memory exclusion is selected.

Checkpoint255 extracts the existing process-wide budget/reservation and
retained-memory callback implementation from heap/table code into
`WarpMemoryBudget.cpp`. Native heap consumers compile it exactly once.
The compiler callback getter delegates to the same provider; callback-token
storage is still admitted before allocation and charged through deletion.
The standalone supervisor can compile this same Windows-only source without
heap/DDI/LLVM compiler dependencies. Its callback control checks the actual
ledger's charge, denial, release and recovery, not a second test cap.

This extraction changes no policy or accounting scope. Production runtime
helpers must receive the owning UMD's callbacks rather than instantiate another
ledger across DLL boundaries. Linking the existing policy into the standalone
supervisor does not admit its artifacts, child job, images, complete stacks or
shared transport; those actual lifetime charges remain separate required work.

The 2026-12-07 decision selects bounded memory admission instead of requiring
isolated-host pressure/priority-ordering evidence for the W2 development
profile. The selected acceptance claim is **bounded admission plus correct
stock-runtime/KMD residency protocol**, not demonstrated priority ordering
under global memory pressure. Profile228 implements the configuration and
accounting for KMD backing, resource/transition metadata, descriptor slots and
retained query storage, root signatures and their serialized/range/static-sampler
storage, with bounded public denial/recovery controls. The shared static-sampler
registry is charged once until its last retaining root retires; temporary
serialization input arrays have separate short-lived charges. Fixed-metadata
accounting also covers pipeline private objects, command pools,
recorders, command-list, queue and indirect-command-signature private objects.
Profile230 constructs native resource geometry in a fixed inline16-entry
mip/plane table. The admitted dimension limits need at most15 mip records;
the supported planar textures instead need two single-mip plane records.
Array layers and volume depth are represented by each record's slice pitch,
not additional records. Sizing callbacks fill caller-owned stack storage
without temporary layout vectors. Creation and opening retain the same table
inside `ResourceState`, and charge its actual complete private size, including
unused entries for buffers. The old separate vector-capacity charge is removed,
not added again. Compact layouts, explicit pitches, legacy shared metadata and
mapping validation are unchanged. This removes native layout construction
scratch, not general compiler/LLVM/ORC construction or submission storage.
Queue admission precedes context, synchronization-object and worker creation;
failed backend creation returns the private-object charge. Allocator epochs
carry independent charges until their final pool/recorder/list reference retires.
Native fence creation needs no UMD private storage. The runtime already retains
the monitored synchronization objects, placements, values, pending waits, events
and shared-handle ownership. Profile227 removes the unused placement copies and
their private-object registry instead of adding a fallible quota check.
Valid private size is zero; creation still validates the supplied placements.
Paired create/destroy counters occupy the existing device metadata and are
serialized, including unmatched-destroy rejection. No private-handle identity
is retained or required for zero-byte objects. Creation and destruction allocate
no per-fence UMD memory, so a fully reserved allowance needs no fence rejection.
This eliminates retained storage rather than excluding it from accounting;
stock runtime/KMD storage and synchronization/failure behavior are unchanged.
Queue admission also charges the worker's entire reserved stack address extent,
not just initially committed pages, so later stack growth needs no new admission.
Checked reads of the process executable's documented PE reserve/commit settings
preserve the host defaults, including page/allocation-granularity rounding and
the large-commit rule. `CreateThread` receives that reservation explicitly.
No guessed 1 MiB default, worker-count scaling or compiler/Vulkan pool-policy
change is made. The combined queue/stack lease survives worker exit/join and
normal backend teardown; failed creation rolls back.
Accounted pipeline/command/queue creation callbacks reserve before publication
and roll back failed requests without changing guarded private output.
Original recorded-command nodes now reserve their complete fixed extent before
allocation: dispatch/indirect, buffer/atomic/texture/whole-resource copies,
immediate writes, queries, UAV clears, barriers and predication. Bundle-recording
copies use the same admission helper through an explicit recording domain.
Profile231 eliminates submission copies. A successful direct-list Close
transfers the original chain to an independently charged immutable owner and
pre-admits a charged cell for each compatible live queue. Queue creation
similarly admits cells for existing closed recordings before publication.
Either failure rolls back; Close reports its genuine list-local error.
Execute retains these owners without allocating a pending node, cloning any
commands or requesting another allowance. Per-cell pending counts preserve
repeated native occurrences, including a reset while an older owner is queued.
Stable queue-local identities and end-of-Execute markers are encoded in positive
Ready-fence deltas. A Done wait follows each Ready signal, preventing later
identities from overwriting one still being consumed. The worker keeps one
execution batch across all lists in each Execute call, resets predication per
recording, and releases pending references before publishing Done. Cancellation
retires all pending references. Owner/cell storage is freed before its allowance.
This removes native submission snapshots; LLVM/ORC construction and other
unadmitted infrastructure remain separate gaps.

Profile232 requires public ownership admission, not only callback fixtures.
Under the explicit4MiB cap, bounded timestamp-query calibration fills the
allowance and separately measures fixed queue cost without reading the UMD
ledger. An already recorded copy must fail Close with owner-admission OOM
without removal, then recover after failed-list destruction and allocator reset.
A separate window admits fixed queue/stack storage but denies a compatible
recording cell twice, with null outputs, no removal and later recovery.
Both recovered queues execute changed upload patterns through the same closed
recording, preserving complete guards and source bytes. Required owner/cell
diagnostics prevent an earlier unrelated allocation failure from passing.

Public replay follows the documented
[ExecuteCommandLists contract](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12commandqueue-executecommandlists):
previous execution must complete before resubmitting the same closed recording.
The public control fences completed replay, then queues distinct recordings
using legal command-list resets behind a CPU-released gate. It releases list
objects before opening the gate, but retains allocators and referenced objects
through completion. Native duplicate-occurrence tests exercise stronger internal
ownership robustness, not an additional public API guarantee.
Node leases outlive retained pipelines/query data and variable owned fields.
Variable recording storage is also pre-admitted: copied root ranges/static
samplers and recorded binding/runtime-extent/static-sampler array capacities.
The portable CRT-local array helper exposes checked allocation bytes to an
optional preallocation hook without changing its default clients or growth
policy. Replacement charges old and new storage simultaneously; failed staging
returns pending allowance and leaves the old snapshot intact. Each owner lease
outlives its array. Original and bundle-recording UAV-clear nodes reserve their
clear object and complete rectangle array in addition to the fixed node before
allocating either payload. Submission-domain copies remain outside this scope.
Native validated BC execution no longer allocates full decoded images or
per-image block caches. An opt-in packed texel-read guard extension preserves
the existing descriptor and ordinary three-field guard layouts. Checked logical
mip layouts remain in fixed per-image context arrays; an active read validates
the original compressed block, decodes into 128 bytes of stack scratch and
returns one packed texel through at most 16 bytes of runtime scratch. Existing
decoder precision, format defaults, swizzles and border handling are preserved.
Repeated reads can decode a block again, trading cache reuse for bounded storage
without changing worker policy. Unguarded compiler clients retain eager decode.
This removes native decoded-image/cache allocations; dispatch arrays and
execution workspace require the separate admission boundaries below.
Compute pipelines using the retained-memory callbacks additionally pre-admit
their entire groupshared workspace owner and aligned raw allocation before
either allocation or pipeline publication. The immutable compiled size and
alignment determine the checked extent; zero-sized stages allocate no owner.
Each separately created PSO owns its workspace, even when sharing compiled code.
Allocation-free retains share that PSO and keep its workspace charged through
the final reference, including recorded-command ownership.
A per-pipeline mutex protects zeroing and each complete group invocation.
Concurrent dispatches of the same PSO may interleave groups, but cannot reuse
the workspace simultaneously; different PSOs have independent storage.
This intentionally trades per-PSO concurrency for bounded retained storage
under the memory-callback opt-in. Validation callbacks in that mode must not
recursively dispatch the same pipeline. Default compiler clients preserve
per-dispatch allocation and existing concurrency. No new late execution quota
request or global worker-policy change is introduced.
Native frontend dispatch workspaces are additionally admitted during recording,
after binding identities are deduplicated. Checked extents cover the owner,
descriptor-slot map, buffer bindings/access spans, image bindings/resources and
fixed-capacity mip layouts, samplers and per-class error arrays. Binding classes
and static-sampler counts fix these capacities without freezing descriptors.
Zero-binding commands need no workspace owner. Partial allocation failure rolls
back before publication; final retirement keeps the lease through actual array
and owner deallocation.
Original commands, recording-domain bundle copies and submission-domain copies
share the intrusive workspace. An exclusive per-workspace lock spans resolution
and the complete direct/indirect loop. Every iteration resets all rows and
refreshes live descriptor values/errors, resource state, root constants and
indirect arguments, preserving volatile-descriptor semantics and replay.
This intentionally serializes reuse of one recorded workspace, not distinct
commands or global worker policy. Submission copies make no additional workspace
allocation or quota request; their own nodes/payloads remain unaccounted.
Bridge24 additionally exposes explicit compiler dispatch-workspace creation,
destruction and prepared invocation without changing existing dispatch descriptor
layouts. Native recording creates one compiler workspace inside the shared
frontend owner. Retained-memory callbacks admit its owner and range-size table,
then its checked exact input/order/descriptor/binding/access-context/guard/
image-layout/sampler arrays before allocating them or publishing ownership.
Native callback lease-node overhead remains independently charged.
Finite reflection and recorded runtime extents determine capacities without
reading live descriptor values or resource contents. Partial staging rolls back;
the workspace strongly retains its pipeline and keeps all allowance leases
through final array/owner deallocation.
Profile228 additionally pre-admits exact CPU physical buffer/image/sampler heaps
and the runtime range table, when unbounded declarations require one. Capacities
combine reflected reserved prefixes with recorded unbounded extents, not a
guessed shader bound or live resource contents. A distinct third lease admits
this payload before allocation and outlives its deallocation.
A per-compiler-workspace mutex protects reset, live input/guard refresh and the
complete invocation. Pipeline identity, input counts and per-class range totals
must match preparation; images require access validation so guarded BC reads
remain bounded. Callers must not recursively dispatch the same workspace.
Native bundle/submission copies share this workspace through their existing
frontend owner, without additional allocation or execution-time admission.
The ordinary dispatch entry point preserves existing allocation/validation
ordering, eager unguarded BC behavior and concurrency. The new prepared API is
an explicit opt-in; memory-callback pipeline creation alone does not move an
ordinary compiler client's dispatch arrays into this scope.
Prepared invocation uses checked borrowed CPU storage: all binding/extent and
output-capacity checks precede any writes, required prefixes are reset and
refreshed, and unused capacity is not exposed as valid descriptors. Caller
storage must not overlap inputs/other outputs and must outlive the prepared
view; borrowed copies share it, while owned copies keep independent vectors.
The existing workspace mutex protects the complete borrowed-storage lifetime.
Ordinary dispatch preserves owned preparation and allocation order. Submission
nodes/payloads and other compiler construction scratch remain separate gaps.
Lists retain their genuine runtime command-list handle and a sticky recording
error. Recording allocation OOM uses `pfnSetCommandListErrorCb`, not the device callback;
later recording cannot append, and failed lists cannot execute or be used as bundles.
The stock runtime returns the error from public `Close` and may omit the close
DDI, so destruction must retire an otherwise still-open recorder/epoch.
Shader-private storage is charged before compilation. Bridge23 passes copied
retained-storage lease callbacks into the compiler, sharing the UMD ledger
rather than creating a separate DLL budget. Compiler wrappers and conservatively
sized captured binding metadata remain charged through their final retaining
shader/pipeline reference. Compute retains add references without allocating
or requesting more allowance during recording/submission.
Fixed CPU compiled-stage storage is precharged with its shared owner.
After compilation, retained entry-name, static-index, bound-range and signature
capacities, plus any reference-invocation mutex, receive a separate lease before
the stage is transferred to that owner. Last-reference retirement releases both
leases after the stage and its reflection are destroyed.
An independently precharged intrusive accounting node is owned by copies of
the stage's standard allocator. The allocator records the actual rebound
allocation extent with checked arithmetic; a separate lease admits that
control-block extent before publication. Allocator copies retain both node
and control-block leases through deallocation, including any extended weak
control-block lifetime, without retaining the shared pointer itself.
No implementation-private control-block type or guessed fixed size is used.
Pure compiler clients may omit the callbacks; native shader creation supplies
them. The compiler copies the callback table, whose functions and context must
remain valid until all derived owners retire.
The native COFF RuntimeDyld factory also precharges fixed section-manager/mapper
storage and each allocation-granularity-rounded mapped code/data extent plus
its tracking node, before allocating. Checked extents include lease tokens.
Mapped allowances remain until actual OS release; failed cleanup is diagnosed
and retains its allowance. Original admission HRESULTs survive recoverable
LLVM materialization failures. This preserves the existing linker/COFF flags,
bridge23 and pure compiler clients' default behavior.
Other LLVM/JIT bookkeeping, compilation scratch, execution/cache and dynamically
retained command/pipeline accounting still need implementation and validation;
this is not a completed acceptance gate.
The UMD continues forwarding heap residency to the runtime/KMD. This decision
does not waive other W2 gates or the completed product's feature level 12_2
obligations.

#### Configuration and scope

Use one process-wide budget shared by all FeMe devices, not a separate allowance
per device. Compute the automatic budget once, before the first device admits
storage, and keep the selected cap fixed for the process lifetime:

```text
automatic_budget_bytes = total_physical_memory_bytes / 2
```

GiB and MiB use binary units. The automatic allowance matches the shared
system segment the WDDM runtime reports for the WARP adapter (half of physical
memory), so FeMe admits the allocations that conformance tests size from the
reported `SharedSystemMemory`. Stock WARP applies no cap of its own. The
earlier `min(1 GiB, physical / 16)` development default denied stock-passing
HLK allocations (LargeResourceCopyTest's 2 GiB upload buffer and
OverlappingResourcesTest's 1 GiB heap). The allowance is not a measured safe
threshold or a physical-memory reservation.

| Policy setting | Selected behavior |
|---|---|
| Budget mode | Automatic by default, using the startup calculation above. |
| Explicit budget | A positive byte limit replaces the automatic cap, including for tiny-budget tests and constrained deployments. It does not bypass Windows/job limits or headroom checks. |
| Configuration lifetime | Establish one process-wide policy before storage admission; later devices do not reset it or acquire independent caps. |
| Invalid configuration | Diagnose invalid or overflowing explicit values and refuse initialization; do not silently fall back to automatic or unlimited admission. |
| Runtime pressure | Refuse new storage admissions when Windows/job limits or insufficient commit headroom require it, even below the configured cap. Do not shrink the cap or invalidate existing resources to meet a moving target. |
| Hardware threads | Do not multiply the budget by the hardware-thread count. Worker concurrency is separate; its scratch storage must fit within the allowance. |

The configuration transport is the process environment variable
`FEME_WARP_MEMORY_BUDGET_BYTES`: leave it unset or set it to `auto` for the
automatic policy, or supply a positive decimal byte count. Zero, signs,
whitespace, units and overflowing values are invalid, not unlimited mode.
Configuration is initialized once before device storage admission; changing
the variable afterward does not alter the cap. Initialization logs the mode
and cap, and denial diagnostics include the request, cap, combined
charged/pending bytes and reason.

Each reservation checks `GlobalMemoryStatusEx`'s process-available commit and
virtual-address-space headroom, then atomically reserves against the shared
cap. These snapshots are not reservations of OS memory; native allocation and
job-limit enforcement remain authoritative. The current implementation does
not yet bound every compiler/executor/cache allocation. Do not describe the
partial accounting as the complete process-memory contract.

Do not continuously derive the cap from currently available RAM or silently
raise it as memory becomes available. Current availability is neither stable
nor reserved for FeMe. Windows/job limits, commit availability and actual
allocation failures remain additional constraints, including after a
successful local budget check. The cap bounds accounted FeMe-managed storage,
not total application RSS, D3D12/KMD overhead or machine-wide consumption.
Independent processes can collectively exhaust memory; the per-process cap
does not coordinate them or guarantee a pressure-free shared host.

#### Accounting and failure semantics

- Charge actual allocation extents with checked arithmetic, including
  alignment, private layout storage and retained decoded-image storage.
  Driver-owned resource/descriptor/query metadata, caches and execution
  scratch need explicit charges or bounded allowances within the same cap,
  not unbounded pools outside it.
- Charge each placed resource's backing heap once rather than charging aliases
  independently. Imports must be accounted conservatively and cannot bypass
  the process-wide cap; deduplication requires verified allocation identity.
- Include pending reservations and storage retained by in-flight work.
  Atomically reserve a request's charge before allocating or publishing it,
  and roll back failed requests without leaking budget or exposing partial
  objects.
- Charge backing independently of logical residency. `Evict` does not return
  allowance while the backing remains allocated, and `MakeResident` must not
  charge the same backing again. Return allowance only after the storage is
  actually retired, not merely when an application releases one alias or
  an object remains retained by queued work.
- Genuine admission exhaustion must produce a clean public out-of-memory
  failure, without device removal, a published partial object or a success
  fence for rejected work. Verify the exact public HRESULT and
  `GetDeviceRemovedReason() == S_OK` through stock D3D12, including imports;
  a DDI-only error return does not establish that behavior. Unsupported
  layouts or operations must not be disguised as budget exhaustion.
- Recording must use the verified list-local error protocol, not the device
  callback. The earlier timestamp injection used device-level reporting and
  produced `DXGI_ERROR_DRIVER_INTERNAL_ERROR` despite successful `Close`.
  Profile220 instead pre-admits original query nodes and reports real quota
  exhaustion with the saved runtime handle through `pfnSetCommandListErrorCb`.
  A 2,056-byte request with 1,017 bytes available produces public
  `Close == E_OUTOFMEMORY` and a healthy device. No rejected list is submitted.
  Destruction permits allocator reset and successful recording/close on a new
  list before other holders retire. Callback controls cover exact-cap retention,
  one-byte-short rollback, sticky suppression and an admitted interval begin
  whose end cannot be admitted. This proves the query-recording boundary, not
  clean late submission rejection or accounting for all recording payloads.
  Profile221 extends the same pre-admission protocol to all original fixed
  nodes and bundle-recording copies. A separate bounded global-UAV-barrier
  recording exhausts a real 2,056-byte node with 1,009 bytes available.
  Both timestamp and barrier public `Close` calls return E_OUTOFMEMORY without
  removal; each failed-list destruction permits allocator reset and a fresh
  list's successful recording/close before retiring other holders.
  Profile222 additionally exercises a root bind on a separately healthy list
  while the failed timestamp list still retains its commands. This bind creates
  no command node: its 128-range snapshot requests 2,560 bytes with 1,321
  available. Public `Close` returns E_OUTOFMEMORY without removal. Destruction
  of both failed lists permits allocator reset, a fresh list and successful
  root bind/unbind/close before the other holders retire. Callback controls
  separately verify exact/one-byte-short range-plus-sampler admission, rollback
  when the second array is denied and old/new snapshot overlap. This is native
  root-snapshot evidence, not an independent public OOM test of every variable
  payload kind.
- Fixed pipeline-private accounting is distinct from compiler wrappers and
  shared captured binding metadata. Bridge23 charges the latter through the
  UMD ledger, including lease-token storage. Shared owners retain these charges
  after a shader is destroyed; compute wrapper retains are allocation-free.
  Binding vector and function-name capacities are conservative allowances,
  including inline/SSO capacity, reserved before moving the capture into its
  retained owner. Parsing, raising and requirement extraction still precede
  that reservation and remain unaccounted compilation scratch. Profile217
  precharges fixed CPU stages and admits their retained reflection/signature
  capacities before publication. Reflection construction still precedes that
  second lease and remains compilation scratch until transfer; this is not a
  bound on compilation peak memory. It also precharges allocator bookkeeping
  and admits actual allocator-recorded shared-pointer control-block bytes
  before publication, retaining their leases through allocator retirement.
  Control-block construction precedes that final lease and remains scratch
  until admission. Profile218 pre-admits actual mapped JIT code/read-only/writable
  payload, fixed manager/mapper storage and tracking nodes. It does not account
  for heap-grown section-manager vectors, other LLVM/ORC bookkeeping, debug
  plugin storage, construction scratch or caches.
- Shader compilation occurs in the void shader-creation callback before
  HRESULT-returning pipeline acquisition. The 4 MiB public control now denies
  a real 131,152-byte mapped-block request with 3,741 bytes available.
  Retiring a separate code window then reaches post-compilation reflection
  and control-block leases: 708 bytes with 521 available, then 40 bytes with
  5 available after bounded query-storage rebalancing. All three return public
  compute PSO E_OUTOFMEMORY, null output and a healthy device.
  The application supplies DXBC and the runtime delivers DXIL to the shader DDI.
  Retirement permits successful compilation with the upload holder unchanged.
  The fixture also denies a real 1,048,752-byte queue/stack request with
  25,029 bytes available after descriptor-window retirement. That is enough
  for the measured 176-byte fixed queue metadata, but not its 1 MiB reserved
  stack. The public queue call returns E_OUTOFMEMORY/null/no removal;
  retiring a held idle queue permits recovery with the upload holder unchanged.
  These sizes are ARM64 observations, not production constants.
  Those numeric observations describe profile221. Profile222's additional
  retained fixture objects change the measured available bytes to 25,005 for
  queue/stack, 3,717 for mapped JIT, 497 for reflection, 13 for the control
  block and 1,321 for each 2,080-byte timestamp/barrier node. Its root-snapshot
  phase independently denies 2,560 bytes at that same remaining allowance.
  The required gate checks all seven phase diagnostics, including query,
  nonquery barrier-node and root-snapshot recording admission, as well as public
  success/failure, preventing another compiler or wrapper quota failure
  from standing in for any boundary. Buffer holders use bounded public
  create/retire calibration (at most 23 probes each), without private ledger
  access or global pressure. KMD backing rounds to 64 KiB here: the largest
  successful buffer gives a residual band, not an exact free-byte count.
  Callback controls separately cover each new manager, mapping and final
  retained lease one byte short, exact-total-cap success and rollback.
  This is not acceptance of every shader/stage or full compiler accounting.
  A later reservation still cannot
  retrospectively admit compilation scratch.
- Fixed list/pool/recorder charges alone do not cover variable recording storage;
  profile222 adds the separate root/binding/extent/sampler and clear-payload
  charges above. Profile223 removes full decoded BC images and block caches
  from native guarded execution. Profile224 pre-admits per-pipeline groupshared
  workspace under the opt-in contract above. Profile225 admits shared native
  frontend dispatch workspaces during recording, with a ninth independent
  public quota phase and recovery/replay/held-lifetime checks. Profile226 admits
  native compiler-side dispatch arrays through bridge24 preparation and a tenth
  independent public quota phase. Profile228 pre-admits CPU physical heaps and
  optional runtime range tables through a third compiler-workspace lease and
  checked borrowed preparation. Copied submission chains,
  other execution/cache workspace and other worker infrastructure remain
  outside this slice. These require explicit charges or
  bounded allowances and appropriate public denial/rollback/lifetime evidence
  before the complete admission contract can close.
- Fence-private storage is eliminated by profile227, not admitted through a
  newly invented failure boundary. A bounded
  4 MiB native diagnostic returned E_OUTOFMEMORY from the HRESULT-returning
  fence-creation callback, but public `CreateFence` returned
  `DXGI_ERROR_DEVICE_REMOVED`. An earlier fence-sizing diagnostic returned zero
  and reported E_OUTOFMEMORY; public creation still returned removal, with
  `DXGI_ERROR_DRIVER_INTERNAL_ERROR` as the removal reason. Both experiments
  were removed. A later process-local trace confirms that creation failure
  removes the device before any failed-object destroy callback. Neither a
  fallible signature nor sizing-time validation proves clean public budget denial.
  Do not add a late fence budget check, fabricate a private size to force
  allocation failure, or exclude this metadata from the contract without an
  explicit acceptance decision. The zero-storage implementation retains no
  placement or registry allocation to charge and needs no such exception.
- Preserve `MakeResident`, `EnqueueMakeResident`, `Evict`, residency flags,
  paging-fence ordering and the native priority path. Local admission does not
  guarantee successful KMD residency. Propagate real KMD failures; do not
  fabricate successful residency or substitute FeMe's cap for the OS-reported
  DXGI budget.

The OS budget can fluctuate and residency reservations are not guaranteed
physical memory; see Microsoft's [residency contract](https://learn.microsoft.com/en-us/windows/win32/direct3d12/residency).
FeMe therefore does not promise strict priority ordering or immunity to
external pressure merely because its own cap is small.

#### W2 acceptance without host pressure

Exercise the production admission path with tiny explicit budgets rather than
exhausting system memory. Required deterministic cases cover exact-cap and
over-cap requests, alignment/overflow, concurrent reservations, shared
multi-device accounting, placed aliases, imports, failure rollback,
evict/remake-resident accounting and recovery after actual storage retirement.
Include retained/in-flight lifetimes and bounded metadata/cache/scratch
allowances so those paths cannot escape the cap.

Native stock-runtime controls must establish clean public denial and continued
valid operation after denial. Bounded residency/priority and fence controls,
plus injected KMD failures, must verify flag preservation, failure propagation,
contents, ordering and progress. Injected failures complement rather than
replace public execution evidence. Record the effective budget with results;
existing bounded reservation tests do not validate this new admission policy.
Only after these checks pass can the selected residency gate close. Do not run
global pressure tests on the shared development host or label these checks as
global pressure/priority-ordering evidence.

## Commands, Queues, and Synchronization

Command lists record typed commands into command-allocator-owned storage. They
do not execute at record time. Closing a list performs structural validation
and freezes the stream; submission creates execution-local state so the same
closed list can be submitted again when Direct3D permits it.

The command model covers direct, compute, copy, and bundle command-list
semantics; graphics and compute pipeline/root-signature binding; descriptor
heaps and root parameters; draws, dispatches, mesh dispatches, rays, and Work
Graphs; direct and indirect execution; all resource copy/resolve operations;
queries, predication, markers, and fence signaling. Unsupported commands are a
development-profile limitation, not an omitted release surface.

Legacy resource barriers and enhanced barriers lower to one internal dependency
model. It represents synchronization scope, access scope, queue ownership,
subresource or byte range, texture layout, split begin/end state, aliasing, and
discard. Legacy state promotion and decay remain frontend rules; enhanced
barriers must not be approximated as global queue drains once advertised.

Each command queue is ordered. Independent thread groups within one dispatch
run on a device worker pool; the queue waits for all groups before advancing to
a dependent command. Initial resource barriers use coarse join semantics:
complete prior worker tasks, issue the required host fences, update tracked
states, then continue. Finer per-resource scheduling is an optimization.

Fence values are 64-bit but are not required to be monotonic: a signal from
either timeline may set any value, including a lower one, and a wait is
satisfied when the value reaches or exceeds its target. The implementation
stores the last signaled value, re-evaluates pending waits on every signal, and
must not assume an ordering only the application can provide. Host waits
integrate with Windows event handles, including waits on multiple fences.
Queue execution errors latch device removal, capture diagnostic context, wake
pending waits, and make subsequent calls return the appropriate removed-device
status. DRED-style breadcrumbs and page-fault information should be designed
into the command stream and resource tracker early even if full OS reporting
lands later.

### W1 implemented scheduling boundary

The single-node internal headless frontend records immutable dispatch/copy
snapshots and retains native pipelines independently of the list, allocator,
shader and PSO. Allocator epochs invalidate stale recording state. Runtime
DDI contexts, monitored fence handles and events stay in the Windows UMD;
prepared compute invocation and code reuse the portable `CompiledStage`.

Ordinary public monitored queue Signal/Wait are performed by stock D3D12
through kernel callbacks, not through the UMD's native-fence slots. Each owned
queue inserts a GPU Ready signal after preceding waits and a GPU Done wait
before returning Execute. Its worker CPU-waits Ready, executes FeMe commands,
then CPU-signals Done. This orders later runtime signals after actual writes
without decoding Microsoft compute packets or invoking reference WARP.
Queue destruction drains and joins pending work. Buffers remain subject to
the application's submitted-use lifetime obligation; live-registry guards
prevent unmapping during active CPU access.

The worker intentionally uses checked Win32 creation and no-throw submission
storage rather than the extracted `feme::execution::TaskExecutor`.
That generic runner uses `std::thread`, `std::function` and deque allocation
without a checked DDI creation/enqueue error contract. The Windows worker
preserves FIFO/drain semantics while owning its kernel readiness/completion
handshake and partial-creation cleanup. This is a frontend scheduling
specialization, not a second portable shader executor. Within one command,
compute groups, ray tracing rays and graphics tiles run in parallel; see
[Threading Rules](#threading-rules).

Worker failures report through the runtime and skip subsequent owned work;
native callback tests cover failed waits/canceled events and partial OOM.
Queue-observed DXGI removed/hung/reset/driver-internal errors now latch the
first device-wide status. A lazily created manual-reset event, retained by
every live queue under a device queue lock, wakes readiness waits on all
queues sharing that device. It closes only after the last queue's worker,
context and fence cleanup. Normal destruction still drains pending work;
removed submissions skip owned data commands and retain completion signaling.
Completion-side removal propagates independently of any earlier queue-local
error. New queues and submissions reject with the retained status.
Existing compiler/DDI controls hold another queue's readiness event, bound
teardown, test both readiness- and completion-side removal, and check balanced
context/fence/event ownership and post-removal rejection. Other removal sources
and general residency/shared/reserved resources remain open.
This is not evidence of complete removal/DRED or multi-adapter behavior.
The generated v1 inventory and complete headless acceptance reconciliation
are in [WARPImplementationLog.md](WARPImplementationLog.md#w1-closure-owned-kernel-ordered-headless-compute).

## Software Graphics Pipeline

Graphics is a runtime subsystem around FeMe-compiled programmable stages:

```text
input assembly -> vertex shading -> optional tessellation / geometry shading
                              or
amplification shading -> mesh shading
                              |
                              v
  -> primitive assembly and clipping
  -> viewport transform and binning
  -> tile rasterization and interpolation
  -> pixel shading
  -> depth/stencil, blending, and render-target stores
```

The initial graphics path should use tiled rasterization. Primitive setup bins
screen-space primitives into fixed-size tiles; worker tasks process independent
tiles to avoid fine-grained synchronization on render targets. Within a tile,
quad-based pixel shader execution provides derivatives and helper lanes.

Correctness requirements include top-left fill rules, clipping, guard bands,
perspective-correct and centroid/sample interpolation, primitive and sample
coverage, helper-lane side-effect suppression, early/late depth and stencil,
dual-source blending, logic operations, sRGB conversion, NaN behavior, and
multisample resolve. The rasterizer also implements conservative rasterization
Tier 3, programmable sample positions where reported, and VRS Tier 2
combiners, shading-rate images, and per-primitive rates. Rasterizer-ordered
views are ordering requirements on the tile scheduler, not a descriptor
property, even though `FemeDescriptor` already reserves
`FEME_DESCRIPTOR_ROV`. These belong to focused raster/format tests rather than
being inferred from image comparisons alone.

Texture sampling reuses the existing dedicated image/sampler descriptor ABI
and CPU runtime helpers. W2 must complete the Direct3D mapping for addressing,
mip selection, filtering, comparison, gather, and format conversion, sharing
the image mechanics currently embedded in the Vulkan ICD rather than copying
them or forcing images into the buffer descriptor representation.

## Ray Tracing and Work Graphs

DXR 1.1 is part of the feature level 12_2 baseline, not an optional experiment.
The Direct3D layer implements state objects and collections, shader identifiers,
shader tables and local root arguments, acceleration-structure build/copy/
compaction commands, ray dispatch, inline ray queries, and all required
geometry and instance forms. The API-neutral implementation in
[FeMeGraphicsDesign.md](FeMeGraphicsDesign.md) owns BVH construction and
traversal, intersection, continuation scheduling, and robustness; this layer
owns Direct3D state-object association, resource-state, command, and DXIL
mapping.

Traversal may use a deterministic high-quality CPU builder by default and a
faster builder as an optimization, but build flags, update eligibility,
serialization compatibility, post-build sizes, instance masking, culling, and
any-hit ordering remain API-visible behavior. Acceleration structures and
shader tables are validated before generated code can dereference them.

Work Graphs are a post-12_2, independently reported feature track. The runtime
models graph executables, program identifiers, backing-memory requirements,
entrypoint records, node-local and shared inputs, output record allocation,
recursion/depth limits, and dispatch modes explicitly. Graph scheduling reuses
the queue worker pool but must preserve the ordering and forward-progress rules
of the reported Work Graphs tier. W6 E6 implements tier 1.0. Generic programs
link through the same pipeline description as `CreatePipelineState`; see
"Generic programs" under DX-D. W8 DX-D adds
tier 1.1 (mesh nodes), reported by default with the preview headers; see the
DX-D entry under the W8 phases.

## Presentation and DXGI Interoperability

Headless resources and command execution do not require presentation during
bring-up, but desktop interoperability is part of the completed software
adapter. W0 must determine whether the driver can participate in DXGI swap
chains directly or must present by sharing/copying completed frames to a
display adapter. Off-screen-only operation is a supported mode, not a
substitute for resolving the product's presentation path.

W6 resolved the path for the app-local WARP replacement: the driver takes
part in DXGI swap chains directly. Back buffers are ordinary resources
with their own kernel allocations, and the command-list `Present` DDI
hands the back buffer's allocation to the kernel present callback on the
queue's context, with no copy. See the W6 presentation section of the
roadmap.

Cross-adapter presentation introduces shared-resource handles, synchronization
with another adapter, format/modifier compatibility, and ownership transitions.
It must be designed against the actual WDDM/DDI contract. A CPU copy into a
display-adapter upload resource is a valid first prototype, but it is not
assumed to satisfy all flip-model, fullscreen, composition, or protected-content
requirements.

The presentation validation matrix covers flip-model swap chains, composition,
resize and buffer rotation, occlusion, color space and HDR metadata where
reported, tearing, frame-latency waitable objects, fullscreen behavior, device
removal, and transitions between render, copy, shared, and present ownership.
Protected content remains unsupported unless an end-to-end protected path can
be provided truthfully.

## Determinism and Reference Behavior

Reference use benefits from a mode that fixes all implementation-controlled
choices:

- Pin worker count, tile traversal, wave size, and reduction order.
- Disable reassociation, contraction, and host-dependent fast-math unless DXIL
  explicitly permits them.
- Initialize internal padding and temporary storage.
- Use deterministic pipeline cache keys and diagnostics.
- Serialize unordered atomics only when the API permits doing so and document
  that this cannot make an inherently racy shader deterministic.

The default adapter should remain specification-correct under parallel
execution. Deterministic mode is an execution policy, not a different shader
semantic model, and cannot promise identical values where the specification
leaves behavior undefined.

## Error Handling and Security

Applications supply untrusted DXIL, serialized root signatures, pipeline
libraries, descriptor contents, indirect arguments, resource dimensions, and
command counts. The adapter must:

- Use checked arithmetic for every allocation, footprint, descriptor offset,
  command-stream growth, and dispatch/draw product.
- Cap compiler time/memory and runtime work according to reported limits.
- Fuzz DXIL import, root-signature parsing, pipeline-cache parsing, descriptor
  translation, indirect-command decoding, and texture footprint calculations.
- Reject unsupported DXIL operations before executable code is produced.
- Keep generated code from calling arbitrary process symbols.
- Bounds-check all resource accesses unless a complete range is statically
  proved safe.
- Convert asynchronous failures into device removal without deadlocking queues
  or host fence waits.
- Acquire device locks in one order: the CPU-pageable registry, then the
  resource list, then the descriptor lock. Queue workers resolve descriptors
  while holding the resource list, so descriptor-lock holders never take the
  other two.
- Route diagnostics through the D3D12 debug layer, DRED, or an explicit test
  callback; reusable libraries never print or mutate global diagnostic state.
  The debug layer and DRED are runtime components above the driver, so they are
  available to an installed adapter but would have to be reimplemented by an
  application-local compatibility runtime. The explicit callback is the only
  channel both deployments share.

Pipeline caches and libraries are attacker-controlled files in practice. The
first implementation stores validated descriptions or compiler-independent IR,
not executable object bytes. Persistent native-code caching requires a versioned
format, complete bounds validation, a strong digest, exact adapter/compiler
identity matching, and an option to disable loading it entirely.

## Threading Rules

- Each concurrent pipeline compilation uses its own `feme::Context`; compiled
  kernels own the contexts and code objects they require.
- Device objects share no mutable FeMe context.
- Command lists are immutable while executing; all cursors and bound state are
  submission-local.
- Compiled kernels and PSO metadata are immutable and may be invoked by many
  worker threads.
- Descriptor and root-argument snapshots remain alive until the associated
  queue work completes.
- Queue locks are never held while waiting on fences another queue must signal.
- LLVM target initialization is guarded once, and no LLVM/MLIR symbols escape
  the adapter binary.

### Command execution workers

The queue worker runs commands in order, but each command spreads its work over
the Windows default thread pool (`WarpThreadPool`). That pool owns no threads
of its own, so unloading the DLL never joins threads under the loader lock.
The command waits for all of its tasks before the next command starts.

- Compute dispatches that set `FeMeWarpDispatchConcurrentGroups` claim thread
  groups from a shared cursor. Each extra worker gets its own groupshared
  storage, charged to the memory budget; if the charge fails, the dispatch
  runs serially. Without the flag, groups run serially in order.
- `DispatchRays` claims 64-ray chunks from a shared cursor.
- Draws rasterize screen tiles in parallel. Tiles own disjoint pixels, so
  per-pixel primitive order, including rasterizer-ordered views, is
  unchanged. Query and statistics counters are summed per tile and published
  once.
- The first failure stops further work and is the one reported.

`FEME_WARP_THREADS` (1 to 1024) sets the number of workers per command.
Unset, it uses the hardware concurrency; `1` makes every command serial.

Hot paths avoid the UMD's exclusive transition lock:

- With `FeMeWarpDispatchBindingScopedBufferValidation`, a buffer binding is
  checked once per dispatch for its whole range.
- An access already recorded for the current batch is accepted under a shared
  lock.
- Each worker thread caches the acceleration structures it resolved and the
  structure headers it validated. Resolutions are tied to one dispatch; a
  header is reused only if its bytes and size are unchanged.

## Implementation Milestones

[WARPRoadmap.md](WARPRoadmap.md) summarizes status, dependencies, and exit
criteria for these product milestones; detailed implementation evidence is in
[WARPImplementationLog.md](WARPImplementationLog.md). Items below that
already exist in the shared core require reuse and Direct3D validation, not a
second implementation.

### W0: Integration feasibility prototype

- Select supported Windows SDK, WDK, DDI, and minimum OS versions.
- Verify the standalone reference/rejection probes in the Windows development
  VM, then prove the WARP-compatible application-local UMD route, DDI
  negotiation
  and teardown through stock D3D12/DXGI while retaining WARP identity and
  using the unmodified WARP kernel-mode driver. Host WARP results are not
  VM proof; historical host/container runs do not substitute for VM results.
- Document VM runtime/CI/debugging requirements. Keep any installed
  adapter signing/INF/reboot evaluation separate; choose a fallback explicitly
  only if the selected user-mode boundary proves unavailable.
- Expose one adapter under the truthful WARP identity and truthful feature
  queries, but no shader execution; verify the loaded FeMe module separately.

This milestone gates all Windows-facing implementation. It should be a small
throwaway-capable prototype because choosing the wrong integration boundary
would invalidate most object-layer work.

### ~~W1: Full-architecture device and compute bring-up~~

Complete for the single-node internal headless subset. The following are
bring-up requirements, not claims of complete graphics/feature-level support;
the implementation log maps each to owned behavioral evidence.

- Implement device, queue, command allocator/list, fence, heap, buffer, and
  pipeline objects with the ownership and extensibility required by the final
  graphics adapter. Execute compute/copy commands first and create the direct
  queue and owned device through the W0 product boundary. Actual graphics
  execution remains W3.
- Import and raise DXIL through the existing FeMe path.
- ~~Factor reusable per-thread-group invocation and prepared-dispatch state
  out of `feme::cpu::JITEngine`, shared with the Vulkan design.~~ (closed by
  roadmap R21: `feme::cpu::CompiledStage`/`PreparedDispatch`, see the
  prerequisites list above)
- Reuse and validate populated `StageArtifactInfo` reflection.
- Execute a resource-free compute dispatch and verify builtin IDs.
- Verify workgroup barrier correctness for multi-wave groups under sequential
  wave execution within a group.
- Implement device-removal propagation and balanced object/allocation tests.
- Establish the generated capability-profile mechanism. The v1 bring-up
  inventory declares an internal subset with no complete product feature
  level, not a falsely advertised lower FL; even FL 11_0 requires graphics.
  It is never distributed as the completed adapter.

### W2: Complete resource, binding, and synchronization model

Current owned progress covers committed/placed buffers and whole-buffer alias
ordering, not completion of this milestone. Placed buffers reuse an existing
WARP-backed implicit heap buffer with checked offset/alignment/extent and
balanced lifetimes. Public alias barriers arrive through the `0022` ranged
DDI and alias BEGIN/END flags, not its deprecated predecessor's alias union.
CPU ordering uses memory fences without introducing a WARP packet decoder.
GPUVA-only roots use the largest matching live logical alias extent and
exclude implicit heap padding; resource-handle ranges remain individually
bounded. Submitted root bindings refresh their current live alias bounds at
execution without changing the recorded GPUVA.

Dispatch-only indirect signatures own their validated stride; recorded work
retains the pipeline/root snapshot independently of the signature's storage.
Arguments and optional counts are read through checked resource-handle ranges
at execution, after preceding copies and kernel waits. Counts clamp to the
recorded maximum, padded strides preserve argument boundaries, and dimensions
are validated before CPU dispatch. Applications keep signatures and buffers
alive through submitted use; root-changing/draw signatures are not implemented.
Complete descriptor/view identity and the requirements below remain open.
Root CBVs require 256-byte-aligned GPUVAs and use the same live allocation
bounds as other roots. Each recorded command preserves its root addresses;
data is read at execution. Unused root parameters may remain unset or carry
valid bindings absent from shader reflection. Required shader ranges still
must be bound. Native tests cover one/multiple CBVs, short descriptors and
concurrent pipelines; stock-runtime gates cover DXBC/DXIL, dynamic rows,
register-space separation, post-record writes, root snapshots, guards and
held cross-queue execution. Inline constants additionally validate partial
updates, source-storage independence and rebased submission-local pointers
after recording objects are released. Root layouts enforce the aggregate
64-DWORD cost, allowing up to 64 one-DWORD parameters or 32 root descriptors.
Conventional graphics-stage visibility is retained in immutable root metadata.
Bindings may overlap only when their stage visibility is disjoint; ALL-visible
and same-stage collisions remain rejected across roots and table ranges.
Compute preparation skips non-ALL-visible roots before resolving descriptors
or emitting inline bindings. This permits shared graphics/compute root layouts
without claiming graphics execution or complete shader/root compatibility.
Buffer tables snapshot heap identity, table addresses and immutable range mappings,
not descriptor contents. Execution resolves the live heap after kernel readiness
and copies descriptor metadata while holding its registry lock. Null CBVs
materialize zero descriptors; uninitialized or mismatched descriptors are errors.
CPU descriptor metadata participates in runtime paging callbacks without
fabricating KMD allocations. Mixed pageable lists still submit every real
allocation. Raw/structured SRV/UAV views preserve resource handles, element
offsets, extents and strides; resolution checks the live logical resource rather
than choosing a broader GPUVA alias. UAV views additionally require that exact
resource's unordered-access flag. Null views materialize empty descriptors.
Original SM 6.0 sparse structured loads at constant byte offsets raise into
individually bounded scalar accesses, without widening unused components.
Finite buffer arrays expand immutable table plans into individual register
bindings, then regroup complete reflected ranges into contiguous descriptor
spans. Register/offset endpoints, aggregate limits and overlaps are checked.
Finite-array support did not require a bridge-layout change. Scalar
R32_UINT/R32_SINT/R32_FLOAT typed SRV/UAV tables now execute through the
existing typed CPU helpers, including non-uniform selection, nulls and
post-record copies. Bridge ABI 4 explicitly carries a DXGI format and maps
it to FeMe's distinct format numbering; old compilation/dispatch versions
are rejected. Two/four-component R32 UINT/SINT/FLOAT SRVs additionally use
their actual eight/sixteen-byte element geometry and sparse component loads.
R8/RGBA8 UINT/SINT/UNORM and R16/RGBA16 UINT/SINT/FLOAT SRVs additionally use
their actual one/two/four/eight-byte element geometry and existing shared
decoders. Non-uniform live-view dimension queries count physical texels
independently of shader scalar/vector widths and component mappings.
Optional RG8/RG16 UINT/SINT views use two/four-byte physical elements through
the same geometry and compiler mapping helpers as images. Independent
owned/reference buffer controls cover mapped SRVs, live dimensions, UAV
loads/stores, replay and held execution.
All 25 mapped formats now admit owned and borrowed typed UAV bindings.
The complete mandatory fifteen-format additional set and optional
R32G32 FLOAT/UINT/SINT formats execute typed buffer loads/stores, allowing the
compiler-backed `TypedUAVLoadAdditionalFormats` flag. Format support remains
buffer-only, without texture/render-target support. Scalar/vector integer
stores use descriptor-gated destination-range saturation for narrow components;
the flag-clear shared path preserves existing Vulkan behavior.
Unbounded/general heaps, other optional typed formats, image
descriptors and broader residency remain open.
The shared typed-buffer runtime additionally applies descriptor-backed
component mappings after format decoding and before narrowing, including
constant zero/one and absent-format-component defaults. Invalid accesses still
return zero before mapping. Artifact ABI 11 rejects older descriptor layouts
and runtimes lacking saturation-flag semantics, without changing bridge ABI 4.
Owned typed SRV descriptors retain checked D3D component encodings through copies
and execution-time bridge 4 preparation. Original DXBC/DXIL, reference WARP and
held controls cover reordering, zero/one, absent-channel defaults and nulls
without shader recompilation. Non-default raw/structured mappings remain rejected.
Structured UAV views may associate a live UAV counter resource at a
4096-byte-aligned offset. Descriptor creation and ordered execution validate
the exact four-byte counter extent and owner; descriptors/copies retain the
resource identity rather than a stale host pointer. Null replacement clears
counter metadata. Bridge ABI 4 retains optional checked counter storage and
rejects old compilation/dispatch versions and malformed/non-structured
counter bindings. The existing CPU descriptor field and masked atomic
helper execute per-active-lane increments/decrements. Divergent fixed-counter
selection, non-uniform output arrays, post-record counter uploads, independent
system-WARP controls and held teardown pass. Bounded uint append writes ninety
unique invocation IDs into each counter-selected output region; consume reads
ninety distinct values from each separate structured source region. Both verify
exact counter counts, untouched guards/source data and final null-output
preservation. Consume data and counters may share one real WARP allocation at
disjoint checked offsets. General payload coverage and dynamically indexed
counter-expression parity remain open.
Predication captures resource/offset/operation for each dispatch or buffer
copy, then reads the exact 64-bit live buffer value at ordered execution.
Both zero-comparison operations suppress matching commands; barriers remain
unconditional. List reset disables predication, and pending submissions retain
their captured state. Direct/indirect DXBC/DXIL, separate system-WARP and held
teardown controls pass. Queries and remaining synchronization still stay open.
Placed buffer-footprint copies reuse the shared `FeMeImage` region walker.
The owned DDI accepts uncompressed mapped formats with physical pitched
layouts or matching physical/virtual pitched extents. Source/destination
formats must match; padded virtual extents and format conversion remain
unsupported. Signed DDI boxes, row/slice pitches, full logical footprints
and touched byte spans are checked before recording. Recorded commands
snapshot scalar geometry, then resolve live owners and copy rows/slices
under existing kernel ordering and predication. Public controls verify
different pitches, full/partial copies, exact padding/guards, unchanged
source storage and held execution after list/allocator release. Resources
remain alive through completion, as required by D3D12. This is buffer storage
with placed footprints, not texture allocation or image-view execution.
Shared mip-major layout computation accepts optional row/slice alignment
for texture preparation; default packed Vulkan geometry is unchanged.
Owned single-plane, single-sample uncompressed textures now materialize those
layouts with checked dimensions, mip counts, total sizes and optional required
row/slice pitches. Immutable geometry replaces borrowed creation-layout pointers.
The existing 96-byte WARP allocation metadata carries dimension, format,
pitch, total size and mip/array counts; no KMD change is required.
Shared imports reuse the original runtime-opened KMD allocation. Single-mip
nonarray 1D/2D imports validate the complete layout from the actual row pitch,
including alignment, overflow and logical/allocation bounds, without clearing
the original bytes. FeMe-created mip chains, arrays, volumes and planar textures
reserve 64 KiB after the application-visible heap in the same original KMD
allocation. A versioned, pointer-free header records the resource description,
logical heap/data sizes and explicit mip offsets, row pitches and slice pitches.
This is explicitly allocated UMD-owned storage, not inferred allocation padding
or a new WARP KMD private-data format. The existing allocation TotalSize includes
it; public heap/resource bounds do not.

Import validates the whole mapping before reading a local metadata snapshot,
then checks version, description/bind permissions, layout count, minimum pitches,
sample stride, nonoverlap and overflow-safe complete byte extents before
publishing any live resource. Failed imports unlock without taking ownership of
the runtime's allocation. The driver cannot identify the application's sharing
choice at creation, so every committed mip/array/volume or NV12/P010/P016
texture pays the additional 64 KiB. Unknown foreign layouts require a verified contract
or clean public refusal; recognizing FeMe metadata is not a sharing-policy
exception or a claim of cross-UMD compatibility.
Separate-process execution gates validate the same-UMD metadata contract for
mip chains, arrays and volumes. Named shared handles and bounded CPU events
ensure the exporter releases its resource, recording objects and handle before
the importer reads every subresource twice. Single-subresource R32_UINT and
RGBA8_UNORM 1D/2D and BC1_UNORM 2D textures additionally pass both cross-UMD
directions. A stock compressed allocation's permissive UAV binding bit does
not override the imported format's prohibition on UAV resource states.
Profile229 additionally defines the bounded R32_UINT stock-sharing contract,
measured independently in each direction against System32 WARP
10.0.26100.9818. Implicit native R32-family storage uses packed four-byte
texel rows, 16-byte-aligned array slices, packed volume depth slices and
16-byte-aligned mip starts, in mip-major order. Keeping that geometry across
the TYPELESS/FLOAT/UINT/SINT family preserves compatible placed alias layouts.
The portable layout helper has an optional independent mip alignment;
existing default callers retain their geometry.

A canonical foreign R32-family complex texture requires its exact base pitch
and allocation size equal to the 64 KiB-rounded compact data extent, as well
as all existing dimension, binding, state and original-mapping checks. This
is a positively selected stock contract, not pitch inference from allocation
size. FeMe exports still reserve their additional 64 KiB version1 trailer.
Larger imports require that trailer; malformed trailers cannot fall back to
the canonical path. Older 512-byte-slice version1 trailers remain readable
through their explicit metadata. Explicit required row-major pitches, other
format families and planar layouts are unchanged. Eight cross-UMD process
gates add both directions for mip chains, 1D/2D arrays and volumes using the
unchanged guarded imported-resource replay after exporter retirement.

Profile233 extends this positively selected contract from UINT to the
independently verified TYPELESS/FLOAT/SINT members, not other format families.
Before changing the selector,48 guarded process measurements verify the three
additional formats in all four stock/owned directions and mip/array/1D-array/
volume shapes. The diagnostic changes only the process-local format gate;
original predicate bytes are restored and the DLL file is unchanged. Twelve
unmodified owned imports reproduce removal. Permanent controls need no
override:72 additional required gates cover24 same-process and48 separate-process
routes, retaining exporter retirement, full guards/padding, upload preservation
and imported-resource replay. They use width11 and four mips, height7 where
applicable, three array layers or volume depth5, with simultaneous access.
This includes the previously
rejected11x7 three-layer four-mip FLOAT description. Native tests admit all four
formats in1D/2D/3D while preserving wrong-family/pitch, oversized dimensions,
truncated mapping and rollback checks. The old FLOAT-as-wrong-format fixture
now uses an unverified RGBA8 family instead; FLOAT is no longer a rejection
oracle.

Profile234 extends the independently verified canonical set to all26 mapped
typed formats, retaining R32_TYPELESS separately. A dedicated explicit selector
keeps that foreign contract independent of future codec or view-format additions.
The416 original guarded measurements cover26 formats, four shapes and all
four stock/owned process routes. They establish DWORD-aligned color rows,
16-byte nonvolume slices/mip starts and packed volume slices. The earlier
byte-packed-row candidate fails an R8 outgoing row at readback byte768; preserve
that failed experiment rather than treating UINT-sized rows as a general rule.
Implicit uncompressed color aliases now use the measured geometry. Required
row-major pitches, BC and planar geometry remain unchanged.

Explicit version1 imports continue to validate their actual physical minimum
row bytes, not the new implicit row alignment. Native controls exercise all27
canonical formats and older byte-packed rows with512-byte slices in1D/2D/3D,
including exact original row/mip/array addressing, payload preservation,
malformed headers, wrong pitches/unverified formats and mapping rollback.
The old wrong-format negative now uses an unverified RGBA8_TYPELESS import,
not the newly admitted RGBA8_UNORM. Existing legacy single-subresource pitch
handling and the separately charged64KiB metadata trailer are preserved.

The552 additional required public controls cover the remaining23 typed formats
through184 same-process and368 separate-process routes. They retain the larger
four-mip, simultaneous-access array/volume shapes and complete byte/padding/
guard, unchanged-upload, exporter-retirement and imported-resource replay
oracles. This implements the mapped typed storage contracts; it does not infer
foreign BC/plane layouts, unknown-format refusal or full W2 acceptance.

Profile235 separately verifies the remaining eight TYPELESS aliases and four
sampled-only formats: RG8/R16/RG16 UNORM and RGBA8 SRGB. All39 locally supported
uncompressed color storage formats now have explicit canonical contracts.
Their geometry is unchanged from profile234. The extra formats are not added
to the mapped typed UAV codec table; admitting shared storage does not add
format operations or capabilities.

The four sampled-only stock allocations additionally permit UAV binding
(`0x108` rather than `0x8`), even though the exported resource does not use it.
That permission must not become an unsupported resource UAV flag. Foreign
description construction reuses the existing sampled-only predicate alongside
the BC restriction, retaining the original allocation and data while narrowing
logical resource permissions. RGBA8/BGRA8 SRGB imports are the exception: like
stock, those resources keep UAV permission through their typeless family, and
only the sRGB UAV views themselves are rejected. Native canonical and
legacy-packed controls
include these permissive allocations, reject initial UAV states and later UAV
transitions, and preserve the malformed-header and original-mapping checks.
The192 independent guarded measurements establish the new twelve-format
contract before implementation; original entries and the DLL file are restored.
The288 additional required public controls preserve the four larger shapes and
all six same/separate-process routes. No foreign BC/plane or unknown-layout
inference, error substitution or additional refusal exception is introduced.

Profile236 adds all21 independently measured BC storage formats to the explicit
canonical selector, for60 nonplanar formats. Implicit BC storage retains its
block rows and uses16-byte nonvolume slices and mip starts. Required row-major
pitches, color and planar geometry are unchanged. The168 independent guarded
process measurements cover four-mip2D textures and three-layer arrays through
all four stock/owned routes with block-valid12x8 top dimensions and simultaneous
access. Without the candidate, all21 inbound array imports remove; BC1 outbound
array readback also corrupts subresource1. Original diagnostic entry bytes and
the DLL file are restored.

Native canonical and older512-byte-slice metadata controls cover every BC
format with and without array layers. Block-aware physical row validation,
exact pitch/extent, original-allocation mapping, malformed-trailer rollback
and UAV-state restrictions remain. The unverified-format negative now uses
NV12 rather than newly admitted BC1. No BC1D/3D support is implied.
The252 additional required public controls cover84 same-process and168
separate-process routes. They retain the full byte/padding/guard, upload,
exporter-retirement and fresh replay oracles. Shared format parsing selects
the longest prefix, distinguishing BC1 from BC1 SRGB/TYPELESS; its storage-only
name/enum metadata does not add ordinary typed shader operations. Foreign
planes and unknown-layout clean refusal remain separate W2 requirements.

Profile237 implements the independently measured NV12/P010/P016 contract.
Fifteen original stock allocation captures establish DWORD-aligned rows and
array-major adjacent luma/chroma planes with16-byte full-layer strides.
Every synthetic payload row matches at8x6 scalar/two-layer,6x4 scalar,10x8
scalar and14x6 three-layer shapes. Stock private allocation height includes
both planes, unlike FeMe's outgoing logical height. Normalize a stock height
only when validated logical dimensions, exact pitch and exact64KiB-rounded
compact data extent establish the canonical contract. Do not infer this from
base pitch alone or normalize older owned metadata by divisibility alone.

FeMe exports retain their separately charged version1 trailers and logical
private height. New interleaved plane tables must exactly match validated
canonical geometry, including the complete data extent and every plane's
offset/row/slice/sample stride. Older256-byte-row/512-byte-slice plane-major
metadata retains its explicit bounds/nonoverlap checks. Larger allocations
still require valid metadata; malformed trailers never fall back to canonical
storage. The unused stock UAV allocation permission is restricted for planar
resources without enabling UAV states or views.

Plane data-access validation uses the actual row/height span, not the shared
array stride, so adjacent planes retain independent states and pending split
transitions. Native scalar/array canonical/new-version1/legacy imports cover
all three formats at8x6,6x4,10x8 and14x6, retaining malformed metadata, mapping
rollback and UAV-state rejection. Twelve required public process controls add
both cross-UMD directions with unchanged payload/padding/guard, upload,
exporter-retirement and fresh replay oracles. The six independent stock
source-copy controls remain: stock-to-stock planar imported readback still
removes independently, and is not claimed as passing parity or a new exception.
Unknown foreign layouts and remaining W2 operations/accounting stay open.

Profile230 separately measured the refusal boundary for the then-unrecognized
stock R32_FLOAT mip/array import. Stock import succeeded, but the owned
rejection removes the device. Providing valid private sizes while retaining
the original open description does not repair it; tested unsupported,
interface and unavailable HRESULTs, including DXGI_DDI_ERR_UNSUPPORTED,
also map to removal. A control returning E_OUTOFMEMORY propagates cleanly,
but that is not an honest substitute for unsupported-layout rejection.
Profile231 tests six further mappings with the same restored sizing/open
diagnostic: E_INVALIDARG, HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED),
HRESULT_FROM_WIN32(ERROR_INVALID_DATA), DXGI_ERROR_INVALID_CALL, E_ACCESSDENIED
and E_HANDLE. Each still returns public0x887a0005 with removal0x887a0020.
The stock importer and OOM propagation controls remain healthy. These results
rule out those substitutions, not all possible integration architectures.
There is no verified general clean-refusal path from these experiments.
Profile233 repairs that particular resource by implementing its measured
storage contract; it does not turn the historical HRESULT experiments into
a general rejection guarantee.
The requirement remains unchanged: extend independently verified foreign
contracts or obtain an explicit policy/architecture decision before claiming
the remaining sharing boundary closed. No second exception is authorized.
NV12/P010/P016 scalar and two-layer textures retain both explicit plane
records in same-process and separate-process owned imports. Stock imported
planar readback currently removes its device; independent stock source-copy
controls deliberately read the original exported resource instead and are
not counted as import parity. No foreign plane offsets are inferred.
D3D subresource indices map to `(mip = index % mipCount, layer = index /
mipCount)` against mip-major storage. The stock runtime's SELECT_SUBRESOURCE
copy layout carries an index in the placement offset; recording resolves it
to checked owned physical geometry and a byte offset. Textures remain excluded
from shader buffer/GPUVA lookup. Per-subresource transition indices are checked.
Eight owned/reference and held controls execute exact mipmapped 3D/2D-array
copy/readback, with distinct layers/mips, partial regions, padding/guards,
source preservation and recording-object release. Texture shader views,
samplers, compressed/depth/stencil/planar/MS storage and broader resource classes
remain open. Shared DXIL image/sampler bindings now normalize into independent
checked heap prefixes with qualified image namespaces and artifact ABI 12.
Native CPU SIMD/scalar/AOT controls exercise those bindings. Windows bridge 5
also admits checked borrowed image views and finite sampler bindings, copying
private mip-layout POD fields into CPU layouts rather than aliasing structs.
Namespace, dimension, format, layout spans, mip counts, pointer/count pairs and
sampler state are validated before execution. Image and sampler ranges use their
own heaps; missing and duplicate required descriptors are explicit errors.
Direct3D SRV loads opt into component mappings through
`FEME_IMAGE_LOAD_SWIZZLE`; Vulkan storage reads remain unmapped. Raised UAV loads
use mip zero rather than DXIL's unused/undefined operand. Original native
image/sampler heap indexing was rejected, including retained pipelines, until
the bridge could provide actual dynamic heaps. W6 slice 3 provides them: the
dispatch carries one `FeMeWarpDescriptorHeapSpace` binding per heap slot, and
empty or other-class slots read as null descriptors (see the W6 SM 6.6 section
of the roadmap). Borrowed-view tests alone do not
establish owned DDI views. Owned finite texture SRVs now copy the native DDI
description and resolve selected mip/layer spans from live resource geometry.
The normalizer admits 1D/2D/3D/cube descriptions with checked resource identity,
format, dimensions, mip/layer limits and cube faces; nonzero minimum-LOD clamps
and plane slices remain unsupported. Textures stay excluded from buffer/GPUVA
lookup. Original native DXIL owned/reference controls exercise 2D arrays,
including singleton-array views whose DDI erases the public array distinction,
SRV mappings, OOB/null loads, dimensions from a live view, post-record descriptor
copies, replay and queue-held list/allocator release. Resources, shader-visible
heaps, root signatures and PSOs remain alive until completion. Null-view
dimension queries are not part of that reference oracle: the installed WARP JIT
faulted on the exploratory query; live-view queries and null loads pass
independently. Other dimensions/formats need their execution matrix. Owned
1D/2D texture UAV descriptions now select one mip and checked array spans
through the same normalizer with unordered-access permission. Descriptor slots
copy native UAV metadata; submission-local resolution uses the qualified UAV
image namespace and opts integer stores into Direct3D saturation.
Shared DXIL full-texel stores canonicalize FP32/i32 scalar/vector payloads for
1D/array, 2D/array and 3D into existing image-store helpers. Unsupported
non-heap, read-only, ROV or mismatched coordinate/texel shapes receive early
diagnostics. Native volume UAVs now validate selected mip/FirstW/WSize metadata.
Reference execution reports the full mip depth and maps logical Z through
FirstW, including a tested in-resource access beyond WSize. Bridge 6 and artifact
ABI 13 preserve a separate `FirstDepthSlice` origin without shifting the layout
or weakening its full-resource bounds. Loads, stores and atomics share checked
physical-depth addressing; zero origins preserve existing Vulkan/SRV behavior.
Original-DXIL owned/reference 2D-array controls verify selected mip/layer writes,
loads and dimensions, OOB/null loads/stores, live CPU-source descriptor copies,
replay and held teardown. Readback covers every subresource and padding rather
than only shader output, preserving untouched texels, other mips/layers, guards
and upload storage. The same complete-readback controls now execute selected
3D mip/W-slice origins, full-mip dimensions, live copies, nulls and held teardown.
Reference probes do not establish behavior beyond the physical mip; FeMe
rejects those accesses rather than relying on allocation padding.
Native narrow integer controls now exercise R8/RG8/R16/RG16 and RGBA8/RGBA16 UINT/SINT
stores/loads, saturation, missing channels and nulls. Active OOB typed-UAV loads
retain format-default missing channels; null/masked loads remain all-zero.
`FEME_IMAGE_OOB_FORMAT_DEFAULTS` and artifact ABI 14 gate this without changing
Vulkan or SRV behavior. Other optional formats and remaining dimensional/format execution
coverage stay open. Additional original-DXIL controls execute UINT 1D/2D scalar
and array SRVs/UAVs, including singleton arrays, plus selected 3D SRVs.
Scalar resources use their actual two-subresource extent; arrays retain all
six, including untouched layers. Shader array semantics and out-of-range
layer guards remain intact when the selected native view contains one layer.
3D SRVs use the selected mip's full depth without the UAV's FirstW origin.
Live copies, mappings, nulls, replay and held lifetime reuse the existing
normalizer; UAV readback covers every subresource, footprint padding and upload
guard.
The complete currently mapped 25-format 2D-array UAV matrix also executes
FP32/FP16 and UNORM loads/stores plus 32-bit scalar/vector integers. Independent
packed-byte oracles check exact FP32/representable-FP16 encodings and UNORM
clamping/nearest-even midpoint conversion. Separate numeric oracles check
decoded loads, missing/OOB default channels and null zeros. Descriptor updates,
selected mip/layers, replay and held teardown reuse the same full-readback
controls. This does not complete optional or cross-dimensional format coverage.
Owned CPU/shader-visible sampler heaps now use checked
heap-type-specific creation/copy paths and shared canonical state validation.
Native inactive anisotropy/comparison fields normalize before validation.
Resource and sampler heaps coexist, selected by type rather than bind order;
changing either heap invalidates tables, while reordering the same heaps preserves
them. Mixed sampler/resource ranges in one table and sampler data flags are
rejected.

Native scalar static samplers copy register/space/visibility, filter/address/LOD
and float border enums into root-owned state, then ALL-visible state into each
recording. They cost no root DWORDs but share the finite 64-binding preparation
limit. Static/table and same-stage collisions are checked; disjoint conventional
stage visibility is admitted without exposing it to compute. Newer integer-border
root versions remain unsupported. Static execution fixtures use separate scalar
sampler declarations: the stock runtime rejects a dynamically indexed array
covered only by scalar static samplers before issuing shader DDIs.
Original-DXIL owned/reference controls execute point/linear filtering,
clamp/custom-border/opaque-black addressing and sRGB and all fourteen BC 2D-array
mirrored-repeat/mirror-once addressing through dynamic heaps and scalar static
root samplers,
copied live dynamic sampler updates, null images, replay and held
list/allocator/CPU-heap release. Complete sampling
operation/format coverage remains open. Native cube/cube-array FP32
`SampleLevel` controls cover all six face orientations at exact texel centers
with point and linear samplers. Eight-thread groups execute two four-lane
waves, including non-uniform image/sampler/cube selection. Selected native
face ranges keep physical face counts distinct from reported logical cubes;
live copies, nulls, replay, held teardown and unchanged uploads are checked.
Seam/edge/filter and remaining sampling/format coverage stay open. See the
implementation log and v110
inventory.

The current private compiler boundary is bridge 22/artifact ABI 20. Bridge22
adds checked typed-UAV clear packing through a POD export: UINT clears preserve
low channel bits without conversion; FLOAT clears reuse shared FLOAT/UNORM
conversion. Native command snapshots retain packed bytes and element width
for typed buffers and every admitted image dimension.
Structured UINT clears reuse checked DWORD-range execution: view offsets and
sizes retain their structure stride, rectangles address DWORDs, and counter
storage is outside the cleared range. CPU descriptor snapshots and submitted
commands retain values and rectangles through held execution and replay.
Shader-info
PODs additionally export logical compute threadgroup XYZ dimensions directly
from CompiledStage, without wave-size rounding; non-compute stages report
zero dimensions. Older bridge versions and truncated shader-info structures
are rejected before acquiring compiled objects. DXBC/DXIL grouped controls
validate 5x3x2 dimensions despite four-lane waves, while singleton compute
and vertex controls validate their distinct metadata. Native compute statistics
reuse this metadata as described below. Earlier bridge
numbers in the incremental descriptions above identify historical introductions.
Bridge15 retains the C POD byte layouts but removes fixed256 native binding
storage. Recording grows fallibly and submission clones own deep copies of
used rows. Descriptor classification stays under the existing descriptor lock;
buffer/image/sampler arrays, layouts and access spans are allocated to actual
class counts before filling, without relocating borrowed pointers afterward.
Borrowed dispatch likewise owns count-sized input, finite-prefix, layout,
decode and guard storage. Sorted identity indices preserve original callback
indices while avoiding quadratic matching; recording canonicalizes aliases
once and explicitly rejects inconsistent targets. Allocation errors report
E_OUTOFMEMORY; general shared compiler/JIT allocation recovery is not promised.
Protocol uint32 counts, normative root/heap limits and available memory remain
limits, not a fixed descriptor budget or a higher binding-tier advertisement.

Captured reachable root-buffer requirements also retain structured element
byte strides from the original module's data layout. No LLVM types or context
are borrowed by compiled shader/pipeline wrappers. A private bridge validation
entry point checks every matching declaration before direct recording and at
direct/indirect execution: CBVs require 256-byte alignment and raw and
structured SRV/UAVs four bytes. Structured strides must be valid, but as in
stock WARP, which treats a root view as a raw base address, a structured base
need not be a stride multiple; element I is at base + I * stride.
Null clearing remains valid. Owned/reference original-DXIL SRV/UAV controls at
strides 20, 32 and 2048 place records four bytes past a stride multiple and
preserve full source records/padding and output guards
through replay and held definition teardown. The full root volatility matrix
remains open.

Native root identity is a checked monotonic generation, not the driver-private
storage address. Command lists and indirect layouts capture that value alongside
their owned parameter snapshots. Recreating a root at the same private address
must refresh bound metadata and cannot satisfy an older signature's identity.
Generation exhaustion fails explicitly rather than wrapping to a live identity.
Native DDI fixtures deliberately reuse one storage block across CBV/SRV/UAV root
definitions. This hardens owned snapshots without extending public application
object-lifetime guarantees.

Native BEGIN_ONLY/END_ONLY transition barriers reuse checked resource and
subresource ownership. CPU storage has stable layouts and serial command
execution, so each half conservatively emits the existing full CPU memory
fence instead of asynchronous layout conversion. Simultaneous begin/end flags
are invalid. Four owned/reference controls split texture upload transitions
around independent resource uploads before executing original DXIL with live
selected views, full guards, nulls, replay and held recording lifetime.
This does not claim complete state/transition validation or the full barrier
matrix.

Bridge 9 enumerates captured primitive compute binding requirements into caller
POD storage, including from retained pipeline wrappers. Native table preparation
visits only complete live declarations, deduplicating repeated helper uses.
Checked 64-bit register intervals validate root overlaps without expanding
descriptor ranges into the preparation budget. Unbounded intervals end at
2^32; an APPEND range cannot follow an unbounded cursor. Selected table offsets
must still resolve inside a live heap. Four owned/reference original-DXIL
controls use a tier-1-legal
128-descriptor SRV range and a small heap, with exact mip/layer, null, guard,
replay and held-lifetime oracles. Larger and unbounded roots pass native DDI
validation, not general public runtime execution: advertised binding tier 1
rejects large/unbounded UAV tables before the DDI. Do not raise the tier merely
to bypass runtime validation. Unbounded shader arrays and higher-tier resource
binding remain open.

Prepared and borrowed buffer/image/sampler storage is fallible and count-sized,
separate from the unchanged 64 root parameter and DWORD limits. Native
recording, dispatch preparation and compiler range binding no longer share a
fixed descriptor budget. Four further owned/reference controls use a complete 128-element
shader SRV declaration with divergent indices 126/127, not merely a wide root.
Retained requirement enumeration verifies the full declaration despite repeated
helper uses. Every heap slot is initialized, copied views stay live, and null,
selected mip/layer, full guard, replay and held recording-lifetime oracles pass.
Owned unbounded shader arrays and higher-tier binding remain unsupported.

Shared CPU preparation now provides checked, dispatch-owned physical extents
for multiple reflected unbounded buffer/image/sampler ranges. It appends only
runtime-supplied descriptors after finite and native-dynamic slots, preserving
their indices, and retains a reflection-ordered range table. All heap sizes,
finite prefix bounds and root-constant sizes are checked before descriptor
copies; JIT dispatch returns preparation errors. Binding-tier advertisements
remain unchanged.
Opt-in CPU compute now resolves bound indices through an artifact19 runtime
range pointer/count, consuming reserved compute slots without changing byte
size or preceding offsets. Divergent buffer and explicit-LOD image/sampler
arrays execute with partial waves, per-range OOB isolation and runtime rebinding.
Default CPU/Vulkan admission remains unchanged. Bridge16 enables native compute
runtime lookup when a captured declaration is unbounded. DXC zero-count
requirements normalize to UINT32_MAX for retained root coverage; no finite
count is guessed. The private dispatch POD appends explicit borrowed extents,
with one class/namespace/space/register/count identity per reflected variable
range. Every slot in a nonempty extent must have a valid supplied descriptor.
Missing, duplicate, unknown, finite, malformed and overflowing extents fail
before execution. Zero extents are valid; existing resource OOB semantics and
valid nearest/repeat OOB sampler defaults remain unchanged.
Original-DXIL unsized buffer/image/sampler arrays and a second adjacent buffer
range execute beside a finite output with explicit300/299/zero counts, partial
waves, independent per-class OOB isolation, original callback identities,
rebinding and complete guards. Actual extents are independent of the number
of supplied rows. This is a dense borrowed contract, not live owned heap
acceptance. Bridge17 now connects owned unbounded recording and execution.
Retained requirements export physical heap class, buffer view kind and structured
stride without borrowing LLVM types. Actual extents derive from heap capacity,
table base/range offsets and register limits; zero extents are legal.
Recorded metadata and deep submission copies retain these extents independently
of source roots and command-pool resets. Execution-time classification under the
descriptor lock prepares class-specific arrays. Mixed/uninitialized dormant
slots retain explicit validation errors rather than becoming accepted null views.
The cooperative callback checks only executed slots, translating physical indices
back to original class-specific bridge input indices. Wrong class/kind/stride and
uninitialized active slots fail before descriptor/data reads; the first error
suppresses later work while preserving completed wave writes.
Native original-DXIL controls execute all-class arrays beside a real owned UAV
output, including a second zero/nonzero runtime buffer range, partial waves,
full allocation guards, live post-record descriptor changes, source-root destruction,
pool reset and balanced allocation/context/fence teardown. The native DDI
allocation fixture also executes non-null raw buffer inputs and R32_FLOAT2D
images with two mips. Five lanes select distinct buffer views, point/linear
samplers and live mip views; valid post-record buffer/image/sampler replacement
changes the expected output. Read-only input contents and both full64KiB
allocations remain unchanged, including padding. All three resources share a
device owner but use distinct callback allocations and balanced teardown.
Invalid-class/kind and second-wave failure cases retain these real inputs.
This is scoped native DDI evidence, not public higher-tier admission or a
complete runtime format/dimension/volatility matrix. Complete root/volatility
and higher-tier public binding acceptance remain open;
artifact20, binding tier1 and WARP KMD ABI are unchanged. Original-DXIL
structured runtime controls additionally execute `StructuredBuffer<uint3>`
with retained12-byte stride and nonzero element loads. Fourteen native
null/non-null output variants repeat live rebinding, mixed dormant slots,
active class/kind denial, and a valid structured view with incorrect16-byte
stride. The latter fails before reads. An independent raw sentinel shares
the allocation without changing its own kind, and zero extents, partial
completion and full allocation guards remain checked. Complete structured/
typed runtime, counter and volatility acceptance is not inferred.
Bridge18 additionally retains the original DXIL texture resource kind through
requirements and command/submission snapshots. Native runtime image slots
compare live SRV/UAV dimensions to the shader's1D/2D/3D/cube family before
image metadata preparation. Mismatches retain explicit errors and only fail
on executed access. A dormant1D slot in the2D array remains legal; live
replacement of an accessed2D slot with a valid null1D view returns E_INVALIDARG
without reads, output or device removal. Fourteen raw and sixteen structured
native null/non-null variants preserve input/output guards and ownership.
The native DDI uses one base dimension for array/nonarray views, so this check
does not prove arrayness, component type, planes or multisample compatibility.
Older/truncated bridge PODs are rejected; artifact20 and WARP KMD ABI remain.
Bridge19 also exports the retained original shader sampler mode and includes
it in native command/submission alias consistency. Execution-time runtime
sampler classification checks comparison versus ordinary reduction mode;
min/max reduction remain ordinary. Dormant mismatches retain explicit errors
without rejecting dispatch, while a live mismatch at an accessed slot returns
E_INVALIDARG before output. Original-DXIL SampleLevel/SampleCmpLevelZero
controls execute null/non-null inputs, point/linear filters, ordinary min/max
reduction and live comparison-function replacement. Sixteen raw ordinary,
eighteen structured ordinary and sixteen raw comparison output variants
retain prior class/kind/stride/dimension failures, partial completion, zero
extents, complete allocation guards and balanced lifetime.
This does not complete the sampling, static/dynamic root volatility or public
higher-tier acceptance matrices.
Owned finite table rows now use the same retained class/kind/stride/image/
sampler validation. Class-specific storage follows shader requirements rather
than live slot contents; a callback is connected whenever a table is present.
Dormant mixed/uninitialized/mismatched slots retain explicit errors without
eager dispatch rejection. Actual invalid accesses fail before descriptor/data
reads instead of becoming accepted null descriptors. Direct root descriptors
and root-validated static samplers retain their existing paths.
The finite original-DXIL300-row arrays and retained901-row root control now
include dormant mixed/uninitialized/wrong-dimension/wrong-mode slots.
Twelve finite null/non-null output variants verify real inputs, live rebinding,
active class/kind/dimension/mode denial, full allocation guards and balanced
lifetime. This does not imply complete finite type or volatility acceptance.
Bridge20 retains original typed buffer/image scalar class (float/normalized,
uint or sint) through requirements and native command/submission snapshots.
Finite and runtime table slots compare the live SRV/UAV view format against
that class before metadata preparation. The native classifier reuses supported
texture-view format admission, rejecting unknown/typeless formats rather than
defaulting them to float. Raw/structured buffers keep independent kind/stride
rules. Like stock WARP, a typed UAV declaration over a raw or structured view
(counter included) addresses the view as 32-bit elements of the declared
uint/sint/float class instead of failing; typed SRV declarations over
non-typed views still fail. Dormant component mismatches retain errors
without rejecting dispatch;
active mismatches fail before reads, including otherwise valid null views.
Original-DXIL `Buffer<uint>` runtime arrays execute actual allocation inputs,
live rebinding, an independent raw sentinel, zero extents, partial failure and
full input/output allocation guards. Signed-buffer and unsigned-image live
replacements exercise component errors independently of kind/dimension errors.
This does not establish arrayness, plane/MSAA, complete format/sampling,
volatility or public higher-tier acceptance. CPU artifact20, stock WARP KMD,
binding tier1 and default Vulkan behavior remain unchanged.
Native image-kind validation also checks view shape: nonarray1D/2D declarations
require exactly one layer, and single-cube declarations require one cube.
Array declarations still accept singleton views because native DDI dimensions
erase that public distinction. Volume behavior is unchanged. Dormant shape
mismatches retain explicit errors; accessed live two-layer views used by a2D
shader fail before metadata preparation and output. Finite and runtime
raw/structured/typed/comparison controls retain full allocation guards and
lifetime checks. Plane/MSAA and broader resource acceptance remain open.
Bridge21 additionally prepares borrowed2DMS/2DMSArray SRVs through existing
CPU sample-count/stride addressing. Samples are tightly interleaved per texel;
checked row/slice/allocation geometry includes every sample and array layer.
Only one mip, one plane and mapped uncompressed formats are admitted, with
power-of-two sample counts up to32. Non-MS multiple samples, MS UAVs, compressed
MS formats and malformed extents reject before execution. Original SM6.0
bound resource raising now retains the SRV metadata sample count and rebuilds
`dx.MSTexture`, reusing the existing load.ms and dimension lowering.
Original-DXIL five-thread controls execute uint/float sample loads, array
layers, dimensions, null/OOB samples/coordinates/layers, live layout/source
updates and guarded inaccessible-source denial with full allocation guards.
This is borrowed compiler preparation, not owned native MSAA allocation/views,
public quality-level support or completed W2 MSAA acceptance. CPU artifact20,
stock WARP KMD, Vulkan advertisements and product FL null remain unchanged.
Actual counter operations on non-null structured UAVs now invoke the existing
counter-access guard before missing storage returns zero. This lets native
execution report absent counter resources without rejecting ordinary accesses
or dormant counter branches declaration-wide. Null/OOB/inactive operations
retain no-poll behavior; absent guards preserve existing zero/no-op semantics.
Runtime and original-DXIL five-thread controls cover denied and valid counters,
live removal, empty groups, ordinary loads with dormant counters and later
executed missing counters. Bridge21/artifact20 and public admission are unchanged;
complete counter/root/volatility acceptance remains separate.
Original-DXIL borrowed
300-element arrays for all three classes execute indices258/299, reversed
binding order, point/linear explicit LOD, partial waves, callback identities,
rebinding and complete guards. The native901-row all-null control separately
checks recording, submission copies, source-pool reset, live resolution and
balanced teardown; it is not a non-null application-resource or public-tier
acceptance claim.

Native root table rows are also count-sized through validation, public root
serialization conversion, retained root storage and command-list snapshots.
Their count is separate from64 root parameters/DWORDs and the existing
static-sampler limit. Checked row-count accumulation precedes allocation;
failure preserves caller private outputs and existing command-list root state.
An81-range table plus three other tables executes the finite901-row control
after caller metadata mutation and source-root destruction before dispatch
recording. Late range overlap and combined count overflow reject explicitly.
The existing64KiB serialized-root guard and uint32 protocol remain; bridge16,
artifact19, WARP KMD, Vulkan advertisements and binding tier1 do not change.
General root/volatility and public higher-tier acceptance remain open.

Artifact20 supplies accessed-descriptor validation, connected by bridge17 to
live owned unbounded heaps. An optional cooperative compute guard callback
validates class0/1/2 physical buffer/image/sampler indices at actual operations,
not handle creation. Runtime bound lookup precedes validation; inactive/OOB
indices and dormant slots do not poll, including samplers beside an OOB image.
Uniform operation results remain lane-aware, and unmasked image metadata
queries are gated too. Failure records the first error and prevents descriptor/
data reads; null callbacks and valid default OOB samplers preserve behavior.
CPU tests exercise partial waves, runtime mixed dormant slots, callback-dependent
uniform results, per-class denial, metadata and complete output guards.
The dispatch byte layout and unmodified WARP KMD ABI do not change. Bridge17
appends requirement metadata and a borrowed descriptor callback to the PODs;
older/truncated versions are rejected.
Owned classification and extent derivation now execute through the bridge17
contract above. Complete volatility and public higher-tier acceptance remain
open; binding tier1 is not raised. Default Vulkan behavior and product FL null
are unchanged.

Native R32_FLOAT 2D-array comparison samplers execute original-DXIL
SampleCmpLevelZero through the existing shared comparison helpers. All eight
comparison functions execute both point and linear filtering, with comparison
performed before filtering: exact quarter-weight results distinguish this from
comparing an interpolated depth. Live table copies and copied static samplers
retain independent resource/sampler namespaces and validate comparison mode
through captured root requirements. Selected mip/layer metadata, equality and
unequal references, border/clamp, nulls including ALWAYS, freshly seeded replay,
complete output/upload guards and held recording lifetime pass owned/reference
controls. The harness packs scalar FP32 image storage rather than converting
already packed bits as ordinary four-component sampler fixtures do.
Other sampling operations, dimensions/formats and filter modes remain open.

Native 0022 aliasing barriers accept nonempty finite buffer byte ranges bounded
by the selected logical resource, not backing allocation padding or a larger
overlapping alias. End is exclusive. The (0, UINT64_MAX) whole-range marker is
retained; full texture ranges validate their selected native subresource.
Null resource handles require a global cache operation and ignore subresource
and nonempty range hints. Stable CPU layouts permit conservative full fences
for every admitted range, with existing unpredicated execution and resource
ownership checks. Finite row-major texture ranges additionally use the selected
physical subresource's slice pitch and mip depth, not just active texel bytes or
row pitch times height. Default native slice pitch includes 512-byte alignment. Array
layers have individual subresource extents; 3D mips include their shrinking
depth. The existing real callback allocation fixtures also build into compiler
DDI tests, preserving standalone scenarios while testing actual native resource
geometry and command-list ranged-barrier admission across all five ordinary
texture shapes. Supported transition/split/state/promotion/decay execution is
described below; complete resource/queue acceptance remains separate.
Adapter-dependent texture layouts retain the required full-range marker rather
than accepting finite byte hints merely because FeMe internally stores them
linearly.

The published atomic-copy DDI reuses the buffer-region callback signature,
with a four/eight-byte primary element. Recording shares ordinary copy
ownership/bounds validation and additionally requires natural source and
destination alignment. Execution uses Windows interlocked load/exchange,
not an ordinary byte copy. Ranged cache barriers admit ordinary, aliasing and
atomic-copy qualifiers with acquire/release halves, conservatively fencing
before primary publication; unknown flags and simultaneous halves are rejected.
Twelve owned/reference direct/compute/copy controls execute UINT and UINT64
copies with two dependent resource ranges and zero dependencies. Independent
primary/payload snapshots precede repeated primary replacement. Complete
guards, high bits, fresh post-recording source seeds, unchanged uploads,
direct/compute predication and held list/allocator lifetimes pass. Copy lists
omit unsupported predication. This does not advertise 64-bit shader atomics
or establish general contention/conformance.

Native command signatures additionally admit up to 64 packed inline-constant
arguments followed by DISPATCH. The signature's owned root, ALL-visible constant
parameter indices/spans and padded stride validate before acquisition. The
signature copies its action layout; ExecuteIndirect requires the matching root
identity and captures the layout and inherited bindings without retaining caller
descriptors. Submission-local constant storage supplies each command's packed
updates without mutating the recorded snapshot. After recording, only the
modified constant ranges reset to zero, including a zero execution count; other
DWORDs and bindings remain inherited. Four original-DXIL owned/reference controls
check two partially modified roots, tight fields with padded stride, fresh
execution-time arguments, count limits and zero groups, an independent direct
post-indirect reset oracle, every guard byte, replay and held signature/code
lifetime.

Packed CBV/SRV/UAV root arguments additionally resolve each command's live owned
GPUVA at execution, with compatible ALL-visible buffer parameters and UAV
permission checks. Only modified buffer roots reset to null; the runtime's null
clearing setters are accepted without looking up address zero. Root slots and
nonoverlapping constant ranges must increase, matching stock runtime validation.
CBVs retain 256-byte address alignment; raw SRV/UAV roots use the required four
bytes rather than an artificial 16-byte restriction. Twelve original-DXIL
owned/reference controls combine a partial constant update with each root
descriptor type. An eight-byte address starts at packed offset four, while raw
source and rebound addresses are four-byte but not 16-byte aligned. Multiple
live addresses, count/zero-group cases, inherited output/constant roots, explicit
post-indirect buffer rebinding, full input/output/guard bytes, fresh replay and
held code/signature lifetime pass. Structured-root stride/volatility validation
remains open.

W3 graphics signatures end in DRAW or DRAW_INDEXED. Before the terminal they
may also carry VERTEX_BUFFER_VIEW arguments for distinct slots, one
INDEX_BUFFER_VIEW argument for an indexed draw, and constant/CBV/SRV/UAV
arguments checked against the graphics root signature at each parameter's
visibility. ExecuteIndirect prepares one ordinary draw snapshot, with the
pipeline, views, root state and query statistics of a direct draw, and stores
the signature layout beside it. Execution reads the clamped argument range once
through the shared indirect-argument helper. Each command copies the snapshot's
bindings and patches its views, root values and draw parameters. Commands with
zero vertices or instances are skipped, as stock skips them. After recording,
every root constant range, root address, vertex slot and index view the
signature set resets, even for a zero count, matching stock. Predication and
open queries apply to the whole call exactly as to a direct draw.

Graphics bundles keep an admitted log instead of a command snapshot. Each bundle
DDI encodes its by-value arguments, plus any caller arrays it copies, into
reserved word storage and appends an op holding its replay function and offset.
Allocation failure reports through the list-local recording error, so Close
fails. Most DDIs log through one generic wrapper that replays the matching
direct-list DDI; entries with arrays or handles have small custom encoders.
ExecuteBundle validates the bundle as before, retains its log, and replays
every op through the real direct-list DDIs into the caller at record time.
Replayed calls therefore get the caller's inheritance and leak-back for free:
a bundle sees the caller's root arguments, views and targets, and the state it
sets persists in the caller. The runtime's empty SetDescriptorHeaps at bundle
creation or reset is not logged, so bundles use the caller's heaps. A log is
reference-counted and can be replayed into many lists. The runtime rejects
bundle ExecuteIndirect with a count buffer or state-changing signature at
Close, and replayed draw-only indirect calls use the graphics indirect path
above.

Before resource normalization, compute compilation captures owned primitive
binding requirements from the entry point and reachable helpers. Retained
shader/pipeline wrappers share this immutable snapshot without retaining LLVM
IR or its context. The native DDI copies a serialized Root Signature 1.1 blob
at root creation using explicit public-SDK field conversions and
D3D12SerializeVersionedRootSignature, including normalized inactive sampler
fields. This is a public runtime serializer, not a WARP implementation forward.

Shared DXIL raising/lowering additionally accepts scalar R32_UINT/R32_SINT
1D/array, 2D/array and 3D UAV atomics. Atomic-only legacy texture handles infer one component rather
than the unrelated four-component fallback. Shape-checked image pointers lower
to existing shared add/bitwise/signed-or-unsigned min/max/exchange/CAS helpers;
the Direct3D original-value result is preserved without exposing an LLVM CAS
success flag. Borrowed-image original-DXIL controls check the complete operation
chain, successful/failed compare exchange/store, non-uniform selection, nulls,
out-of-bounds accesses, every image/output guard and fresh retained replay.
Eight additional owned/reference stock-D3D12 controls execute the same signed
and unsigned operation chain through live copied native mip views. Separate
x/y OOB accesses and null replacement preserve zero results. Each recorded
replay reseeds all image subresources and output before dispatch, preventing
previous atomic results from satisfying the oracle. Exact previous values,
final texels, every untouched subresource/padding/upload byte and gated
recording lifetime pass. Resources, GPU heaps, roots and PSOs stay alive
through completion. Thirty-two further owned/reference controls extend this
same checked path to 1D/array, 2D-array and 3D textures. Scalar coordinates,
array-layer coordinates and volume depth coordinates select the matching
existing shared atomic helpers. Native selected layer/W origins retain their
physical storage offsets, with OOB layer/depth zeros and full-subresource
guards. ROV and 64-bit atomics remain unsupported; the full atomic matrix
is not closed.

Borrowed RGBA8 sRGB SRVs use the existing shared CPU image decoder and sampler:
RGB conversion precedes filtering, while alpha stays linear. Image preparation
admits this four-byte format independently of typed-buffer formats and rejects
sRGB UAVs, including null UAV descriptions. Original-DXIL retained/concurrent
pipeline controls check all channels against an independent double-precision
sRGB transfer-function oracle, including both sides of the decoding breakpoint,
point/linear wrap/clamp samples, null/OOB loads, changed source bytes and
replayed bindings. Every pitched source and output guard remains intact.
Native texture allocation and exact-format pitched copies now use texture byte
geometry independently of typed-buffer admission. Like stock, RGBA8/BGRA8 sRGB
resources accept the UAV permission flag; sRGB UAV descriptions are rejected
before materialization. Eight owned/reference
2D-array dynamic/static sampler controls reuse selected mip/layer views,
post-record descriptor copies, point/linear clamp/border sampling, nulls, replay
and held recording
lifetime. Independent transfer-function oracles verify RGB filtering and linear
alpha; legal fractional border colors and static opaque-black alpha are already
linear, not sRGB-encoded.
Samples use 1e-6 absolute tolerance while dimensions, source/output padding and
guards stay byte-exact. Broader typeless/format coverage
and the complete sampling matrix remain open; the product FL is unchanged.

Fifty-six additional owned/reference normal/held controls extend dynamic/static
2D-array sampling to R32/RG32/RGBA32 FLOAT, R16/RGBA16 FLOAT and R8/RGBA8
UNORM. Uploads use each format's physical texel geometry; independent FP32,
FP16 and UNORM oracles check point/linear filtering and default channels,
including borders. Missing border RGB channels are zero and missing alpha is
one. Reference WARP quantizes RGBA8 UNORM border colors to UNORM8, but
preserves FP32 borders for R8 UNORM, FP16 and sRGB. SRVs opt into this narrowly
scoped shared conversion with `FEME_IMAGE_D3D_BORDER_CONVERSION`; Vulkan
leaves it clear. Nonrepresentable FP16 border colors distinguish preservation
from half rounding. Sample tolerance remains 1e-6; dimensions, guards and all
other output/upload bytes remain exact. Artifact ABI 15 invalidates older
helpers; bridge 10 and the existing WARP KMD allocation ABI are unchanged.
Other formats/dimensions/operations and the complete W2 contract remain open.

The existing sampler shader and checked native workload also execute 256
dynamic/static owned/reference normal/held controls for all seven mapped
filterable formats and sRGB in 1D, 1D-array, 2D and 3D views. Scalar shader
coordinates and dimension queries remain distinct from array coordinates.
Volume depth coordinates address exact texel centers in the selected mip;
FP16 upload seeds include physical Z so depth selection cannot pass against
identical slices. Independent FP32/FP16/UNORM/sRGB oracles retain 1e-6 sample
tolerance and exact dimension/guard/upload checks. Live copied views, null
replacement, replay and held ownership reuse the same path. Generated original-
DXIL variants are explicit native dependencies and compiler lowering fixtures.
No runtime helper, descriptor layout, bridge or artifact ABI changes are needed.
Cube-format, remaining operation/filter/address-mode and general W2 coverage
stay open.

Another 128 dynamic/static owned/reference normal/held controls extend mapped
FP32/FP16/UNORM and sRGB sampling to cubes/cube arrays. The existing shader's
six-face orientations, exact texel-center coordinates and non-uniform sampler/
logical-cube selection execute across two four-lane waves. Independent format
oracles derive both opposite physical faces; FP16 decoding separates physical
face identity from within-face X rather than treating the second face as an X
offset. Float sample outputs preserve default channels and sRGB linear alpha.
Live copies, nulls, dimensions, replay, held lifetime and complete guards remain
checked. No runtime/bridge/artifact/KMD ABI changes are needed. Cube seam/edge
filtering and the remaining sampling/general W2 contracts remain open.

Mapped uncompressed R8/RG8/R16/RG16/RGBA8/R32/RG32/RGBA16/RGBA32 texture
families share native byte geometry through their canonical typeless format.
Typed-buffer admission is unchanged. Shader views must remain typed: a typed
resource accepts only its own format, while a typeless resource admits mapped
typed views from its family. sRGB UAV views remain rejected. Pitched copies
preserve bits within the same mapped family, not merely between equal byte sizes.
Sixty-four dynamic/static owned/reference normal/held scalar2D controls sample
seven mapped filterable formats and sRGB on typeless storage. Upload footprints
carry the typed view format, exercising typed-to-typeless copies instead of
only identical-format copies. Selected mips, independent format/filtering
oracles, live descriptor copies, nulls, dimensions, replay, held ownership and
every source/output guard remain checked. DDI fixtures cover all nine typeless
allocation families and reject typeless shader views, typed-resource
reinterpretation and equal-size incompatible families. Bridge10/artifact15
and the WARP KMD allocation ABI are unchanged. One hundred further owned/
reference normal/held 2D-array controls execute typed UAV loads/stores for all
25 mapped formats on typeless storage. UAV descriptions retain the typed view
format; upload/readback footprints exercise family-compatible bit copies.
Saturation, FP32/FP16/UNORM conversion, missing/OOB default channels versus null
zeros, selected mips/layers and all subresource/padding/upload/output guards
reuse the independent existing workload. Broader native typeless sampling
and the remaining BC/depth/stencil/plane/MSAA matrix remain open.

Eight hundred additional owned/reference normal/held controls execute all
25 mapped typed UAV formats on typed and typeless 1D, 1D-array, 2D and 3D
storage. The shader selects its numeric texel type independently of dimension;
signed/float dimensional declarations no longer inherit the UINT fallback.
Extra volume writes use actual format saturation/conversion and physical texel
sizes, preserving guards for narrow formats. The independent oracle includes
missing-channel defaults in extra reads and casts floating extra reads before
unsigned accumulation, preserving exact integer result bits. Selected W origins,
in-resource access beyond WSize, live descriptors, nulls, dimensions, fresh replay,
held lifetime and all upload/readback/subresource guards remain checked.
Original-DXIL numeric/dimensional variants are explicit native dependencies and
compiler fixtures. No runtime or ABI changes are needed. Remaining sampler/
optional-format/plane/MSAA and general W2 contracts stay open.

Three hundred eighty-four further owned/reference dynamic/static normal/held
controls sample the seven mapped filterable formats and sRGB on typeless 1D,
1D-array, 2D-array, 3D, cube and cube-array storage. An explicit 2D-array narrow
selector preserves array semantics while carrying the typeless storage flag.
Existing original-DXIL dimensional shader dependencies, independent physical
depth/face and numeric/transfer-function oracles, selected views, typed family
copies, live descriptors, nulls, dimensions, fresh replay, held lifetime and
complete guards are reused. Together with scalar2D controls, all admitted image
dimensions have mapped typeless sampling proof. No decoder or ABI changes are
needed; other sampling operations/filter/address modes and optional/plane/MSAA
formats remain open.

BC1-BC7 typed/typeless 2D-array allocation and copying reuse shared subresource
layouts and copy walks with 4x4 blocks and eight/sixteen-byte units. Rows and
slices count blocks, not pixels; selected physical tail-mip extents round to
whole blocks while logical resource dimensions remain unchanged. Copy layouts
and complete resource spans validate block pitches. Source/destination offsets
must be block-aligned; partial-block extents require both resource edges.
Base compressed dimensions must be block-aligned; 1D/3D, UAV and multisample
compressed resources are rejected.

One hundred twelve owned/reference normal/held controls cover all fourteen
typed BC formats on typed and typeless storage. They query public copyable
footprints, upload/copy five selected mips in two array layers down to logical
1x1, preserve independent exact block bytes, exercise aligned subregions and
check every readback/upload guard plus held recording teardown. DDI fixtures
check all twenty-one typed/typeless allocation formats, meaningful large mip/
array sizes and misaligned coordinate/extent/pitch rejection. Compressed views,
buffers and sampling remain unsupported in this storage-first slice. The shared
BC decoders and WARP KMD allocation ABI are unchanged.

The private compiler maps all fourteen DXGI BC1-BC7 sampled formats through
the API-neutral `FeMeImage` BC sampling bridge. Vulkan's existing per-format
dispatch now forwards to that shared bridge without changing its decode
behavior. Runtime texel fetches require uncompressed formats: validated
borrowed BC descriptors are decoded on every dispatch into submission-local
uncompressed mip/array storage, retained through execution. Original block
pitches/spans validate before decode; tail blocks copy only logical texels.
Original border-component masks, swizzles, linear sRGB alpha and sampling flags
survive materialization. Decoded BC targets do not acquire RGBA8 UNORM border
quantization merely because their temporary storage uses that format; original
compressed FP32 borders and missing-channel defaults are retained. Allocation
failures report out-of-memory explicitly.

Borrowed original-DXIL controls cover all fourteen formats, point/linear
filtering, loads, clamp/wrap/custom border, BC1 transparency, BC2/BC3 alpha,
BC4/BC5 signed endpoints/default channels, BC6 signed/unsigned maximum finite
HDR, BC7 palettes,
sRGB conversion before filtering, null replacement, complete output/source
guards and concurrent retained pipelines. Short block pitches, undersized
spans, multi-block extents with insufficient pitches and 3D/UAV/buffer bindings
reject before writes. A shared image fixture covers independently tagged blocks
in padded mips/array layers and clips right/bottom tails down to 1x1. No ABI
changes are required.

Native BC1 UNORM/sRGB 2D scalar/array SRVs now admit typed and matching typeless
storage. BC4-BC7 native compressed formats and cube views remain rejected, as do
compressed buffers/UAVs. Sixty-four owned/reference dynamic/static normal/held
controls reuse the original-DXIL sampler workload with selected logical 4x2 tail
mips, independently encoded RGB565 endpoints and point/linear filtering. Stock
WARP confirms original FP32 custom-border precision, opaque-black static borders,
sRGB-before-filtering and linear alpha without relaxed numeric tolerances.
After dispatch, complete source texture subresources are copied back; exact
block bytes, footprint padding, output and upload guards remain unchanged.
Live post-record descriptor copies, null replacement, dimensions, replay and
held recording/CPU-heap teardown are retained. Native BC4-BC7, cube views
and broader compressed sampling remain open.

The same native workload adds 128 controls for BC2/BC3 UNORM/sRGB typed/typeless
2D scalar/array SRVs, checking explicit and interpolated alpha independently.
Measured stock BC3 alpha interpolation rounds to the nearest UNORM integer:
the 255-to-0 ramp produces 73 rather than the Vulkan decoder's truncated 72
at code 6. `BC3AlphaRounding` makes this policy explicit in the shared decoder
and sampling bridge. Windows selects `Nearest`; existing Vulkan callers retain
the `Truncate` default. Borrowed Windows BC3 oracles follow the measured WARP
result without changing numeric tolerances. Shared tests cover all eight
selectors in seven-step and six-value modes while preserving old default tests.
Native BC4-BC7, cube views and broader compressed sampling remain open.

The 192 native BC1-BC3 controls now exercise every color palette code, both BC1
four-color and transparent modes and equal-endpoint transparency. Measured
stock outputs and the authorized WARP reference establish signed-delta
fixed-point interpolation with fraction 85/256 and floor, rather than exact
thirds. `BCColorInterpolation::Fixed8` selects this portable policy and BC1's
strict color0 > color1 mode comparison for Windows dispatch. Existing Vulkan
callers retain exact thirds and their existing equal-endpoint convention.
Shared tests preserve those defaults while distinguishing positive/negative
fixed-point deltas and equal-endpoint alpha. Borrowed Windows and native
UNORM/sRGB oracles preserve strict tolerances and complete block/footprint guards.
Native BC4-BC7 and broader cube/edge/sampling coverage remain open.

The shared `BC45Precision` policy additionally preserves WARP BC4/BC5
normalized16 values. Windows selects `Normalized16` and matching R16/RG16
UNORM/SNORM sampling targets; Vulkan retains `Packed8`. Signed endpoints scale
by 32767/127 and unsigned endpoints by 257, with one truncating rational
division after interpolation rather than pre-quantizing signed endpoints.
Normalized16 compares original signed endpoint bytes before clamping -128.
Independent shared tables and borrowed signed/unsigned seven-step/six-value
oracles cover interpolation, extrema, defaults and unchanged guards.

Native BC4/BC5 UNORM/SNORM typed and matching typeless scalar/array2D SRVs
additionally execute 128 guarded dynamic/static owned/reference normal/held
controls. Independent stock oracles establish normalized16 seven-step/six-value
interpolation, positive/negative signed values, extrema, raw negative128 mode
comparison and missing-channel defaults. They reuse selected logical tail mips,
live descriptor copies, point/linear/custom-border samples, dimensions, nulls,
replay, held recording teardown and complete source/physical/output guards.
All 320 BC1-BC5 controls pass. Compressed UAV/buffer/cube/1D/3D rejection is
retained; native BC6/BC7 and the broader sampling matrix remain open.

Native BC6 unsigned/signed HDR and BC7 UNORM/sRGB typed/typeless scalar/array2D
views add 128 controls to the same guarded sampler workload. Independent block
and half-bit/UNORM first-row oracles cover BC6 unsigned modes2/10/12, signed
modes9/11/13 and BC7 modes0/1/4/6, including subsets, delta/reversed fields,
P-bits, rotation/index selection, alpha and subnormals. All 448 BC1-BC7 controls
retain live copies, point/linear filtering, FP32 borders, defaults, dimensions,
nulls, replay, held recording teardown and complete source/physical/output guards.
BC6 HDR arithmetic permits two FP32 ULPs above the existing 1e-6 absolute floor;
the other float tolerances and exact byte checks remain unchanged. Shared
decoders, Vulkan defaults and bridge/artifact/KMD ABI are unchanged. Compressed
cubes and broader decode-mode/sampling coverage remain open.

Native compressed cube/cube-array views reuse the checked square geometry,
selected mip/face ranges and shared physical-face layer materialization.
All fourteen BC1-BC7 formats execute on typed/matching typeless storage with
the existing independent first-row block/normalized16/half-bit/UNORM oracles.
Another 448 dynamic/static owned/reference normal/held controls exercise all
six face orientations at point/linear texel centers, eight threads/two
four-lane waves, logical cube dimensions, live views/samplers, nulls and replay.
Normal cube/cube-array controls execute 100/292 copies; held controls execute
50/146. Every physical face/mip block, footprint padding and readback/upload/
output guard remains exact. DDI null-description tests reject malformed cube
counts, unaligned/out-of-range faces, invalid mips and unsupported LOD clamps
without modifying output storage. Compressed buffers/UAVs/1D/3D stay rejected;
no decoder, Vulkan behavior or bridge/artifact/KMD ABI change is introduced.
Seams/edges and the broader sampling/resource/binding/synchronization matrix
remain open.

Profile239 adds448 required compressed cube/cube-array seam controls: all14
BC1-BC7 formats, typed/matching typeless storage, dynamic/static samplers and
owned/reference normal/held routes. The existing80-lane seam shader covers all12
edges and eight corners with independent literal face/tap coordinates, point
controls, bilinear within-face interpolation and linear-space face averaging.
BC1-BC5 retain their spatially varying blocks and scalar decode oracles;
BC6 mode11 uses uniform zero-index blocks with literal endpoint/half pairs,
including signed extrema and subnormals, and BC7 mode6 uses literal zero-p-bit
UNORM endpoints. These isolate seam interpolation without calling the owned
decoder or replacing the existing multi-mode first/two-row tests. Eight palette
entries distinguish cube-array elements. Source/physical/output guards, nulls,
live replacements, dimensions, replay and held lifetimes remain required.

The new signed BC6H cube-array controls expose cancellation at a three-face HDR
corner: stock WARP preserves a small residual while the old owned blend rounds
it away. The shared CPU runtime now distributes the ambiguous corner's weight
to the three real taps and accumulates their weighted values in FP64 before
the final FP32 conversion. This applies only to weighted corner filtering;
noncorner, nearest, comparison and MIN/MAX paths are unchanged. It introduces
no shader Float64 capability or ABI/storage change. A focused uncompressed
regression isolates the same cancellation at all eight corners, independently
of BC decoding. Existing tolerances are not relaxed.

Profile240 extends the same seam workload to the other eight existing
uncompressed sampler-fixture formats: R32/RG32 FLOAT, R16/RG16/RGBA16 FLOAT,
R8/RGBA8 UNORM and RGBA8 SRGB. Together with RGBA32 FLOAT,288 required controls
cover cube/cube-array, typed/typeless storage, dynamic/static samplers and
owned/reference normal/held routes. Independent literal edge/corner taps,
scalar decoding, point controls, nulls, dimensions, replacements, source/output
guards and replay remain required. Shared narrow-sampler filterability validation
replaces the duplicate seam-only whitelist; integers and noncube shapes retain
pre-device rejection. This does not admit new production formats.

The initial stock-only R8/RGBA8 UNORM corner differences reach0.000010252;
owned controls pass the existing strict oracle. The
[D3D11.3 filtering arithmetic requirement](https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm#TextureFilteringArithmeticPrecision)
requires fixed-point filtering to retain at least format precision, not FP32
precision. Only stock-reference linear three-face corners in stored UNORM8
channels therefore allow one normalized8-bit codepoint. Owned results retain
the existing1e-6/two-ULP checks. Reference point/edge samples, missing channels,
nulls, floating/SRGB and all BC checks remain unchanged. No production decoder
or filtering change is made. The sampled-only RG8/R16/RG16 UNORM families are
not yet standalone fixtures, and broader W2 matrices remain open.

Profile241 supplies those three missing sampler-fixture families without
changing production admission. Separate sampled-only metadata keeps RG8,
R16 and RG16 UNORM out of typed UAV/buffer fixtures. The common texture fixture
reuses existing component metadata and independently decodes stored integers
against255 or65535. Matching typeless families, missing-channel defaults,
upload/output guards, nulls, dimensions, live replacements and replay are
preserved. Owned numerics remain strict; the stock-only three-face corner
codepoint bound scales to the actual component width.

Each format adds224 required controls:112 normal controls over seven shapes,
80 mirrored controls over five noncube shapes and32 cube/cube-array seam
controls, with dynamic/static samplers, typed/typeless storage and
owned/reference normal/held routes. All twelve admitted typed uncompressed
filtering formats and fourteen typed BC formats now have standalone sampler
fixtures. This is format-family coverage, not the complete filter/address/
comparison/plane or binding matrix. Twelve pre-device CLI checks confirm the
new names cannot enable UAV or unrelated Load fixtures; existing native
sampled-only UAV restrictions and all production capabilities remain unchanged.

Profile242 adds explicit mip LOD coverage for RGBA32 FLOAT2D/2D-array views
with both physical mips exposed. Four paired filter patterns exercise all eight
basic min/mag/mip combinations. Twelve lanes use source LODs
`[-1,-0.25,0,0.5,0.75,2]`, sampler bias+0.25, and either full0..1 or
fractional0.25..0.75 sampler clamps, avoiding nearest-mip half ties.
[D3D11.3 section22.4.18](https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm#inst_SAMPLE_L)
explicitly honors sampler bias for `sample_l`; section7.18.11 applies bias
before sampler clamps and chooses minification/magnification afterward.
Independent stock execution confirms this ordering, rather than assuming
explicit LOD ignores bias.

The scalar oracle uses literal centered spatial values18.5/24 for mip0 and
106.5/112 for mip1 (linear/point), plus independent resource/layer/component
offsets and fractional mip blending. Another256 required controls span
typed/typeless storage, static/dynamic samplers, both clamp ranges and
owned/reference normal/held routes. Logical dimensions/mip counts, live view/
sampler replacement, nulls, complete physical mip/layer storage and padding,
upload/output guards, fresh replay and held teardown remain exact. Owned
copy provenance includes these physical readbacks; eight CLI negatives retain
pre-device rejection of unsupported fixture formats/dimensions. No runtime,
tolerance, capability or ABI changes are made. Other dimension/format/operation
combinations and remaining W2 acceptance obligations are not inferred.

Native BC1-BC7 scalar/array2D Load controls additionally reuse the compressed
source fixtures and independent first-row float oracles on typed/typeless
storage. Component mappings select blue/red or forced one/zero. Negative/upper
x, upper y/layer and mip OOB loads preserve the original format's missing-alpha
default for BC4/BC5/BC6, without applying the SRV's alpha-zero mapping to the
OOB fallback. Null and masked results stay zero. Windows opts compressed SRVs
into the existing OOB-format-default flag, and the runtime uses the retained
original component mask for decoded BC6 RGBA storage. Vulkan does not set that
opt-in and retains zero OOB results. Existing typed-UAV behavior and all ABIs
are unchanged. Another 224 owned/reference normal/held controls preserve live
views, selected logical tails, fresh replay and exact complete source/physical/
readback/upload/output guards. Broader W2 acceptance stays open.

Windows RG16 FLOAT buffer and texture views now reuse the existing shared
two-channel FP16 pack/unpack implementation. The native geometry and compiler
typed-buffer mapper retain its four-byte element size, and typeless texture
views admit it only within the R16G16 family. DDI controls separately reject
equal-size R32-family views and typed-resource reinterpretation while admitting
bit-preserving copies between matching-family formats.

The existing original-DXIL float2/half fixture machinery adds 164 controls:
12 typed/mapped buffer SRV/UAV, 40 typed/typeless dimensional texture UAV and
112 dynamic/static typed/typeless dimensional sampler controls. Independent
half-bit and default/border oracles retain exact physical bytes, complete
subresource/footprint/upload/output guards, selected views, live descriptor
copies, null replacement, fresh replay and held recording lifetime. The current
mapped typed set contains 26 formats; eight uncompressed formats and sRGB have
bounded filterable controls. No shared conversion, Vulkan behavior or
bridge/artifact/KMD ABI change is needed. Broader W2 acceptance stays open.

Windows uncompressed SRVs now also opt into original-format OOB defaults.
Scalar/dual-channel FP32, FP16 and UNORM Load controls independently confirm
missing alpha on active OOB loads, even when the SRV maps alpha to zero.
Null and masked results remain zero; Vulkan does not set the flag and retains
its existing behavior. No runtime implementation or ABI change is needed.

The existing original-DXIL float Load fixture adds 144 owned/reference
normal/held controls for the eight mapped FP32/FP16/UNORM formats and RGBA8
sRGB, on typed/typeless scalar/array2D storage. Independent FP32/half-bit/
UNORM/sRGB oracles use the mapped source channel, not the output channel.
Blue/red selection, forced one/zero, present/missing channels, selected live
mips/layers, dimensions, negative/upper x, upper y/layer and mip OOB accesses,
descriptor copies, nulls, fresh replay and complete source/physical/output
guards remain covered. BC and uncompressed controls share registration,
selector parsing and fixture/oracle logic. Broader W2 acceptance stays open.

The same Load fixtures now include signed int4 variants and explicit UINT/SINT
coordinate/layer/mip bounds. Another 288 owned/reference normal/held controls
cover all eighteen mapped scalar/RG/RGBA 8/16/32-bit integer formats on
typed/typeless scalar/array2D storage. The probe independently extracts stored
low bits and sign-extends signed narrow channels, with negative 16/32-bit
source values and mixed signed-byte patterns. Blue/red selection, forced
one/zero, missing/OOB alpha, nulls, selected live views and dimensions retain
exact source/subresource/footprint/upload/output guards through fresh replay
and held lifetime. Integer selectors reject non-integer names. Uncompressed
2D SRV loads now cover all 26 mapped formats plus sRGB; other dimensions/
optional formats and broader W2 acceptance remain open. No production runtime,
ABI or Vulkan advertisement change is needed.

Mapped uncompressed SRV loads additionally reuse the same fixtures and
independent numeric/mapping/default oracles for 1D/array and 3D views.
Another 648 typed/typeless owned/reference normal/held controls cover all
26 mapped formats and RGBA8 sRGB. Scalar 1D bounds include negative/upper x
and positive/negative invalid mips; array 1D checks upper layers; 3D checks
full selected-mip depth with zero SRV origin. Live dimensions, selected views,
descriptor copies, nulls, fresh replay and complete source/physical/output
guards remain exact. Compressed loads retain 2D-only admission, and cube Load
remains rejected. No production runtime or ABI change is needed; optional
formats, planes/MSAA, sampling and broader W2 acceptance remain open.

Owned initial resource states and native transition before/after masks now
reuse one checked state validator. It admits common, combined read-only,
copy and eligible UAV states, rejects unknown bits and combined write states,
and explicitly gates unsupported graphics/depth/resolve/video/ray/shading-rate
states. Transition validation also retains checked live resource ownership
and selected physical subresources for both normal and split descriptions.
This tightens previously ignored state metadata without changing CPU ordering,
Vulkan behavior or KMD/compiler ABIs.

Complete barrier descriptions now survive native recording/submission copies.
Execution revalidates owned transition subresources/masks and ranged metadata.
A per-resource SRW lock protects lazily allocated pending entries for each
physical mip/array subresource (one layer per volume mip). Split ends must
match both states of every selected pending entry; whole-resource failures
leave all entries unchanged. Duplicate begins and conflicting ordinary
transitions report explicit errors. Pending entries survive submission
boundaries, while separate logical resources retain independent metadata.
The existing full CPU fence remains valid stronger ordering for either half.
Private UMD resource sizes are negotiated through the existing size callback;
the existing 96-byte WARP KMD allocation ABI remains unchanged.

Owned/reference original-DXIL same-list and cross-submission SRV controls retain
live descriptors, nulls, complete guards, replay and held recording lifetime.
Replaying a captured end-only list requires a fresh matching begin; the
cross-submission probe records a new begin preamble rather than weakening
pair validation. These semantics follow the public
[split-barrier contract](https://learn.microsoft.com/en-us/windows/win32/direct3d12/using-resource-barriers-to-synchronize-resource-states-in-direct3d-12#split-barriers).
Recorded data commands now opt into pending-split checks before copying,
atomically publishing primary elements, reading predicates/indirect buffers,
resolving queries or writing immediate values. Checks reuse the owned physical
subresource layout calculation and reject only overlapping nonempty spans;
independent mip/layers and metadata/empty-span queries remain available.
Indirect argument maximum bounds remain metadata-validated, but the data
check follows the actual count, so unexecuted records are not read.
GPUVA metadata preserves the largest eligible logical extent. Since an
address carries no resource identity, the complete requested data span must
fit an eligible live logical alias that permits access; implicit backing
allocations cannot satisfy it. Resource-handle checks stay alias-specific.

The shared CPU buffer descriptor now borrows an optional access guard. Its
validator runs only after kind/bounds/active-lane/UAV checks, including checked
counter storage; metadata-only dimensions do not invoke it. Native dispatch
retains exact resource/GPUVA/counter spans and a borrowed WarpBufferAccess
through execution. Inline constants remain private storage. Validation errors
are explicitly recorded; the bridge returns the first failure after the group
and stops subsequent groups, rather than accepting a zero-result dispatch.
Existing DXBC/DXIL controls cover 30-thread partial waves, inactive CBVs, empty
dispatches and owned pending-buffer rejection/END restoration with full guards.
Bridge11 extends the dispatch POD and rejects older/truncated layouts.
Artifact16 changes buffer descriptor stride, so older artifacts require
recompilation. The existing WARP KMD ABI and default Vulkan behavior remain
unchanged.

Image descriptors borrow the same optional resource guard. Actual texel
loads/stores/samples/atomics validate original-resource spans after bounds and
active-lane checks; metadata, null/OOB and border-only operations do not consume
data. The native callback preserves independent physical mip/layer access.
Guarded BC bindings allocate decoded storage without reading compressed bytes.
An executed texel validates its original block before synchronized lazy decoding;
per-dispatch block caching prevents uninitialized reads and concurrent writes to
already visible decoded blocks. Inactive bindings, empty dispatches and metadata
queries cannot trigger BC source reads. Unguarded borrowed bindings retain the
eager decode path and default Vulkan behavior remains unchanged.

Protected inaccessible-source controls cover denied/empty/dormant bindings and
all fourteen BC formats. Owned five-thread selected-mip controls validate two
active texels, dormant dimensions, independent pending mips, denied selected mips,
matching-END restoration and complete source/output padding. Bridge12 extends
the private image-validator POD; artifact17 changes image descriptor stride and
requires rebuilding older hosts/artifacts. WARP KMD remains unchanged. Ordinary
complete resource/queue/removal acceptance remains open.

One `WarpExecutionBatch` now spans the entire submitted `ExecuteCommandLists`
operation, not each recorded list. Actual data-access callbacks carry the
required CBV/non-pixel SRV/UAV/counter/copy/predicate/query/indirect/immediate
state. Metadata-only preparation, inactive/OOB accesses and empty spans do not
promote resources. Per-logical-resource/subresource history starts from the
retained creation state and is synchronized by the transition lock. Normal
barriers validate every selected before-state before changing any entry;
matching split ends publish their after-state.
Committed, placed, and imported resources allocate their already-charged
split and execution history before publication. First access and first
split use that storage without allocating on the execution path.

COMMON promotes only to supported eligible states. Implicit read states may
combine, but reads/writes do not silently interchange. Ordinary textures cannot
implicitly promote to UAV writes. Explicit barriers on a COMMON resource may
use a promotable before-state, preserving traditional buffer state management.
Batch completion decays only touched subresources: buffers, simultaneous-access
textures, copy-queue accesses and implicitly promoted read-only states. Explicit
ordinary texture states persist, pending splits do not decay, and empty batches
cannot decay unrelated resources. The batch serial is checked for exhaustion;
lazy history allocation failures propagate explicitly. Registry-based cleanup
does not retain potentially destroyed resource pointers.

Like stock WARP, the shipping driver does not fail execution on a legacy
state mismatch. By default, mismatched before-states, unmatched split ENDs and
accesses that conflict with history or a pending split execute normally. They
leave the recorded history unchanged, and the debug layer/GBV still reports
them. Barrier flag and resource-kind checks are always enforced. Strict
validation, which fails the batch atomically, is opt-in. Enable it with
`FEME_WARP_VALIDATE_RESOURCE_STATES=1` or with the test hook
`setWarpResourceStateValidationForTest`. The owned heap and compiler fixtures
below run in strict mode.

Two related HLK-driven rules also follow stock WARP:

- **UAV float clears of integer formats.** `ClearUnorderedAccessViewFloat`
  converts each value as stock WARP does (ResourceClear.cpp): it truncates
  toward zero, maps NaN to 0 and saturates to the channel's bit width.
  Raw and structured buffer views are cleared as `R32_UINT`.
- **Dangling table CBVs.** If a table CBV's GPU address no longer resolves,
  for example because the resource was released before execute, dispatch
  setup does not fail. The fault is stored in the per-binding descriptor
  error state and reported only if the shader accesses that binding.

Each device also keeps a 32-entry LRU cache of compiled shaders, keyed by
their exact bytecode and hull phase. Recreating an identical shader, which
HLK GBV tests do for every case, reuses the cached compile. Cached compiles
hold a reference until they are evicted or the device is destroyed; an
out-of-memory compile flushes the cache and retries. Set
`FEME_WARP_SHADER_CACHE=0` to disable it. Owned compiler-storage fixtures
disable it with `setWarpShaderCacheForTest`, and the DDI fixture tests it
directly.

Existing real owned heap/compiler fixtures cover combined reads, incompatible
accesses, exact before-state history, whole-span/whole-resource atomic failure,
buffer/texture/simultaneous/copy decay, independent mips, pending split retention,
empty batches and serial exhaustion. Owned selected-mip shader guards now run
inside that batch scope. Rules follow the public
[resource-barrier promotion/decay contract](https://learn.microsoft.com/en-us/windows/win32/direct3d12/using-resource-barriers-to-synchronize-resource-states-in-direct3d-12);
stock-runtime native controls retain their existing independent oracles.
Private bridge12/artifact17 and the existing WARP KMD ABI remain unchanged.

Profile v196 adds 64 public owned/reference texture-state controls using the
existing guarded mipmapped volume/array copy fixture. Copy-queue uploads hand
off by a GPU fence to direct, compute or copy consumers. Separate
ExecuteCommandLists calls exercise ordinary explicit COPY_SOURCE persistence
and simultaneous-access implicit write/read promotion and decay. Normal replay
changes every upload byte, requiring promoted source reads to decay before
the next copy-queue upload; independent byte oracles preserve all readback
padding. Direct/compute split controls begin transitions per subresource and
end each only immediately before its read, leaving independent mips/layers
pending across submissions. Held controls release all three lists and
allocators while the producer gate blocks both queues. All 190 new/existing
footprint and texture-copy controls pass together. Shader/UAV/alias/plane state
histories and complete W2 acceptance remain separate gates; no runtime, ABI,
feature advertisement or KMD changes accompany this fixture extension.

Profile v197 extends the existing NV12/P010/P016 plane fixture with 96
owned/reference controls. Copy uploads hand off to direct/compute queues;
ordinary per-plane/layer COPY_SOURCE states or independently pending splits
survive separate consumer submissions. Split ends interleave reversed-order
plane readbacks, followed by normalized/integer shader views and typed nulls.
Normal execution replays all three lists with freshly tagged texels and exact
byte/numeric/padding oracles, including unchanged upload storage. Held execution
releases all three lists and allocators while the producer gate blocks both
queues. Placed arrays retain bounded first-use residency, and stock array
shader controls retain their documented luma-only restriction. All 115
new/existing planar controls pass together; full regressions pass 4,474 main
and 6,995 public cases, including all 6,974 required inventory gates.
Foreign shared-plane contracts,
other shader/UAV/alias histories, pressure/priority evidence and complete W2
acceptance remain open; runtime and ABI behavior are unchanged.

Profile v198 adds 128 original-DXIL/SM5.1-DXBC owned/reference buffer-history
controls. Four dependent shader phases cross two identical overlapping placed
buffers through a GPU-fenced direct/compute queue handoff. Every queue pair
uses resource-specific/global UAV barriers and named/global alias barriers.
Late-copied descriptors select nonzero raw UAV origins; an independent scalar
recurrence checks partial workgroups, all phase results, final data and full
allocation guards. Normal controls replay both lists three times with fresh
source tags; held controls release both lists and allocators before opening
the producer gate, additionally releasing owned pipeline/root definitions.
All 128 controls pass; full regressions pass 4,474 main and 7,123 public cases,
including all 7,102 required inventory gates. This is bounded buffer UAV/alias
evidence, not image aliasing, general shader publication or complete W2 state
acceptance. No production runtime, compiler, bridge or KMD changes accompany
this fixture.

Profile v199 adds 64 original-DXIL mixed-record counter controls for direct
and compute queues. Single/indexed/null/explicit counter-index bounds cases
use 16/32-byte records with owned/reference replay and held lifetimes. Both
original DXIL and the existing legacy path use one canonical embedded HLSL
source and the existing independent exact-field, padding, unique-tag, parity,
counter snapshot/ticket, full-guard and unchanged-upload oracles. All 98
new/existing record controls pass together. Stock indexed selection remains
explicitly branched; known stock non-uniform and maximum-stride failures are
not relabeled as parity. This closes the missing original-DXIL/public-direct
evidence for these bounded workloads, not complete counter or W2 acceptance.
Full regressions pass 4,474 main and 7,187 public compiler cases, including
all 7,166 required gates and every previously passing v198 control.

Profile v200 reuses the four-phase UAV fixture for 64 original-DXIL/SM5.1-
DXBC owned/reference image histories. A placed R32_UINT 2D array has two
mips and two layers; copied UAV descriptors select mip1/layer1. Every
direct/compute producer-consumer queue pair uses resource/global UAV barriers
and an explicit GPU signal/wait, with texture UAV-to-COMMON and COMMON-to-UAV
transitions rather than assuming buffer-style decay. The independent scalar
recurrence checks all four output phases and ten selected texels across two
workgroups with a partial tail, every other subresource/texel, transfer padding,
output guards and unchanged uploads. Three-submit replay uses fresh tagged seeds.
Held controls release both lists/allocators before unblocking the producer,
also releasing owned root/pipeline definitions. All 192 new image and
existing buffer UAV/alias controls pass together. The image controls use one
resource, not two aliases; image aliasing and complete W2 state acceptance
remain open. Production runtime/compiler, bridge22/artifact20 and KMD behavior
are unchanged.

Full regressions pass 4,474 main and 7,251 public compiler cases, including
all 7,230 required gates and every previously passing v199 control.

Profile v201 adds 128 original-DXIL/SM5.1-DXBC owned/reference controls for
identical placed R32_UINT arrays at the same offset in a shared non-RT/DS heap.
Resource descriptions, creation methods and null optimized clear values
match; all corresponding subresources are COMMON at each inheritance switch.
This follows the documented advanced aliasing model, not the simple
active/inactive model, which does not permit data inheritance. Each list
switches aliases between dependent shader phases, exercising named or
null global alias barriers within one ExecuteCommandLists batch. The existing
direct/compute queue-pair, UAV barrier, late-copy, fresh replay, held-lifetime,
scalar recurrence and full-guard oracles are preserved. All 320 new and
existing UAV histories pass together. This does not establish foreign
shared-resource interoperability or complete image/state acceptance.
Production runtime/compiler, bridge22/artifact20 and KMD behavior are unchanged.
See [data inheritance](https://learn.microsoft.com/en-us/windows/win32/direct3d12/memory-aliasing-and-data-inheritance)
and [CreatePlacedResource's advanced model](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12device-createplacedresource).
Full regressions pass 4,474 main and 7,379 public compiler cases, including
all 7,358 required gates and every previously passing v200 control.

Bridge13 appends optional borrowed execution-status polling before and after
each workgroup. Native dispatch polls the retained device removal status there
and before actual buffer/image/counter accesses inside a group. A failed poll
returns an explicit error and stops subsequent groups; positive HRESULTs become
E_UNEXPECTED, and an already recorded resource-access failure retains precedence.
Zero-group dispatches do not poll. Existing DXBC/DXIL partial-wave fixtures check
pre-group and post-first-group cancellation, complete unchanged/later-group
padding, error precedence and successful six-group polling. Older/truncated
dispatch PODs and context-only callbacks are rejected. Artifact17, WARP KMD and
default Vulkan behavior remain unchanged. This is cooperative cancellation at
workgroup/data-access boundaries, not preemption inside a resource-free or
nonterminating group. Bridge14 extends this as described below; other removal
sources and full removal acceptance remain open.

Bridge14/artifact18 adds opt-in cooperative compute execution. The module flag
`feme.cpu.cooperative_execution = 1` appends a borrowed guard to compute wave
bodies, then inserts validation at natural loop headers after barrier-region
outlining. Wrappers also poll before and after each wave/region call. A failed
poll records the first persistent error and returns from the entire group before
later waves/regions or their spill reads; completed writes are not rolled back.
Guarded functions discard memory/callback/termination assumptions incompatible
with the introduced callbacks. A guard consumes one reserved dispatch pointer,
preserving the argument byte size and other fields' physical offsets.

Owned WARP dispatches set `FeMeWarpDispatchCooperativeExecution`, plus the
opt-ins `FeMeWarpDispatchConcurrentGroups` and
`FeMeWarpDispatchBindingScopedBufferValidation` described under
[Command execution workers](#command-execution-workers). Borrowed bridge
callers default to serial, per-access, group-only polling and must supply a
status callback when enabling cooperative execution. Unknown flags and
older/truncated PODs are rejected. Native
guards observe an already retained resource failure before consulting execution
status, normalize positive results to E_UNEXPECTED and preserve the first error.
Zero groups do not poll. The guard/context must outlive synchronous invocation,
both callbacks must be valid and non-unwinding, and RecordFailure must make later
polls fail. CompiledStage validates guard support/callbacks; the caller observes
execution failure through RecordFailure rather than its invocation-ABI Error.

CPU fixtures cancel a genuinely nonterminating resource-free loop and a supported
uniform barrier loop across partial waves. Original-DXIL/DXBC fixtures cover long
pure loops, a denied access followed by a pure loop, positive status, zero work,
partial barrier-wave output and complete guards. Opt-in compute entry functions
also preserve pure unconditional self-loops through Linearize: both validation
and mutation stop at the same self-loop boundary, leaving EntryWrapper to supply
the cooperative exit. Default, noncompute/helper and side-effectful self-loop
admission is not broadened. Phase and CompiledStage tests cover the literal
self-loop; an original-DXC validated loop with an observable recurrence and
runtime GroupID break condition is genuinely nonterminating for the invoked
group and cancels through the bridge.
General no-exit cycles and rotated/nonuniform barrier shapes remain compiler
gaps; blocking runtime
calls and arbitrary native preemption are not provided. Default CPU/Vulkan
modules do not enable instrumentation. The existing WARP KMD ABI, Vulkan
advertisements and product FL null remain unchanged; W2 remains open.

Supported context/fence and heap allocation/lock/unlock/deallocation/residency
callbacks now retain returned removal HRESULTs through the same device-wide
helper as queue failures. Returning an HRESULT does not require a SetError
notification to wake other queues, and a device may retain removal before its
first queue exists. Ordinary failures do not remove the device. Wake failures
are reported separately without overwriting the first removal cause. Existing
owned callback fixtures cover all four removal causes and shared-event waiters;
the real queue-worker fixture covers returned context-creation removal while
another queue is held on readiness, bounded teardown and post-removal rejection.
Asynchronous error notification is checked after worker join rather than raced
against its first-failure claim. Bridge13/artifact17, WARP KMD and Vulkan remain
unchanged; broader removal/residency/shared/reserved/DRED acceptance stays open.

Valid resource-creation/placement and make-resident/evict entries now reject
an already removed device before private-output construction, logical-alias
publication or KMD callbacks. They return the first retained cause even when a
later callback would return another error or success. CPU-only pageable metadata
does not publish a successful residency fence after removal. Owned destruction
and cleanup retry remain available. Existing owned fixtures verify all four
causes, callback counts, private-output sentinels, alias counts, paging outputs,
unchanged backing bytes and balanced release. These are entry checks, not
serialization or preemption of operations already in flight.

Compute pipeline validation reads the root-owned blob through the existing
RootBindingPlan reader and matcher before acquiring a compiled pipeline.
It checks complete ALL-visible declaration ranges, register spaces/classes,
raw/structured-only root SRV/UAVs, static sampler reduction modes and required
native heap flags. Invalid signatures return E_INVALIDARG with explicit
diagnostics; native size queries report the runtime error, and failed pipeline
creation does not modify private output storage. Root input mutations after
creation cannot change the snapshot. The complete visibility/volatility/
validation matrix remains open; current finite/unbounded table execution
additionally includes the cube controls below.

Profile v194 extends the all-class root-promise fixture to finite/unbounded
TextureCube and TextureCubeArray SRVs. Non-uniform indices reach resource slot
299 and sampler slot 2047. Views select different physical mips and, for cube
arrays, different cube origins. Opposite face-axis samples cover all six faces;
nonconstant 2x2 texels distinguish point from linear filtering, making resource
and sampler heap rebinding independently observable. Separate packed dimension
outputs validate each lane's view width, height, mip count and logical cube
count. Null views, full source/output guards, fresh replay and held execution
reuse existing ownership rules. Static read-only data is initialized before
recording, static-while-set data changes only between completed replays, and
writable UAV data stays volatile. Sampled upload footprints remain disjoint
from the companion writable image.

Stock ARM64 WARP reuses the first active lane's cube mip dimensions in divergent
GetDimensions queries. The original owned cube fixtures remain explicit manual
reference diagnostics. Positive stock fixtures define BRANCH_CUBE_DIMENSIONS
and branch-select constant resource slots for those queries only; sampling
still uses non-uniform resource and sampler indices. All scalar sample and
dimension oracles are unchanged. This is not a runtime retry, a new policy
exception or stock non-uniform dimension-query parity. Unbounded owned
wrong-class and held-sibling removal controls retain their existing contract.
Cube seams, broader filter/address behavior and complete W2 acceptance remain
open.

Profile v195 extends the same finite/unbounded promises to scalar Texture1D and
Texture3D SRVs. Both owned and stock routes retain the same non-uniform resource/
sampler expression. Views select two physical mips with distinct tagged float
data. Center samples distinguish point from linear filtering across two line
texels or eight volume texels, making resource and sampler rebinding separately
observable. Per-mip footprints preserve nonzero dimensions and volume depth;
sampled uploads remain disjoint from companion UAV initialization. Nulls, full
upload/output guards, fresh replay, legal static/static-while-set input data,
volatile writable data and held lifetime retain existing oracles. These controls
do not add dimension queries or establish complete filter/address/format or W2
acceptance.

Structured counter views additionally execute mixed 16-byte records containing
uint, uint2 and float fields. Append/consume pipelines share selected structured
storage and a separate 4096-byte-aligned counter; explicit buffer transitions and
UAV ordering separate the two dispatches. Independent unordered-record oracles
check every field's bits in both append storage and raw consumed output,
including unsigned high bits and exact FP32 values. Guard records before and
after the selected view, all raw-output/counter padding, final zero count and
unchanged uploads are checked through replay and held code lifetime. Descriptor
heaps and resources stay alive through completion; owned early root/PSO/list/
allocator release is retained-code hardening. Other payload sizes/types and the
complete atomic/counter matrix remain open.

The same counter controls also execute 32-byte records with uint4 array padding
on owned/reference and the maximum 2048-byte structured stride on owned.
Every padding word has an independent tagged high-bit oracle, alongside exact
uint/uint2/float fields and unordered uniqueness. Dynamic selected-view offsets
and payload/readback/upload sizes preserve complete guards; counter comparison
remains confined to its separate 8192-byte allocation. Every replay reseeds
readback bytes. The legacy compiler requires static unrolling for aggregate
array field writes.

The isolated stock ARM64 2048-byte control crashes at runtime in JIT code.
Debugger evidence shows a low-address store after an address calculation uses
xzr rather than sp for a large stack offset. Scalar and uint4 array-padding
forms both reproduce it. The CLI reproducer is retained, but this is not a
positive reference gate or maximum-stride parity claim. No system/vendor driver
was modified. Other payload shapes and the full atomic/counter matrix stay open.

Additional SM5.1 controls select two 16/32-byte record views non-uniformly on
FeMe. Disjoint nonzero views share a payload allocation but use independent
4096-byte-aligned counters. Intermediate append snapshots must equal eight
each; consume returns both counts to zero. Scalar oracles validate each view's
lane parity, unordered complete tag sets, exact fields/padding, all unused
allocation bytes and unchanged uploads. Two GPU descriptor heaps start null
and receive CPU copies after recording; consume rebinds the second heap.
Its descriptor order is reversed and the shader index compensates, so stale
heap binding cannot satisfy the lane-parity oracle.
Replay and held code/recording lifetime reuse the existing fixture.

The matching stock non-uniform expression updates counter 0 sixteen times and
counter 1 zero times. The explicit `--reference-nonuniform-indexed-record-counters`
reproducer (optional `32`, also `--reference-ordered-...`) retains that failure.
Positive stock controls use branch-selected counter operations and the same
scalar oracles, as the existing unbounded counter controls do. This is not
stock non-uniform parity or complete counter acceptance.

Sixteen additional controls extend the same 16/32-byte fixture with null and
bounded views (`--[reference-][ordered-]indexed-record-counters {16|32}
{null|bounds}`). Null replaces one entire UAV, not a non-null data UAV lacking
its required counter. Its lanes append no data and consume all-zero records;
the live view retains all eight even-tagged records. Intermediate counts are
eight/zero and final counts are zero/zero.

Bounds uses explicit RWStructuredBuffer IncrementCounter/DecrementCounter and
the returned structured indices rather than assuming a physical layout for
opaque Append/Consume overflow. Each two-element view starts at UINT_MAX,
reaches seven after eight increments, and returns to UINT_MAX after eight
decrements. Disjoint output metadata captures every per-lane counter ticket;
each phase/view must contain UINT_MAX and zero through six exactly once.
Exactly two records per view survive, and each stored tag must own its captured
increment ticket. Every consumed record must match the captured decrement
index's stored record, or be entirely zero when that index is out of view.
Unordered input/output tag sets, parity and exact field/padding bits must also
agree. All out-of-view stores preserve allocation guards.
Both workloads retain late descriptor copies, observably reversed GPU heaps,
upload/counter guards, replay and held lifetime. Owned uses non-uniform
selection; stock uses branches, without a non-uniform parity claim.
The [counter instruction contract](https://learn.microsoft.com/en-us/windows/win32/direct3dhlsl/imm-atomic-alloc--sm5---asm-)
defines unclamped wraparound; [structured loads](https://learn.microsoft.com/en-us/windows/win32/direct3dhlsl/ld-structured--sm5---asm-)
define zero for out-of-range element indices. No out-of-record byte offsets
or undefined opaque append storage assumptions enter these oracles.

Native timestamp query heaps own checked slot storage separately from runtime
private memory. Recording and submission snapshots each retain it; releasing
a heap does not invalidate queued owned query commands. EndQuery samples QPC
at execution, and resolve validates every selected slot before writing aligned,
live destination-buffer ranges. CPU metadata residency checks both live handle
and object type without creating a KMD allocation. The existing immutable
object audit counts query-heap definitions; retained timestamp storage contains
no device pointer.

Direct/compute/copy public queue frequency and calibration agree with QPC through
the unchanged WARP KMD, without an additional downlevel table. Owned timestamp
and resolve commands bypass predication, as required by the
[public contract](https://learn.microsoft.com/en-us/windows/win32/direct3d12/predication).
System WARP instead suppresses query resolves under false predication. Its
controls therefore disable predication before resolve; they still execute
EndQuery under false predication, check clock bounds, partial ranges, replay,
guards and unchanged source bytes. Reference held controls retain query heaps
through completion, while owned controls additionally stress early heap release.
This stronger owned lifetime test is not an application-lifetime guarantee.
COPY_QUEUE_TIMESTAMP heaps additionally pass owned/reference partial same-queue
resolves, clock bounds, guards, replay and held lifetime. The copy timestamp
capability is admitted only in the compiler-backed shim's eligible options
structures. Copy controls omit public predication unsupported by this runtime;
their second copy therefore executes and has an independent exact-byte oracle.
Native DDI controls reject timestamp heap/issuing-queue mismatches.
Pipeline-statistics heaps reuse the retained query storage and CPU-metadata
ownership checks. Direct-list begin/end commands capture the serial queue's
logical compute invocation counter; successful direct/indirect dispatches
increment it by group count times the pipeline's unrounded logical group size.
Suppressed and zero work contribute no invocations. Each recorded dispatch
snapshots the retained pipeline's group size, independent of shader/PSO private
memory lifetime. All non-compute counters are zero for this compute-only path.
Recording rejects duplicate begins, unmatched ends and closing with open
intervals, matching the stock runtime's same-list begin/end contract. Completed
slots can resolve in a later compatible list. Every selected slot must be
initialized before any full-structure result is written.

Owned/reference controls independently count actual shader invocations with
atomic increments: both execute exactly 420. Owned query intervals report
420/0/240; system WARP instead reports 690/120/390, counting suppressed
dispatches. Reference expectations explicitly preserve this measured
discrepancy, while owned statistics follow the
[compute invocation contract](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ns-d3d12-d3d12_query_data_pipeline_statistics).
The controls cover overlapping intervals, 30-thread groups with partial waves,
count-buffer indirect work, zero dispatches, unpredicated query commands,
list-boundary predicate reset, full result bytes, partial resolves, guards,
unchanged arguments, replay and held lifetime. Owned heap/list/allocator/root/PSO
release remains hardening rather than a public lifetime guarantee. W3 slice 8
adds the graphics counters; see the roadmap's "W3 graphics queries and
predication".

Completed pipeline-statistics slots additionally resolve on a distinct direct
queue after an explicit producer signal/consumer wait. The producer gate holds
both completion fences at zero and leaves every consumer output byte untouched.
All replay iterations reseed output guards so stale prior results cannot pass.
Exact full query structures and the independent atomic counter retain the
documented reference discrepancy. Owned held controls release both lists and
allocators, heap, root, PSO and signature after submission; resources remain
alive. No CPU wait substitutes for the queue handoff. Compute resolving lists
support only timestamp heaps in the reference runtime, so statistics remain
direct-to-direct rather than inventing an incompatible compute/copy path.

Occlusion heaps reuse this retained storage for occlusion and binary-occlusion
intervals on direct lists. Recorded intervals and initialized slots retain their
query type; begin/end mismatches and incompatible resolved slot types fail
explicitly. The admitted headless stream has no raster commands, so its sample
counter remains zero even when compute invocations occur. Binary results convert
the interval's sample count to zero or one. W3 slice 8 accumulates nonzero
sample counts from graphics draws, never from compute invocation counts.
Sixteen owned/reference normal/held same-queue and direct-queue handoff controls
cover nested intervals, predicated/direct/indirect compute, exact UINT64 payloads
and every guard byte, the independent 420-invocation atomic oracle, replay and
retained query/code definitions. Reference resolves use the existing documented
predication workaround. Stream-output and other query coverage remains open.

Ordinary timestamp heaps additionally pass direct-to-compute and
compute-to-direct queue handoffs. The consumer waits on the producer's explicit
fence before resolving; its completion fence covers both queues. Both queues'
frequency/calibration match QPC. Controls bound newly sampled values by CPU
execution timestamps and verify partial ranges, every guard byte, unchanged
uploads, three-submit replay and gated producer work. The producer gate prevents
both its initial source copy and the consumer's results from executing early.
Both recording/submission snapshots retain shared query slots; owned held
controls release the heap and both lists/allocators before gate release.
Reference controls retain the heap and leave resolve predication disabled.
Copy-only heaps are not resolved on incompatible direct/compute queues.
Distinct same-type queue controls additionally cover direct/direct,
compute/compute and copy/copy handoffs. Direct/compute pairs use ordinary
timestamp heaps; copy/copy uses COPY_QUEUE_TIMESTAMP and omits predication on
both lists. Producer/consumer clock calibration, explicit fences, fresh CPU
execution bounds, partial results, guards, unchanged source bytes, replay and
gated query lifetime use the same existing oracles. All five admitted queue
pairings are tested without extending incompatible heap masks.
Other query classes, broader cross-queue contracts and
the complete synchronization/removal contract remain open.

SetPredication is an explicit recorded command: execution reads the live
aligned 64-bit buffer value once, and subsequent predicable operations use
the captured decision until another SetPredication. Every submission snapshot
marks its command-list boundaries so a prior list's final predicate cannot
leak into the next list. Queries and barriers bypass suppression. Copy-list
disable recording is also admitted and validated through a separate recorder.
Null-resource disable requires offset zero and EQUAL_ZERO; other null-resource
arguments fail before appending a recorded command, matching the stock runtime.

Eight owned direct/compute equal/not-equal-zero controls resolve a timestamp
into the predicate buffer after capturing zero, then check that copying still
uses the old decision. A second list must execute its initially unpredicated
copy despite the first list ending with a suppressing predicate. Exact gaps,
guards, replay and held teardown are checked. Both mutation oracles fail
against the prior owned shim and pass with captured execution state. Stock
WARP's resolve deviation precludes reference parity for this particular
mutation sequence; existing reference predication controls remain regressions.

Native WriteBufferImmediate copies each value, mode
and GPUVA after validating the entire batch. Execution re-resolves live logical
buffer extents, checks four-byte bounds, and applies the captured predicate
decision. The serial worker supplies legal stronger ordering for marker-in/out.
Direct/bundle/compute/copy bits are advertised after owned/reference execution
controls. Immediate-write-only bundles have a separate list type and DDI table.
ExecuteBundle checks live owner/type, closed recording and current pool epoch,
then replays the recorded commands into the direct parent without introducing a
submission boundary or resetting its predicate. Runtime initialization admits neutral
bindings and owned initialization graphics PSOs. W3 graphics bundles replay
their logged DDI calls into the parent (see the indirect section above), which
gives D3D12 inheritance and leak-back. Direct/compute controls validate predicate
storage changes and suppression across all three modes; copy controls omit
predication unsupported by the current runtime/DDI path. Null modes, zero
count, repeated marker destinations, last-word bounds, untouched bytes,
replay, held teardown and unchanged uploads are checked.
Bundle controls additionally preserve exact results before a suppressed second
execution, check parent suppression afterwards and unpredicated writes after
disable. Owned held controls release bundle/allocator storage before submission
to prove recording snapshots; reference controls retain those objects through
completion. This stronger owned lifetime test is not an application guarantee.

Recorded commands retain immutable binding identities separately from prepared
buffer descriptors: register namespace/space, table slot, root address and inline
constant offset/count. Submission preparation resolves current live slots and
addresses into fresh descriptors. Inline pointers are formed against the
submission's copied constant bank, not borrowed from recording storage. This
preserves descriptor updates and replay. Submission-local buffer/image arrays
and copied mip-layout banks no longer live in recorded commands or need pointer
retargeting. Sampler preparation uses its own output array without compacting
recorded identities; static sampler state has no borrowed creation/root pointers.

- Parse serialized Root Signature 1.0/1.1 data and implement descriptor heaps,
  tables, unbounded ranges, static samplers, root descriptors, and per-lane
  non-uniform selection. Preserve the logical index mapping needed by W6's
  separately negotiated direct heap indexing.
- Complete FeMe root-constant and constant-buffer lowering.
- Validate existing divergent groupshared lowering against the D3D corpus and
  complete any required barrier/masking shapes.
- Complete raw, structured, and typed buffer operations, UAV counters, required
  atomics, and bounds behavior.
- Reuse the image and sampler descriptor ABIs and extract common preparation
  and storage helpers from the Vulkan frontend.
- Implement committed, placed, and reserved resources; texture layouts; copy
  footprints; views; residency; aliasing; and shared handles.
- Implement the complete sampling model and an operation-specific format
  matrix, including compressed, depth/stencil, planar, sRGB, multisample, and
  typed UAV cases required by the target profile.
- Implement direct/indirect execution, copies and resolves, queries,
  predication, legacy barriers, and the internal dependency model needed by
  enhanced barriers.

### W3: Complete conventional graphics

- Add input assembly, vertex shading, clipping, viewport transform, triangle
  setup, tile binning, quad rasterization, and pixel shading.
- Complete derivatives, interpolation modes, helper lanes, depth/stencil,
  blending, logic operations, multisampling, multiple render targets, stream
  output, indirect drawing, queries, and predication.
- Add hull, domain, and geometry stages plus the software tessellator.
- Complete rasterizer edge rules, NaN/precision behavior, clipping, viewport
  arrays, render-target arrays, and every advertised format/sample combination.
- Implement pipeline libraries and a validated persistent cache. (Slice 10: as with stock WARP, the runtime's versioned, hashed blobs are the cache and FeMe recompiles; see WARPRoadmap.md row A10.)
- Render the graphics corpus off-screen and compare against analytic
  references, WARP, and the Vulkan frontend over the shared graphics core.
  (Slice 11: eight combined-feature scenes match stock WARP exactly; the
  Vulkan-frontend comparison moves to W7.)

Slice 1 ("first triangle") is in place on the production service package. It
covers DXIL/DXBC VS+PS PSOs, basic input layouts, one 2D RTV, triangle lists
and strips, viewport/scissor, render-target clears and instanced/indexed draws.
These drive `feme::graphics::executeDraws` from the out-of-process compiled
stages. See [W3 first triangle](WARPRoadmap.md#w3-first-triangle) for the
design.

W3 is complete as of 2026-12-16. Slices 1 to 11 and cleanup parts A and B
cover every row of the
[W3 finite acceptance list](WARPRoadmap.md#w3-finite-acceptance-list-from-stock-warp),
or defer it to a named milestone, with owned and stock-reference controls
on the production service package. Slice 11 compares the graphics options,
format support and MSAA quality levels with stock's, and renders an
off-screen corpus that matches stock exactly
([W3 graphics caps and off-screen corpus](WARPRoadmap.md#w3-graphics-caps-and-off-screen-corpus)).
Deferred:
- W4: conservative rasterization, depth bounds, VRS, ROVs, view
  instancing, mesh shaders, sampler feedback, tiled resources and
  cross-driver MS sharing.
- W6: SM 6.6 heap indexing and WaveIsHelperLane (closed in W6 slice 3).
  Barycentrics and minimum precision were deferred here and move to W4
  under W4-D2.
- W7: feature level 11_1 and above, with `ForcedSampleCount` 16 and
  shader stencil references; ALPHA_FACTOR blending; R9G9B9E5 and A4B4G4R4
  rendering; matching stock on options outside W4 from DDI revisions
  after 0072 (the DDI migration itself is W4, under W4-D1); and the
  Vulkan-frontend comparison. Revised by W4: ALPHA_FACTOR blending and
  A4B4G4R4 close with the DDI migration. W4 slice 3 reports feature level
  11_1 for ROVs (W4-D3), which makes PS-specified stencil references and
  R9G9B9E5 render targets public. Feature level 12_x reporting, the
  options outside W4 and the Vulkan-frontend comparison stay W7.

### W4: Feature level 12_2 advanced graphics and resources

W4 is complete as of 2026-12-17. Its scope is the
[W4 finite acceptance list](WARPRoadmap.md#w4-finite-acceptance-list-from-stock-warp),
derived from stock WARP. Every row is Covered or Deferred, with owned and
stock-reference controls on the production service package. Three
decisions shape it:
- **W4-D1:** migrate the DDI from 0072 to 0110 as the first W4 slice.
  0110 is the version stock WARP negotiates with the inbox runtime, and
  it is the runtime's own DDI build. Stock exposes most W4 features only
  at DDI 0073 or later: the mesh and sampler-feedback tiers,
  `DispatchMesh`, the mesh, amplification and feedback-UAV entry points,
  and ExecuteIndirect tier 1.1. FeMe answers every cap queried at 0110
  with its real value. Matching stock on options outside W4 stays W7.
- **W4-D2:** report shader model 6.5, with every SM 6.1 to 6.5 operation
  working except the DXR ops, which are W5. SM 6.6 and later is W6. The
  W4 features need SM 6.1 or later, so barycentrics and minimum
  precision move from W6 to W4, matching stock.
- **W4-D3:** feature-level reporting stays W7, unless a runtime
  feature-level gate blocks a W4 feature.

FeMe matches stock where stock falls short of the FL 12_2 table. The
installed stock binary reports VRS tier 1, 32 GPU virtual-address bits
per resource and maximum feature level 12_1.

- Migrate the DDI to 0110 and report shader model 6.5 (W4-D1, W4-D2).
- Implement mesh and amplification shaders on the shared G6 stage model.
- Implement VRS at stock's Tier 1 (FL 12_2's Tier 2 is a stock
  limitation that FeMe matches), sampler feedback at stock's Tier 1.0,
  Tiled Resources Tier 3, Conservative Rasterization Tier 3, depth
  bounds, ROVs, view instancing, typed and relaxed format casting, and
  the remaining feature level 12_2 raster/resource requirements.
- Complete Resource Binding Tier 3, Root Signature 1.1, required
  `WriteBufferImmediate` queue support, copy-queue timestamps, GPU virtual
  addressing minima, wave operations, 64-bit shader operations, and every
  required feature-level boolean.
- Generate a machine-readable gap report by comparing the implementation
  profile with the selected SDK's normative feature level 12_2 table.
  The final W4 slice generates it as JSON from the graphics caps probe.
  For each requirement it records FeMe's value, stock's value and a
  status: meets, stock limitation, or deferred to a named milestone
  (roadmap row H3).

Result: `feme/docs/WARPW4GapReport.json` (row H3) and an off-screen W4
corpus that matches stock exactly (row H4). FeMe reports DDI 0110, SM
6.5, feature level 11_1, tiled resources tier 3, mesh shader tier 1,
sampler feedback 1.0, VRS tier 1, conservative rasterization tier 3, ROVs
and view instancing tier 1
([W4 caps, gap report and close](WARPRoadmap.md#w4-caps-gap-report-and-close)).
Where stock has a quirk, FeMe matches it behind WARP-only switches, and
the Vulkan path is unchanged. Examples are coarse depth and stencil
under VRS and inner coverage from the unclipped triangle. FeMe does not
copy stock's view-instancing replay leak, which is a stock bug.
Deferred:
- W5: DXR and `RayQuery` (B4, H2; closed in W5).
- W6: SM 6.6 64-bit atomics and mesh derivatives (B9, B10; closed in W6
  slice 3); executing A12 sampler flags at SM 6.7 (closed in W6 slice 4);
  relaxed casting with enhanced barriers
  (G7); enhanced barriers and work graphs (G10; enhanced barriers closed in W6
  slice 1; work graphs closed in W6 E6 after W5, W6-D2).
- W7: feature level 12_2 reporting (H1); stock's values for the options
  outside W4 (G10); bit-exact sloped per-sample depth (plane equation
  rather than barycentric interpolation); a guard band, if the inbox
  WARP adopts the source's; and tiled decoded storage for feedback
  resolves.
- Stock does not support, and FeMe matches: VRS tier 2 (C5), per-primitive
  shading rate (E7), 40 address bits per resource (G5), and tiled
  resources tiers 4 and 5 (D1).

### W5: DXR 1.1 and feature level 12_2 closure

- Implement acceleration-structure prebuild queries, build/update, compaction,
  copy/serialization operations, post-build information, and validation.
- Implement state objects and collections, shader identifiers and tables,
  global/local root signatures, ray dispatch, all ray-tracing shader stages,
  callable shaders, and continuation scheduling over the shared G7/G8 design.
- Implement inline ray queries and every `D3D12_RAYTRACING_TIER_1_1`
  requirement.
- Slice 1 (acceleration-structure DDIs) is done: acceleration structures
  are the shared FeMeRayTracing engine's blobs written at their GPU addresses,
  built, refit, queried and copied on the queue timeline through a C
  bridge in the owned compiler DLL ([W5 acceleration
  structures](WARPRoadmap.md#w5-acceleration-structures)).
- Slice 2 (inline ray queries) is done for compute shaders: `RayQuery` ops raise to the canonical `feme.ray.query.*` calls,
  AS SRVs and root SRVs bind as 8-byte address buffers, and each compute
  dispatch carries the engine's `RayQueryContext` over a UMD address
  resolver (compiler ABI 42; [W5 inline ray
  queries](WARPRoadmap.md#w5-inline-ray-queries)). Slice 7 extends inline
  queries to vertex, pixel, mesh and amplification shaders (each draw's
  stage arguments carry the same context) and to compute shaders with
  group barriers.
- Slices 3 and 4 (state objects, ray dispatch and local root arguments) are
  done: the UMD compiles each ray export of a DXIL
  library, links hit groups into the shared engine's `RayPipeline`, binds
  global and per-record local root arguments, and runs `DispatchRays` through
  `dispatchRays` (compiler ABI 44; [W5 state objects and ray
  dispatch](WARPRoadmap.md#w5-state-objects-and-ray-dispatch)). Slice 5 adds
  indirect ray dispatch and the dispatch limits; slice 6 links library
  functions across the libraries of a state object, its collections and
  its parent (the compiler imports the following libraries of the program
  buffer and links only the needed definitions).
- Run the feature-level runtime conformance tests and report feature level 12_2
  only when W1-W5 and every generated capability-profile check pass.

Result: W5 is complete. Slices 1 to 7 ran behind a development gate (W5-D3),
which slice 8 removed: FeMe reports ray tracing tier 1.1 by default and
matches stock WARP's caps with no W5 deviation.
`feme/docs/WARPW5GapReport.json` records the W5 capabilities, every row as
covered and the accepted deviations: stock bugs (cross-buffer BLAS updates,
the empty-TLAS size wrap, hits below `TMin` on non-planar geometry, W5-D4),
invalid usage where FeMe stays stricter (null AS descriptors, launches above
2^30 rays), unspecified candidate order, and FeMe's own sizes and layouts
(W5-D2). An off-screen ray tracing corpus renders one scene through a
pipeline, compute and pixel `RayQuery`, and compacted, deserialized and
refit structures, and matches stock exactly
([W5 caps, corpus, gap report and close](WARPRoadmap.md#w5-caps-corpus-gap-report-and-close)).
Feature level 12_2 reporting remains W7.

### W6: Modern options, presentation, and compatibility

- Implement enhanced barriers on the shared dependency model.
- Close the W4 deferrals: 64-bit atomics (B9) and mesh derivatives (B10)
  with SM 6.6, executing A12 sampler flags at SM 6.7, relaxed format
  casting with enhanced barriers (G7), and work graphs (G10).
- Implement the highest feasible post-6.5 shader model for the selected
  runtime/DDI and add Work Graphs, including the complete reported tier.
- Add newly selected D3D12 option tiers through the same inventory-and-test
  process; do not silently expand the release profile when SDK headers change.
- Complete direct or cross-adapter DXGI presentation, shared resources and
  fences, swap-chain behavior, and display interoperability established by W0.
- Validate Agility SDK and inbox-runtime combinations in the declared support
  matrix.
- Evaluate D3D11-on-12 coverage before considering a native D3D11 DDI.

Result: W6 is complete. FeMe matches stock WARP for enhanced barriers,
DXGI presentation, shader models 6.6 to 6.8 without DXR and work graphs
tier 1.0 (E6, which followed W5 per W6-D2).
`feme/docs/WARPW6GapReport.json` records each W6 capability and row, and
off-screen W6 and work-graph corpora match stock exactly
([W6 caps, corpus, gap report and close](WARPRoadmap.md#w6-caps-corpus-gap-report-and-close),
[W6 E6 work graphs](WARPRoadmap.md#w6-e6-work-graphs)).
Every remaining caps deviation names its owner:
- W5: `RaytracingTier` and the DXR operations (closed in W5, which reports
  tier 1.1 like stock).
- W7: feature level 12_x reporting, the three OPTIONS13 fields and the
  0102 descriptor heap sizes (W6-D3).

### W7: Conformance readiness

The Direct3D counterpart of the Vulkan ICD's V9, and the milestone that
makes the full-feature product contract measurable rather than aspirational.

- Run the applicable Microsoft Direct3D 12 runtime conformance tests and this
  project's portable execution tests against
  the exact capability profile the adapter reports.
  Graphics-driver HLK playlists additionally apply to an installed-adapter
  deployment; they are not a prerequisite for VM headless bring-up.
- Reconcile every reported capability (feature level, tiers, format
  support table, shader model, runtime/DDI requirement, and optional feature)
  against what is actually implemented, the same way roadmap V9 reconciles the
  Vulkan inventories.
- Close the W4 deferrals: feature level 12_2 reporting (H1, W4-D3, which
  also needs W5), stock's values for the options outside W4 (G10),
  bit-exact sloped per-sample depth, tiled decoded storage for feedback
  resolves, and a guard band if the inbox WARP adopts one. Regenerate
  `WARPW4GapReport.json` against the conformance profile.
- Record the result alongside the Vulkan measurement of record, so a
  regression in the shared `feme::graphics`/`feme::raytracing` core is
  visible from either API's side.
- Complete WHCP/WHQL submission only if Windows certification and retail driver
  distribution are release goals; record it separately from behavioral
  conformance.

### W8: Shader models 6.9 and 6.10

W8 targets the preview stock WARP's SM 6.9/6.10 contract
([W8 finite acceptance list](WARPRoadmap.md#w8-finite-acceptance-list-from-stock-warp)).
Phase DX-A built the DDI, caps and compiler foundation:

- **Preview DDI headers.** `feme/cmake/modules/FeMePreviewDDI.cmake`
  defines the `FEME_WARP_PREVIEW_DDI_INCLUDE_DIR` cache path. It
  auto-detects the newest `microsoft.windows.wdk.x64` NuGet include root
  whose `d3d12umddi.h` names `D3D12DDI_SHADER_MODEL_6_10_RELEASE_0120`.
  - `feme_use_preview_ddi(<targets>)` adds only that root's `um` directory,
    ahead of the SDK, and defines `FEME_WARP_PREVIEW_DDI=1`. The preview
    `shared` directory holds kernel-mode headers that conflict with the
    user-mode SDK set.
  - `WarpTables.h` derives `FEME_WARP_DDI_0122` from that define in the
    warp-compiler builds. All 0111-0122 code is under it, so builds without
    the headers keep the 0110 driver exactly.
  - Both the main build (`feme-warp-compiler`) and the
    `windows-warp-interposition` package use the module.
- **Negotiation.** With the preview headers, `warpSupportedDDIVersions`
  returns 0110 to 0120 and 0122, the stock list up to the last revision FeMe
  adapts. DX-E removed the `FEME_WARP_EXPERIMENTAL_SM610` development gate,
  so these versions and every W8 answer are reported by default. Stock also
  lists 0123 to 0129. Those revisions add user-mode submission, fence
  barriers, tile-mapping execution and driver messages. No shader model 6.9
  or 6.10 feature needs them, so FeMe stops at 0122 (an accepted deviation
  in the W8 gap report).
  `BootstrapStub` records the negotiated version and passes it to
  `fillWarpPrototypeTable`.
- **Revised tables.** `fillWarpPrototypeTable` keeps building the 0110
  tables. For a later version, it copies the 0110 table into the revision's
  layout. The device core revisions are 0111, 0112, 0113, 0116, 0119 and
  0121; the 3D command-list revision is 0114.
  - Entries whose argument structures changed go through bypass thunks.
    These translate the revised arguments to the 0110 call, or refuse what
    FeMe does not report: GUID texture layouts and native fences. Buffer
    views at a byte offset (0121) are implemented, so OPTIONS_0122 reports
    `ViewCreationByteOffsetSupported`.
  - Each table is published only at exactly its version's size.
- **Caps.** `warpPreviewCaps` answers the caps types new in 0111-0122 before
  the 0110 handler runs, and the shader-model list with 6.9 and 6.10. Every
  answer requires stock's exact data size. DX-E matched stock's 0122
  values:
  - 64 KiB variable groupshared limits for compute, amplification and mesh
    shaders;
  - `Max1DDispatchSize` and `Max1DDispatchMeshSize` of `UINT32_MAX`, so a
    one-dimensional dispatch may exceed 65535 groups;
  - `TiledResourcesTier` 4 from DDI 0117.

  Tight alignment, GUID texture layouts, dump files, native fences and
  `DEBUG_BREAK` modes answer not supported. `feme/docs/WARPW8GapReport.json`
  records each answer against stock's (`warp-compiler-gap-report-w8.test`).
- **Linear algebra (DX-B).** With a negotiated 0115 or later DDI:
  - `warpPreviewCaps` reports `LINEAR_ALGEBRA_TIER` 1.0. Matrix operation
    support, query forms and operation enumeration answer from stock's
    datatype lists and combination tables at wave size 4. Matrix operation
    support uses the 0115 or 0115_2 structure by size. Query forms and
    enumeration need feature version 3 or later and fail with
    `E_INVALIDARG` below it.
  - The extended features table advertises
    `D3D12DDI_FEATURE_0115_LINEAR_ALGEBRA`, versions 0115_1 and 0115_2.
    Enabling a version records it for the process.
  - `D3D12DDI_TABLE_TYPE_0115_LINEAR_ALGEBRA` holds
    `GetLinearAlgebraMatrixConversionDestinationInfo` and
    `ConvertLinearAlgebraMatrix`. The destination size follows stock's
    layouts: row and column major use the destination stride, and the
    optimal layouts use `align4(bytes * N)` rows. Conversions are recorded
    as commands and run on the queue. They convert between all four layouts
    with stock's rounding, saturation and f8 rules.
  - Deviations from stock: sizes saturate instead of wrapping at 32 bits,
    conversions check their source and destination ranges, invalid enums
    are refused when the command is recorded, and a null description passed
    to the destination info query is ignored. The preview headers lack
    stock's thread-scope 0115_3 and 0115_4 structures, so FeMe does not
    answer them.
  - Shader execution is the CPU target's; see "Linear algebra" in
    FeMeCPUDesign.md.
- **Runtime limits.** The inbox runtime negotiates 0118. It
  does not know the `RELEASE_0120` shader-model tokens, so applications see
  6.8. SM 6.9/6.10 through the public API needs a 0120 or later runtime,
  which needs the preview Agility SDK and Developer Mode (W8-D3). The
  `-graphics-sm610-*` package probes check the caps and skip execution
  until then. The harness can select that runtime itself.
  `FEME_D3D12_SDK_PATH` and `FEME_D3D12_SDK_VERSION` call
  `ID3D12SDKConfiguration::SetSDKVersion` before any device exists.
  `FEME_WARP_REFERENCE_MODULE` loads another stock WARP for the reference
  modes. The package build sets them through `FEME_WARP_PREVIEW_REFERENCE`
  and `FEME_D3D12_PREVIEW_SDK` (see F3 in the roadmap).

Later phases add their pieces in the same places:

- **DX-C (SER and micromaps).** Done:
  - The HitObject DXIL ops are covered in "Hit objects" in FeMeCPUDesign.md.
    `MaybeReorderThread` does not reorder, so OPTIONS_0118 reports
    `ShaderExecutionReorderingActuallyReorders` FALSE. The preview stock
    WARP reports TRUE. This is an accepted deviation:
    - the specification lets an implementation ignore the reorder hint;
    - the cap exists so that applications can skip sorting work that would
      not pay off;
    - FeMe's CPU ray stages run each invocation to completion in its own
      lane, so a reorder would add a sort without making traversal more
      coherent.
  - OPTIONS5 reports `RaytracingTier` 1.2.
  - Opacity micromap arrays and `OMM_TRIANGLES` geometry go through the
    existing build, prebuild, postbuild and copy entries using the 0110
    input types, so no new DDI table entries are needed.
    - Builds deep-copy the OMM linkage and histogram when the command is
      recorded.
    - Serialization writes `HEADER_0110` with an `OPACITY_MICROMAPS` block
      listing the referenced arrays. Deserialization parses the blocks with
      bounds checks.
    - The serialization postbuild pointer count is the block count, as in
      stock.
  - The driver-matching identifier is version 2. Serialized version 1
    blobs still match.
  - The state object's `ALLOW_OPACITY_MICROMAPS` pipeline flag reaches
    `TraceRay` and `HitObject::TraceRay`. Inline queries use
    `AllocateRayQuery2`'s query flag.
  - State-object flag 0x800 and pipeline-state flag 0x80 let plain
    `AllocateRayQuery` queries of shaders below SM 6.9 honor OMMs.
    `OpRaising` marks those queries. The UMD passes either flag to the
    compute, graphics, ray, work graph and generic programs it links. Stock
    bakes the flag into each collection's shaders at compile time; FeMe
    applies the linked object's flag at dispatch.
  - Not honored: the clustered-geometry and partitioned-TLAS features.
    Stock's 0118 RAYTRACING2 table exists only in its
    `DIRECT3D_RAYTRACING2` build.
  - Deserialization does not cross-check a payload's kind against its
    postamble. This is still memory safe.
  - The inbox runtime (DDI 0118) passes tier 1.2 and OMM acceleration
    structure calls through, so `-graphics-sm610-rt-omm` checks OMMs
    through the public API with lib_6_3 shaders. The preview stock passes
    the same probe on that runtime.
- **DX-D (mesh nodes).** Done. OPTIONS1 reports
  `WorkGraphsTier` 1.1, as stock's preview build does.
  - Mesh nodes. A mesh node is a library mesh shader with
    `NodeLaunch("mesh")`. It raises to a mesh stage whose input record
    comes from the graph's record buffer, like a broadcasting node's.
  - Generic programs. Like stock's `ParseGenericPrograms`, each
    `GENERIC_PROGRAM` of an executable state object builds an ordinary
    pipeline. Its exports fill the stages their shader kinds name (VS, HS,
    DS, GS, PS, CS, AS or MS). Its subobjects supply the pipeline state, and
    a missing subobject takes the API default. The state can be blend,
    sample mask, rasterizer, depth-stencil, input layout, strip cut,
    topology, render-target and depth formats, sample desc, flags, view
    instancing, stream output, node mask and global root signature.
    - `pipelineDesc` validates and describes both these programs and
      `CreatePipelineState`'s handles.
    - A generic program's stream output names only registers. The runtime
      matches each register to the last pre-rasterization stage's output
      signature.
    - A non-library shader in a `DXIL_LIBRARY` subobject compiles alone. It
      is a single export, named by the subobject's export list.
    - `GetProgramIdentifier` tags generic programs apart from work graphs.
      `SetProgram(GENERIC_PIPELINE)` binds the program's pipeline as
      `SetPipelineState` would and leaves the root signature alone. Bundles
      log the call.
    - An undefined topology draws patches with a hull stage and triangles
      otherwise.
  - State objects. Work graphs accept `D3D12DDI_NODE_TYPE_PROGRAM_0110`
    nodes whose mesh-launch properties name a generic mesh program.
    - A mesh node has no outputs and no recursion.
    - Generic programs outside an executable state object are refused, as
      are nodes that name no program or a program without a mesh stage.
    - The preview headers lack the PROGRAM node, mesh-launch and tier 1.1
      types, so `WarpTables.h` defines their layouts.
  - Execution.
    - `SetProgram` clears the graphics pipeline.
    - `DispatchGraph` of a graph with mesh nodes needs a direct list with
      the 3D flag. It snapshots the bound render targets, viewports and
      scissors.
    - The scheduler reads a mesh launch's dispatch grid like a
      broadcasting node's: it is clamped to `MaxDispatchGrid`, and a zero
      grid drops the record.
    - It draws each launch through the normal mesh rasterization path,
      with the record bound to the mesh stage. Each launch finishes
      rasterizing before the next one starts, so the rasterize-in-order
      graph flag needs no extra work.
  - A mesh node's dispatch grid field must fit in its declared record size.
    The check uses 64-bit arithmetic. Entry records, counts and strides go
    through the tier 1.0 checks.
  - The 0110 state objects experiment is published as stock publishes it:
    extended feature 13, version 1, listed ahead of linear algebra, and
    table type 26 holding two functions that do nothing.
  - Not done:
    - the inbox runtime keeps tier 1.1 only when the application enables
      the state objects experiment, which needs Developer Mode (W8-D3), so
      no public-API mesh-node test runs yet;
    - `SetWorkGraphMaximumGPUInputRecords` is runtime-only;
    - the MLIR graph path is outside the preview stock's scope.
- **DX-E (close).** Done. The development gate is gone, the 0122 caps
  match stock where FeMe has the feature, and the pre-6.9 OMM flags are
  honored. `ConvertLinearAlgebraMatrix` runs on a compute queue between
  real buffers (`warp-compiler-ddi-linalg-conversion.test`). The W8 gap
  report (`WARPW8GapReport.json`) lists every remaining difference from
  stock as an accepted deviation. Stock twins and public-API 6.9/6.10
  execution wait for Developer Mode (W8-D3, roadmap row F3).

## Testing Strategy

Each milestone has five layers:

1. Portable unit tests for object state, layouts, root signatures, descriptors,
   commands, synchronization, formats, sampling, and raster rules.
2. Windows integration tests that enumerate the adapter and create a D3D12
   device through the selected runtime/DDI boundary.
3. End-to-end shader tests comparing buffers and images with scalar/analytic
   references and, where behavior is defined, WARP.
4. D3D12 debug-layer and DRED runs plus the applicable Microsoft runtime
   conformance tests.
5. Graphics-driver HLK runs for the installed-adapter deployment and explicit
   WHCP/WHQL qualification records when release policy requires them.

Required configurations include ASan/UBSan where supported, TSan on the
portable executor, forced allocation and compile failures, different host SIMD
widths, deterministic and parallel schedules, debug-layer validation, device
removal during queued work, and fuzzing of every serialized input surface.

The first acceptance test is intentionally small:

```text
enumerate and select the FeMe adapter
create a D3D12 device, compute queue, allocator, and command list
create upload/readback or mapped buffer resources
create a compute root signature and pipeline state from DXIL
bind resources, dispatch, close, execute, and signal a fence
wait and verify output bytes
release every object with allocation accounting balanced
```

The release acceptance test is the generated feature level 12_2 capability
profile: every required query has a passing focused test, every required
command and shader stage has end-to-end coverage, the applicable Microsoft
runtime conformance suites pass, and no unsupported optional feature is
reported. An installed-adapter deployment additionally requires its applicable
HLK/signing evidence; container results cannot supply that qualification.
Post-12_2 profiles add the corresponding enhanced-barrier, shader
model, Work Graphs, and later-options suites without weakening the 12_2
baseline.

## Alternatives Considered

### Implement only a public `ID3D12*` compatibility runtime

This avoids WDDM driver installation and is attractive for tests and controlled
applications. It must reproduce a large COM surface, coexist with DXGI/system
components, and solve DLL redirection. It is not the selected application-local
UMD approach: it replaces the API runtime rather than supplying a driver to
stock D3D12. It is not selected; adopting it would require a new product
decision because W0(b) has selected WARP-specific compatibility.

### Implement D3D12 over the FeMe Vulkan ICD

Using vkd3d-style translation would reuse a mature D3D12 frontend once the
FeMe Vulkan driver is broad enough. It also adds a D3D12-to-Vulkan translation
layer and makes Direct3D correctness depend on two runtimes. The Vulkan ICD
already has graphics and images, but its remaining capability gaps still
constrain this route. This is a useful bootstrap or
differential configuration, not the direct architecture proposed here.

### Add a FeMe backend to Mesa or another existing renderer

An existing frontend supplies much of the object and graphics machinery, but
it makes FeMe a backend of an external project and generally translates DXIL
through another IR before CPU code generation. It remains valuable for
prototyping the rasterizer/compiler boundary.

### Start with Direct3D 11

D3D11 has a smaller application-facing model but a less explicit execution and
resource model, while FeMe's strongest existing input path is DXIL. Starting
with D3D12 aligns root signatures and descriptor heaps with FeMe's CPU ABI and
lets D3D11-on-12 provide an eventual compatibility route.

## Open Questions

1. Can the selected stock-runtime user-mode software-adapter bootstrap reach
   DDI negotiation and create a real FeMe device under Microsoft's WARP
   identity, using the existing WARP kernel-mode driver for resource and
   allocation operations? W0(f) records historical container measurements;
   W0(g) must verify the DDI/device/resource contract in the development VM.
   If it cannot do so without system
   WARP replacement, a new kernel component, or unapproved private ABI, return
   to the user for a revised product decision. Installed signing/CI and
   WDDM-model questions are outside the selected deployment contract.
2. Which D3D12 DDI, WDDM version, SDK/WDK pair, Agility SDK range, and minimum
   Windows release form the support matrix for the feature level 12_2 baseline
   and the separate enhanced-barrier/Work Graphs profiles?
3. Can the per-workgroup `CompiledKernel` API proposed by the Vulkan design be
   shared unchanged by D3D12, including barriers and groupshared allocation?
   Answered by roadmap R21: yes, under the name `feme::cpu::CompiledStage`
   (FeMeGraphicsDesign.md's "Compiled stage API"); barrier correctness under
   sequential wave execution is unaffected, since `invokeGroup` calls the
   compiled entry point once per group and the wave loop -- and the barrier
   splitting built on it -- stays inside that compiled entry point exactly as
   before (see FeMeVulkanDesign.md's "CPU Runtime API Changes" Status note).
   Reflection and stage invocation have since advanced as recorded in the
   implementation baseline above; W1 must validate the current allocation and
   barrier paths rather than rely on this original compute-only sketch.
4. What root-signature reflection survives FeMe's DXIL metadata raising, and
   what explicit binding map must pipeline creation retain before lowering?
5. Which DXIL validation responsibilities belong to the D3D runtime, the
   adapter, and FeMe when shaders arrive through each deployment model?
6. Which common descriptor/root-argument prefix and continuation representation
   should be shared by the narrowly typed graphics, ray-tracing, and Work Graph
   stage ABIs?
7. What tile size, wave size, and quad layout best preserve pixel-shader
   semantics across x86-64 and AArch64 without making adapter identity unstable?
8. Which texture layout and sampler ABI serve both Direct3D and the Vulkan
   runtime without forcing either API's object semantics into FeMe?
9. Which floating-point and rasterization choices are necessary for useful
   differential agreement with WARP, beyond specification-level correctness?
10. Can presentation be supported directly, or must the software adapter copy
    to a hardware display adapter through shared resources?
11. Is D3D11-on-12 sufficient for target compatibility workloads, and if not,
    which native D3D11 software-driver surface would be required? Separately,
    how many target D3D12 applications still submit DXBC shaders that FeMe
    cannot consume at all?
12. Which acceleration-structure builder and continuation strategy provide
    deterministic reference behavior while scaling across host core counts?
13. Which post-12_2 shader model and Work Graphs tier are stable in the
    selected runtime/DDI baseline, and which later options belong in the first
    high-feature release profile?

Question 1 is answered first because it controls the binary and deployment
boundary. Questions 3 through 5 are answered by the headless compute prototype.
Questions 6 through 9 are resolved while bringing up the first complete
vertex/pixel pipeline. Questions 12 and 13 are resolved before the DXR and
post-12_2 profile milestones respectively.
